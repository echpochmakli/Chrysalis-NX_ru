
#include <switch.h>
#include <switch/services/hiddbg.h>
#include <switch/applets/friends_la.h>
#include <switch/applets/pctlauth.h>
#include <switch/applets/psel.h>
#include <cmath>
#include <cstdlib>
#include <malloc.h>
#include <reent.h>
#include <switchu/smi_protocol.hpp>
#include <switchu/smi_helpers.hpp>
#include <switchu/control_cache.hpp>
#include <switchu/ns_ext.hpp>
#include <switchu/file_log.hpp>
#include <switchu/sd_commit.hpp>
#include <switchu/pctl_honor.hpp>
#include <switchu/hekate_rtc.hpp>
#include "app_manager.hpp"
#include "ecs.hpp"
#include "library_applet_runner.hpp"
#include "menu_launcher.hpp"
#include "presence.hpp"
#include "system_action_queue.hpp"
#include <cstdio>
#include <cstring>
#include <atomic>
#include <mutex>
#include <vector>
#include <string>
#include <cctype>
#include <utility>
#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <unordered_map>
#include <unordered_set>

using namespace switchu;

static bool g_timeReady = false;
static bool g_setsysReady = false;
static bool g_setReady = false;
static bool g_nsReady = false;
static bool g_ldrShellReady = false;
static bool g_accountReady = false;
static bool g_nssuReady = false;
static bool g_avmReady = false;
static bool g_psmReady = false;
static bool g_lblReady = false;
static bool g_hidReady = false;
static bool g_btmsysReady = false;
static bool g_btAudioDiscoveryActive = false;
static bool g_btGamepadPairingActive = false;
static bool g_btGamepadPairingSawStarted = false;
static u8   g_btGamepadPairingStartCount = 0;
static uint64_t g_btGamepadPairingUntilTick = 0;
static uint64_t g_btGamepadPairingNextPollTick = 0;

extern "C" {
    u32 __nx_applet_type = AppletType_SystemApplet;
    u32 __nx_fs_num_sessions = 3;

    // 10 MiB newlib heap (exact multiple of 2 MiB): ecs.cpp carves 5 MiB for
    // Stratosphere's allocator (replacing the old 2 MiB static BSS) and leaves
    // 5 MiB for newlib stdio/curl/presence/controlData buffers.
    size_t __nx_heap_size = 0xA00000;
    TimeServiceType __nx_time_service_type = TimeServiceType_System;
}

// Controller applet inherits the caller's npad config. Publish the full HOME
// style set (including GameCube USB adapters) + Horizontal hold + system common
// policy so Change Grip/Order matches qlaunch and HOME's Input::initialize().
static void setupNpad() {
    static const HidNpadIdType npadIds[] = {
        HidNpadIdType_No1, HidNpadIdType_No2, HidNpadIdType_No3,
        HidNpadIdType_No4, HidNpadIdType_No5, HidNpadIdType_No6,
        HidNpadIdType_No7, HidNpadIdType_No8, HidNpadIdType_Handheld,
    };
    constexpr u32 kDaemonNpadStyles =
        HidNpadStyleSet_NpadStandard | HidNpadStyleTag_NpadGc | HidNpadStyleTag_NpadSystemExt;
    hidInitializeNpad();
    hidSetSupportedNpadIdType(npadIds, sizeof(npadIds) / sizeof(npadIds[0]));
    hidSetNpadJoyHoldType(HidNpadJoyHoldType_Horizontal);
    if (R_SUCCEEDED(hidsysInitialize())) {
        hidsysApplyNpadSystemCommonPolicy();
        hidsysExit();
    }
    // Policy can narrow styles; re-apply full HOME set (standard + GC + SystemExt).
    hidSetSupportedNpadStyleSet(kDaemonNpadStyles);
    hidSetNpadJoyHoldType(HidNpadJoyHoldType_Horizontal);
}

static bool copyFileBuffered(const char* srcPath, const char* dstPath) {
    FILE* in = std::fopen(srcPath, "rb");
    if (!in) return false;
    FILE* out = std::fopen(dstPath, "wb");
    if (!out) {
        std::fclose(in);
        return false;
    }
    std::vector<uint8_t> buf(64 * 1024);
    bool ok = true;
    size_t total = 0;
    while (true) {
        size_t n = std::fread(buf.data(), 1, buf.size(), in);
        if (n > 0) {
            if (std::fwrite(buf.data(), 1, n, out) != n) {
                ok = false;
                break;
            }
            total += n;
        }
        if (n < buf.size()) {
            if (std::ferror(in)) ok = false;
            break;
        }
    }
    if (std::fflush(out) != 0) ok = false;
    const bool closeOk = (std::fclose(out) == 0);
    std::fclose(in);
    return ok && closeOk && total > 0;
}

extern "C" void __appInit(void) {
    Result rc;

    svcOutputDebugString("[Chrysalis-daemon] __appInit start", 34);
    daemon::initializeExternalContentAllocator();

    rc = smInitialize();
    if (R_FAILED(rc)) {
        svcOutputDebugString("[Chrysalis-daemon] smInitialize FAIL", 36);
        diagAbortWithResult(MAKERESULT(Module_Libnx, 500));
    }

    rc = fsInitialize();
    if (R_FAILED(rc)) {
        svcOutputDebugString("[Chrysalis-daemon] fsInitialize FAIL", 36);
        diagAbortWithResult(MAKERESULT(Module_Libnx, 501));
    }

    rc = appletInitialize();
    if (R_FAILED(rc)) {
        svcOutputDebugString("[Chrysalis-daemon] appletInitialize FAIL", 40);
        diagAbortWithResult(MAKERESULT(Module_Libnx, 502));
    }
    svcOutputDebugString("[Chrysalis-daemon] appletInitialize OK", 38);

    // Do not hold timeInitialize() open permanently — libnx opens 5-6 glue/time
    // IPC sessions that stay pinned across games/homebrew and can exhaust HOS's
    // global time session cap (0x4D59 / 0x64274) on sysmodule-heavy setups.
    // All daemon time calls use daemon::ScopedTimeSession on demand.
    g_timeReady = true;

    rc = setsysInitialize();
    g_setsysReady = R_SUCCEEDED(rc);
    if (R_FAILED(rc))
        svcOutputDebugString("[Chrysalis-daemon] setsysInitialize FAIL", 40);

    // Do not permanently pin unused/rare services (set, nssu, avm, lbl) in the
    // 24/7 QLaunch daemon — saves 4 global Horizon IPC sessions across games
    // and sysmodule-heavy setups (prevents 2021-0003 sm::ResultOutOfSessions).
    g_setReady = false;

    if (g_setsysReady) {
        SetSysFirmwareVersion fw = {};
        if (R_SUCCEEDED(setsysGetFirmwareVersion(&fw)))
            hosversionSet(MAKEHOSVERSION(fw.major, fw.minor, fw.micro) | BIT(31));
    }

    rc = nsInitialize();
    if (R_FAILED(rc)) {
        svcOutputDebugString("[Chrysalis-daemon] nsInitialize FAIL", 36);
        diagAbortWithResult(rc);
    }
    g_nsReady = true;

    rc = ldrShellInitialize();
    if (R_FAILED(rc)) {
        svcOutputDebugString("[Chrysalis-daemon] ldrShellInitialize FAIL", 42);
        diagAbortWithResult(rc);
    }
    g_ldrShellReady = true;

    rc = accountInitialize(AccountServiceType_System);
    if (R_FAILED(rc)) {
        svcOutputDebugString("[Chrysalis-daemon] accountInitialize FAIL", 41);
        diagAbortWithResult(rc);
    }
    g_accountReady = true;

    g_nssuReady = false;
    g_avmReady  = false;

    rc = psmInitialize();
    g_psmReady = R_SUCCEEDED(rc);
    if (R_FAILED(rc))
        svcOutputDebugString("[Chrysalis-daemon] psmInitialize FAIL", 37);

    g_lblReady = false;

    rc = hidInitialize();
    g_hidReady = R_SUCCEEDED(rc);
    if (R_FAILED(rc))
        svcOutputDebugString("[Chrysalis-daemon] hidInitialize FAIL", 37);
    else
        setupNpad();

    rc = fsdevMountSdmc();
    if (R_FAILED(rc)) {
        svcOutputDebugString("[Chrysalis-daemon] fsdevMountSdmc FAIL", 38);
        svcSleepThread(100'000'000ULL);
        rc = fsdevMountSdmc();
    }

    // Shareable: keep daemon.log readable over FTP while the daemon runs.
    switchu::FileLog::open("daemon", /*shareable=*/true);
    switchu::FileLog::log("[daemon] __appInit complete (sd mount: 0x%X)", rc);

    // Manager cannot overwrite its own running NRO during an in-app update.
    // Promote the staged binary now that nothing holds the file lock. (When
    // SwitchU is disabled the Manager NRO itself promotes on next launch.)
    {
        // Keep promote logic inlined for the daemon binary (manager sources are
        // not linked here). Swap via .old with rollback on failure so a failed
        // rename/copy/commit never deletes ChrysalisManager.nro.
        namespace fs = std::filesystem;
        const fs::path live =
            "sdmc:/switch/ChrysalisManager/ChrysalisManager.nro";
        const fs::path pending =
            "sdmc:/switch/ChrysalisManager/ChrysalisManager.nro.new";
        std::error_code promoteEc;
        if (fs::is_regular_file(pending, promoteEc)) {
            const fs::path backup = live.string() + ".old";
            promoteEc.clear();
            const bool hadLive = fs::is_regular_file(live, promoteEc);
            bool movedOld = false;
            bool abortPromote = false;
            if (hadLive) {
                promoteEc.clear();
                fs::remove(backup, promoteEc);
                promoteEc.clear();
                fs::rename(live, backup, promoteEc);
                if (promoteEc) {
                    switchu::FileLog::log(
                        "[daemon] Manager NRO promote backup rename FAIL ec=%d — aborting",
                        promoteEc.value());
                    abortPromote = true;
                } else {
                    movedOld = true;
                }
            }
            bool promoted = false;
            if (!abortPromote) {
                promoteEc.clear();
                fs::rename(pending, live, promoteEc);
                if (!promoteEc) {
                    promoted = true;
                } else {
                    switchu::FileLog::log(
                        "[daemon] Manager NRO promote rename FAIL ec=%d — trying copy",
                        promoteEc.value());
                    promoteEc.clear();
                    fs::remove(live, promoteEc);
                    if (copyFileBuffered(pending.c_str(), live.c_str())) {
                        promoteEc.clear();
                        fs::remove(pending, promoteEc);
                        promoted = true;
                    } else {
                        promoteEc.clear();
                        fs::remove(live, promoteEc);
                    }
                }
            }
            if (promoted && !switchu::commitSdCard("manager-promote")) {
                switchu::FileLog::log("[daemon] Manager NRO promote SD commit FAIL — rolling back");
                promoted = false;
                promoteEc.clear();
                fs::remove(live, promoteEc);
            }
            if (promoted) {
                if (movedOld) {
                    promoteEc.clear();
                    fs::remove(backup, promoteEc);
                }
                promoteEc.clear();
                fs::create_directories("sdmc:/config/ChrysalisNX", promoteEc);
                {
                    std::ofstream flag("sdmc:/config/ChrysalisNX/manager-relaunch-needed",
                                       std::ios::trunc);
                    if (flag)
                        flag << "1\n";
                }
                switchu::commitSdCard("manager-promote-done");
                switchu::FileLog::log("[daemon] Manager NRO promote done live=%s",
                                      live.string().c_str());
            } else if (movedOld) {
                std::error_code restoreEc;
                fs::rename(backup, live, restoreEc);
                switchu::commitSdCard("manager-promote-rollback");
                switchu::FileLog::log(
                    "[daemon] Manager NRO promote FAILED — restored .old (ec=%d)",
                    restoreEc.value());
            }
        }
    }
    switchu::FileLog::log("[daemon] services time=%d setsys=%d set=%d ns=%d ldr=%d account=%d nssu=%d avm=%d psm=%d lbl=%d hid=%d",
                          g_timeReady ? 1 : 0,
                          g_setsysReady ? 1 : 0,
                          g_setReady ? 1 : 0,
                          g_nsReady ? 1 : 0,
                          g_ldrShellReady ? 1 : 0,
                          g_accountReady ? 1 : 0,
                          g_nssuReady ? 1 : 0,
                          g_avmReady ? 1 : 0,
                          g_psmReady ? 1 : 0,
                          g_lblReady ? 1 : 0,
                          g_hidReady ? 1 : 0);

    svcOutputDebugString("[Chrysalis-daemon] __appInit done", 33);
}

static void closeMenuAloneApmSession(const char* reason);
static void stopAllBtmsysOperations(const char* reason);

extern "C" void __appExit(void) {
    closeMenuAloneApmSession("app-exit");
    stopAllBtmsysOperations("app-exit");
    switchu::FileLog::log("[daemon] __appExit");
    switchu::FileLog::close();

    if (g_hidReady) hidExit();
    if (g_lblReady) lblExit();
    if (g_psmReady) psmExit();
    if (g_avmReady) avmExit();
    if (g_nssuReady) nssuExit();
    if (g_accountReady) accountExit();
    if (g_ldrShellReady) ldrShellExit();
    if (g_nsReady) nsExit();
    if (g_setReady) setExit();
    if (g_setsysReady) setsysExit();
    // time sessions are opened on-demand via daemon::ScopedTimeSession.

    appletExit();
    fsdevUnmountAll();
    fsExit();
    smExit();
}

static std::atomic<bool> g_running{true};
static std::atomic<bool> g_powerSequenceStarted{false};
static std::atomic<bool> g_sdCardRemoved{false};
static bool g_sdCardEjectedNotified = false;
static UEvent g_mainWakeEvent{};
static UEvent g_controlCacheWakeEvent{};

static bool pushNotification(smi::MenuMessage msg,
                             uint64_t app_id = 0,
                             uint32_t payload = 0);
// Close Software while the menu library applet is still live freezes AM on
// RequestExit — confirmed for homebrew forwarders (#161) and retail titles.
// Exit the menu first, terminate once the holder is gone, then AppletReturn
// (same order as replace-before-launch).
static bool g_pendingTerminateAfterMenuExit = false;
static uint64_t g_pendingTerminateAfterMenuExitTitle = 0;
static uint64_t g_pendingTerminateAfterMenuExitRequestId = 0;
// Active donor title ID overridden with nx-hbloader for Full-RAM hbmenu.
static uint64_t g_fullRamHomebrewDonorId = 0;
static uint64_t g_fullRamLaunchStartTick = 0;
static std::unordered_set<uint64_t> g_failedDonorTids;

// Active foreground playtime tracker for Tico retro ROM sessions launched via Full-RAM chainloader.
// Strictly main-loop-only (zero extra threads/locks), pauses cleanly on HOME suspend & Sleep Mode.
static constexpr const char* kActiveFullRamMetaPath     = "sdmc:/switch/ChrysalisNX/cache/active_fullram.txt";
static constexpr const char* kActiveFullRamMetaBak      = "sdmc:/switch/ChrysalisNX/cache/active_fullram.txt.bak";
static constexpr const char* kTicoPlaytimePendingPath   = "sdmc:/switch/ChrysalisNX/cache/tico_playtime_pending.log";
static std::string g_ticoSessionKey;
static bool        g_ticoFgActive = false;
static uint64_t    g_ticoFgStartTick = 0;
static uint64_t    g_ticoFgStartUtc = 0;
static bool        g_ticoSessionCounted = false;

static uint64_t ticoNowUtcSec() {
    u64 now = 0;
    if (R_SUCCEEDED(timeGetCurrentTime(TimeType_UserSystemClock, &now)) && now > 0) return static_cast<uint64_t>(now);
    if (R_SUCCEEDED(timeGetCurrentTime(TimeType_LocalSystemClock, &now)) && now > 0) return static_cast<uint64_t>(now);
    return 0ULL;
}

static void beginTicoPlaytimeTracking() {
    g_ticoSessionKey.clear();
    g_ticoFgActive = false;
    g_ticoFgStartTick = 0;
    g_ticoFgStartUtc = 0;
    g_ticoSessionCounted = false;
    if (g_sdCardRemoved.load(std::memory_order_acquire)) return;

    FILE* f = std::fopen(kActiveFullRamMetaPath, "rb");
    if (!f) f = std::fopen(kActiveFullRamMetaBak, "rb");
    if (!f) return;
    char line[512]{};
    const bool ok = (std::fgets(line, sizeof(line), f) != nullptr);
    std::fclose(f);
    if (!ok) return;

    std::string key(line);
    while (!key.empty() && (key.back() == '\n' || key.back() == '\r' || key.back() == '\t'))
        key.pop_back();
    if (key.rfind("tico:", 0) != 0 || key.find('\t') != std::string::npos) return;

    g_ticoSessionKey = std::move(key);
    g_ticoFgActive = true;
    g_ticoFgStartTick = armGetSystemTick();
    g_ticoFgStartUtc = ticoNowUtcSec();
    g_ticoSessionCounted = false;
    switchu::FileLog::log("[tico-playtime] tracking started key=%s", g_ticoSessionKey.c_str());
}

static void resumeTicoPlaytimeTracking(const char* reason) {
    if (g_ticoSessionKey.empty() || g_fullRamHomebrewDonorId == 0 || g_ticoFgActive) return;
    g_ticoFgStartTick = armGetSystemTick();
    g_ticoFgStartUtc = ticoNowUtcSec();
    g_ticoFgActive = true;
    switchu::FileLog::log("[tico-playtime] resumed (%s) key=%s",
                          reason ? reason : "-", g_ticoSessionKey.c_str());
}

static void pauseAndFlushTicoPlaytime(const char* reason, bool isAppExit, bool abnormalShortCrash) {
    if (g_ticoSessionKey.empty()) return;

    uint64_t elapsedSec = 0;
    if (g_ticoFgActive) {
        const uint64_t nowTick = armGetSystemTick();
        if (g_ticoFgStartTick != 0 && nowTick >= g_ticoFgStartTick) {
            elapsedSec = armTicksToNs(nowTick - g_ticoFgStartTick) / 1'000'000'000ULL;
            if (elapsedSec > 86400ULL) elapsedSec = 0; // Sanity cap against clock anomalies
        }
        g_ticoFgActive = false;
    }

    const bool skipBadLaunch = (abnormalShortCrash && !g_ticoSessionCounted && elapsedSec < 3ULL);
    if (!skipBadLaunch && (elapsedSec >= 1ULL || (isAppExit && !g_ticoSessionCounted))) {
        if (!g_sdCardRemoved.load(std::memory_order_acquire)) {
            const uint64_t endUtc = ticoNowUtcSec();
            const uint64_t startUtc = (g_ticoFgStartUtc > 0)
                ? g_ticoFgStartUtc
                : ((endUtc > elapsedSec) ? (endUtc - elapsedSec) : endUtc);
            const int isNewSession = g_ticoSessionCounted ? 0 : 1;

            std::error_code ec;
            std::filesystem::create_directories("sdmc:/switch/ChrysalisNX/cache", ec);
            if (FILE* f = std::fopen(kTicoPlaytimePendingPath, "ab")) {
                std::fprintf(f, "%s\t%llu\t%llu\t%llu\t%d\n",
                             g_ticoSessionKey.c_str(),
                             static_cast<unsigned long long>(startUtc),
                             static_cast<unsigned long long>(endUtc),
                             static_cast<unsigned long long>(elapsedSec),
                             isNewSession);
                std::fflush(f);
                std::fclose(f);
                g_ticoSessionCounted = true;
                switchu::FileLog::log("[tico-playtime] flushed (%s) key=%s +%llus newSess=%d exit=%d",
                                      reason ? reason : "-", g_ticoSessionKey.c_str(),
                                      static_cast<unsigned long long>(elapsedSec),
                                      isNewSession, isAppExit ? 1 : 0);
            }
        }
    }

    if (isAppExit) {
        g_ticoSessionKey.clear();
        g_ticoFgActive = false;
        g_ticoFgStartTick = 0;
        g_ticoFgStartUtc = 0;
        g_ticoSessionCounted = false;
    }
}

static void restoreChainloaderState(const char* reason);

static void clearFullRamHomebrewEcs(const char* reason) {
    pauseAndFlushTicoPlaytime(reason ? reason : "clear-ecs", /*isAppExit=*/true, /*abnormalShortCrash=*/false);
    g_fullRamLaunchStartTick = 0;
    if (g_fullRamHomebrewDonorId != 0) {
        const uint64_t donor = g_fullRamHomebrewDonorId;
        g_fullRamHomebrewDonorId = 0;
        switchu::daemon::presence::detail::g_activeDonorTid.store(0, std::memory_order_release);
        const Result rc = daemon::unregisterExternalContent(donor);
        switchu::FileLog::log("[homebrew-fullram] clear ECS donor=0x%016lX reason=%s rc=0x%X",
                              donor, reason ? reason : "-", rc);
    }
    if (!reason || (std::strcmp(reason, "chrysalis-hb-args") != 0 && std::strcmp(reason, "re-launch") != 0)) {
        std::remove(kActiveFullRamMetaPath);
        std::remove(kActiveFullRamMetaBak);
    }
    restoreChainloaderState(reason);
}
static Event g_generalChannelEvent{};
static bool g_generalChannelEventReady = false;
static std::atomic<bool> g_eventRefreshPending{false};
static std::atomic<bool> g_eventGcMountFailure{false};
static std::atomic<bool> g_psmVoltageCheckPending{false};
static std::atomic<Result> g_eventGcMountRc{0};
// Main-thread only: set on a GameCardMountFailure event, cleared once a forced
// catalog re-check has been queued (or after kGcMountRetryGiveUpNs).
static uint64_t g_gcMountRetryStartTick = 0;
static constexpr uint64_t kGcMountRetryDelayNs = 3'000'000'000ULL;
static constexpr uint64_t kGcMountRetryGiveUpNs = 20'000'000'000ULL;
static bool g_initialEventSkipped = false;
static uint64_t g_nextViewPollTick = 0;
static int  g_eventPollsRemaining = 0;
// Polling application views touches enough NS state to stutter the menu. Keep
// the settling window, but spread a small number of probes over twelve seconds
// instead of hammering it fifty times in ten seconds.
static constexpr uint64_t kViewPollInitialDelayNs = 50'000'000ULL;
static constexpr uint64_t kViewPollIntervalNs = 2'000'000'000ULL;
static constexpr int kViewPollAttempts = 6;
static uint64_t g_menuRelaunchCooldownUntilTick = 0;
static int  g_menuFastExitCount = 0;
// MenuReady for the current Album holder session. Used to detect BadGfxInit /
// early aborts that exit before the menu can talk to the daemon.
static bool g_menuReadyThisSession = false;
static std::atomic<bool> g_webClockSyncedThisBoot{false};
static int  g_menuGfxRelaunchTries = 0;
static uint64_t g_menuGfxRelaunchAtTick = 0;
static bool g_menuGfxRelaunchPending = false;
// After a boot or gfx relaunch, Album can stay "active" without MenuReady (black zombie).
// Monotonic wall-clock watchdog tears it down so we do not forward HOME forever into a dead holder.
static bool g_menuGfxAwaitingReady = false;
static uint64_t g_menuGfxReadyDeadlineTick = 0;
// Soft auto-retry is only for early exits WITHOUT a sticky gfx_fail marker.
// A probe fail (viInitialize 0xF601) means vi is already wounded - auto-relaunch
// was seen to hang then cascade into vi/omm. Hung MenuReady watchdog also never
// schedules another open.
static constexpr int kMenuGfxRelaunchMaxTries = 1;
static constexpr uint64_t kMenuGfxRelaunchDelayNsTry1 = 3'000'000'000ULL; // 3s before sole retry
static constexpr uint64_t kBootReadyWatchdogNs = 15'000'000'000ULL;       // 15s cold StartupBoot deadline
static constexpr uint64_t kGfxRelaunchReadyWatchdogNs = 12'000'000'000ULL; // 12s gfx relaunch deadline
static constexpr uint64_t kMenuRelaunchCooldownNs = 5'000'000'000ULL;      // 5s cooldown
static constexpr uint64_t kMenuGfxWatchdogTerminateNs = 2'000'000'000ULL;
// Early-exit window for soft retry when last_gfx_fail.txt is missing.
static constexpr uint64_t kMenuEarlyExitNs = 10'000'000'000ULL;
// Happy-path settle before Album launch. Idle stays snappy; suspended titles
// get a short vi/layer quiet window. Longer settle is only on soft retry.
static constexpr uint64_t kHomeMenuSettleNsIdle = 80'000'000ULL;        // ~80ms
// Was a fixed 300ms: with ChangeIntoForeground already in hand it is pure
// latency on every HOME press. 100ms default; sdmc:/config/SwitchU/home_settle_ms
// (plain integer, 0-1000) overrides it so the value can be A/B tested on device
// without a rebuild. A bad value only costs the existing gfx-fail relaunch path.
static constexpr uint64_t kHomeMenuSettleNsSuspendedDefault = 100'000'000ULL;
static constexpr const char* kHomeSettleOverridePath = "sdmc:/config/ChrysalisNX/home_settle_ms";
static uint64_t g_homeMenuSettleNsSuspended = kHomeMenuSettleNsSuspendedDefault;
static constexpr uint64_t kHomeMenuGfxFailSettleNs = 2'500'000'000ULL; // 2.5s before sole relaunch
// HOME asked for the foreground but AE never sent ChangeIntoForeground (it
// already arrived just before the request, e.g. right at an app launch). Past
// this, launch the menu anyway instead of ignoring every later HOME.
static constexpr uint64_t kHomeForegroundHandoffDeadlineNs = 2'000'000'000ULL; // 2s
static constexpr const char* kLastGfxFailPath = "sdmc:/config/ChrysalisNX/last_gfx_fail.txt";

// Chrysalis-NX extension commands & isolated paths
static constexpr uint32_t kChrysalisCmdRebootToHekate        = 47;
static constexpr uint32_t kChrysalisCmdLaunchHomebrewWithArgs = 48;
static constexpr uint32_t kChrysalisCmdLaunchShop            = 49;
static constexpr uint32_t kChrysalisCmdLaunchWebBrowser      = 50;
static constexpr uint32_t kChrysalisCmdStartGamepadPairing   = 51;
static constexpr uint32_t kChrysalisCmdStopGamepadPairing    = 52;
struct ChrysalisHomebrewWithArgsPayload {
    char path[0x300];
    char argv[0x800];
    uint8_t full_ram; // 0 = applet uLoader, 1 = Full-RAM 36-bit, 2 = Full-RAM 39-bit (Chromium NX)
    uint8_t _pad[7];
};
static_assert(sizeof(ChrysalisHomebrewWithArgsPayload) == 0x300 + 0x800 + 8);
struct ChrysalisWebBrowserPayload {
    char url[0x400];
};
static_assert(sizeof(ChrysalisWebBrowserPayload) == 0x400);

static constexpr const char* kChrysalisLoaderExefsPath      = "/switch/ChrysalisNX/bin/loader";
static constexpr const char* kChrysalisAppLoaderExefsPath   = "/switch/ChrysalisNX/bin/loader_app";
static constexpr const char* kChrysalisAppLoader39ExefsPath = "/switch/ChrysalisNX/bin/loader_app_39bit";
static constexpr const char* kChrysalisChainloaderNro       = "sdmc:/switch/ChrysalisNX/bin/chainloader.nro";
static constexpr const char* kChrysalisManagerNro           = "sdmc:/switch/ChrysalisManager/ChrysalisManager.nro";
static constexpr const char* kBootStrikesPath            = "sdmc:/config/ChrysalisNX/boot_strikes.bin";
static constexpr const char* kRecoveryFlagPath           = "sdmc:/config/ChrysalisNX/recovery.flag";
static constexpr const char* kActiveExefsNspPath         = "sdmc:/atmosphere/contents/0100000000001000/exefs.nsp";
static constexpr const char* kDisabledExefsNspPath       = "sdmc:/atmosphere/contents/0100000000001000/exefs.nsp.disabled";

static const char* resolveLoaderExefsPath(bool appLoader, bool need39Bit = false) {
    (void)need39Bit;
    struct stat stMain{};
    struct stat stNpdm{};
    // Always prefer 39-bit Full-RAM nx-hbloader (address_space_type=3, 1023 handles),
    // matching stock Atmosphere hbl.nsp Title Override so modern homebrew (AniPMSwitch,
    // Chromium NX, emulators, media players, ports) never hit 36-bit ASLR or 512-handle limits.
    if (appLoader) {
        std::string p39Main = std::string("sdmc:") + kChrysalisAppLoader39ExefsPath + "/main";
        std::string p39Npdm = std::string("sdmc:") + kChrysalisAppLoader39ExefsPath + "/main.npdm";
        if (stat(p39Main.c_str(), &stMain) == 0 && stat(p39Npdm.c_str(), &stNpdm) == 0) {
            return kChrysalisAppLoader39ExefsPath;
        }
        return kChrysalisAppLoaderExefsPath;
    }
    return kChrysalisLoaderExefsPath;
}

static bool pathNeeds39BitAddressSpace(const char* path) {
    if (!path || !path[0]) return false;
    std::string low(path);
    for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return low.find("chromium-nx") != std::string::npos;
}
static uint64_t g_lastMenuLaunchTick = 0;
static uint64_t g_lastMenuLaunchSuspended = 0;
static const char* g_lastMenuLaunchSource = "unknown";
static s32      g_lastRecordCount = 0;
static uint64_t g_lastRecordTids[1024] = {};
static uint32_t g_lastViewFlags[1024]  = {};
static uint64_t g_lastRecordUpdated[1024] = {};
static uint16_t g_lastRecordMeta[1024] = {};
static bool     g_lastRecordSnapshotValid = false;
static bool     g_viewsFlagChangedSinceCatalog = false;

static inline uint16_t packRecordMeta(const switchu::ns::ExtApplicationRecord& r) {
    return static_cast<uint16_t>((static_cast<uint16_t>(r.last_event) << 8) | r.attributes);
}

static constexpr s32 kMaxTrackedApplicationRecords = 1024;
static constexpr s32 kApplicationRecordChunkCount = 30;

struct DaemonAppCatalogEntry {
    uint64_t titleId = 0;
    uint32_t viewFlags = 0;
    bool startupUserKnown = false;
    uint8_t startupUserAccount = 1;
    uint8_t startupUserAccountOption = 0;
    std::string name;
};

static std::vector<DaemonAppCatalogEntry> g_appCatalog;
static std::atomic<bool> g_appCatalogRefreshPending{false};
// Boot: when applist.bin from the previous session is on the SD card the menu
// can launch immediately from it, and the (multi-second on a cold boot)
// rebuild runs after MenuReady instead of in front of the menu launch. The
// deferred rebuild pushes AppRecordsChanged only if the bytes actually differ
// from the file the menu already loaded.
static bool g_bootCatalogRebuildPending = false;
// The menu's boot-time SetLockScreen push blocks until the daemon answers. A
// rebuild that starts right at MenuReady held that answer for ~4s and kept the
// first frame grey, so wait for it (or a 15s safety timeout) before rebuilding.
static bool g_bootLockScreenSeen = false;
// Same stall on every HOME return: a record-event rebuild that starts right at
// MenuReady (~200ms hold) was holding the menu's SetLockScreen answer for
// ~650ms (logged push=673ms, first frame 2.0s vs 1.3s). Keep rebuilds off
// until the menu has had its SetLockScreen answered, capped at 3s.
static uint64_t g_menuReadyTick = 0;
static bool g_menuLockScreenSeenThisSession = false;
static constexpr uint64_t kMenuInitSettleMaxNs = 3'000'000'000ULL;
static uint64_t g_bootCatalogScheduledTick = 0;
static constexpr uint64_t kBootRebuildMaxWaitNs = 15'000'000'000ULL;
// A catalogue rebuild can complete while a full-application homebrew owns the
// foreground and the menu process is absent. Preserve that edge so the freshly
// relaunched menu receives one coalesced refresh instead of keeping a stale
// catalogue until the daemon is restarted.
static std::atomic<bool> g_catalogChangedWhileMenuAway{false};
static uint64_t g_catalogHoldStartTick = 0;
static uint64_t g_catalogHoldNs = 0;
static constexpr uint64_t kCatalogHoldAfterHomeNs = 2'000'000'000ULL;
static constexpr uint64_t kCatalogHoldAfterMenuLaunchNs = 800'000'000ULL;
static constexpr uint64_t kCatalogHoldAfterMenuReadyNs = 200'000'000ULL;
// Close Software / homebrew Exit: menu soft-lands while ns/SD catalog work
// would otherwise hitch navigation. Hold longer than HOME (game still resident
// there; here the title just died and FS is often busiest).
static constexpr uint64_t kCatalogHoldAfterAppExitNs = 5'000'000'000ULL;
static constexpr const char* kAppCatalogPath = "sdmc:/config/ChrysalisNX/applist.bin";
static constexpr const char* kAppCatalogTmpPath = "sdmc:/config/ChrysalisNX/applist.tmp";
static constexpr const char* kAppCatalogBackupPath = "sdmc:/config/ChrysalisNX/applist.bak";
static std::mutex g_controlCacheQueueMutex;
static std::vector<uint64_t> g_controlCacheQueue;
static std::atomic<bool> g_controlCacheRefreshPending{false};
static std::atomic<uint64_t> g_controlCacheHoldStartTick{0};
static constexpr uint64_t kControlCacheCoalesceNs = 600'000'000ULL;

static daemon::SystemActionQueue g_actionQueue;
static smi::OperationOutcome g_lastOperationFailure{};
static std::atomic<bool> g_sleepInProgress{false};
static bool g_systemHasForeground = true; // updated by AE messages 1 (FG) / 2 (BG)
static bool g_foregroundAppletActive = false;
static bool g_pendingForegroundAppletHome = false;
static bool g_pendingHomeMenuLaunch = false;
static const char* g_pendingHomeMenuSource = nullptr;
static uint64_t g_pendingHomeMenuStartedAt = 0;
static uint64_t g_pendingHomeMenuRetryAt = 0;
static constexpr uint64_t kHomeMenuRetryNs = 2'000'000'000ULL;
// MainMenu for HOME; LockScreen when waking with Lock enabled + suspended game.
static smi::MenuStartMode g_pendingHomeMenuMode = smi::MenuStartMode::MainMenu;
// Non-zero when mode is LockScreen (menu startLocked belt).
static uint8_t g_pendingHomeMenuLockWake = 0;
// True when a running app owned foreground at HOME-arm time: ignore cached
// g_systemHasForeground (which can be stale from menu teardown) and always
// issue appletRequestToGetForeground() + wait for a fresh ChangeIntoForeground.
static bool g_pendingHomeNeedFreshFg = false;
// Published from the main thread for background workers (e.g. controlCacheThreadFunc)
// so background threads never read non-atomic main-thread state.
static std::atomic<bool> g_deferBackgroundWork{false};

static void clearPendingHomeMenuLaunch() {
    g_pendingHomeMenuLaunch = false;
    g_pendingHomeMenuSource = nullptr;
    g_pendingHomeMenuStartedAt = 0;
    g_pendingHomeMenuRetryAt = 0;
    g_pendingHomeMenuMode = smi::MenuStartMode::MainMenu;
    g_pendingHomeMenuLockWake = 0;
    g_pendingHomeNeedFreshFg = false;
}

static bool shouldDeferViewPolling() {
    // Hold off views/catalog while asleep or while a HOME handoff is in flight.
    if (g_sleepInProgress.load() || g_pendingHomeMenuLaunch)
        return true;
    // Never stall the daemon main thread while SwitchU menu is still booting
    // (delays MenuReady and stretches return/leave-splash on large libraries).
    if (daemon::menu_la::isActive() && !g_menuReadyThisSession)
        return true;
    return daemon::app::isRunning() &&
           daemon::app::hasForeground() &&
           !daemon::menu_la::isActive() &&
           !g_foregroundAppletActive;
}

static void updateDeferBackgroundWork() {
    const bool defer = shouldDeferViewPolling();
    const bool prev = g_deferBackgroundWork.exchange(defer, std::memory_order_acq_rel);
    if (prev && !defer) {
        ueventSignal(&g_controlCacheWakeEvent);
    }
}

// Catalog rebuild is ~1–2s of SD meta reads. Never overlap it with menu init:
// the 2s post-launch hold expires before MenuReady, which was starving first
// frame after #1 deferred the rebuild into the HOME return path.
static bool shouldDeferCatalogRebuild() {
    if (shouldDeferViewPolling())
        return true;
    if (daemon::menu_la::isActive() && !g_menuReadyThisSession)
        return true;
    if (daemon::menu_la::isActive() && g_menuReadyThisSession &&
        !g_menuLockScreenSeenThisSession &&
        armTicksToNs(armGetSystemTick() - g_menuReadyTick) < kMenuInitSettleMaxNs)
        return true;
    return false;
}

static uint64_t elapsedNsSince(uint64_t startTick) {
    return armTicksToNs(armGetSystemTick() - startTick);
}

static unsigned long tickMsNow() {
    return static_cast<unsigned long>(armTicksToNs(armGetSystemTick()) / 1'000'000ULL);
}

static unsigned long elapsedMsSince(uint64_t startTick) {
    return static_cast<unsigned long>(elapsedNsSince(startTick) / 1'000'000ULL);
}

static uint64_t catalogHoldRemainingNs() {
    if (g_catalogHoldStartTick == 0)
        return 0;
    const uint64_t elapsed = elapsedNsSince(g_catalogHoldStartTick);
    return elapsed >= g_catalogHoldNs ? 0 : g_catalogHoldNs - elapsed;
}

static void armCatalogHold(uint64_t holdNs) {
    g_catalogHoldStartTick = armGetSystemTick();
    g_catalogHoldNs = holdNs;
}

static void shortenCatalogHold(uint64_t holdNs) {
    if (catalogHoldRemainingNs() > holdNs)
        armCatalogHold(holdNs);
}

static void clearCatalogHold() {
    g_catalogHoldStartTick = 0;
    g_catalogHoldNs = 0;
}

static bool controlCacheHoldActive() {
    const uint64_t startTick = g_controlCacheHoldStartTick.load();
    return startTick != 0 && elapsedNsSince(startTick) < kControlCacheCoalesceNs;
}

static bool listApplicationRecords(std::vector<switchu::ns::ExtApplicationRecord>& records,
                                   const char* tag) {
    records.clear();

    switchu::ns::ExtApplicationRecord chunk[kApplicationRecordChunkCount] = {};
    s32 offset = 0;
    while (offset < kMaxTrackedApplicationRecords) {
        s32 readCount = 0;
        Result rc = nsListApplicationRecord(
            reinterpret_cast<NsApplicationRecord*>(chunk),
            kApplicationRecordChunkCount,
            offset,
            &readCount);
        if (R_FAILED(rc)) {
            switchu::FileLog::log("[%s] nsListApplicationRecord FAIL: 0x%X offset=%d",
                                  tag, rc, offset);
            records.clear();
            return false;
        }
        if (readCount <= 0)
            break;

        const s32 remaining = kMaxTrackedApplicationRecords - offset;
        const s32 appendCount = readCount > remaining ? remaining : readCount;
        records.insert(records.end(), chunk, chunk + appendCount);
        offset += readCount;

        if (readCount < kApplicationRecordChunkCount)
            break;
    }

    std::sort(records.begin(), records.end(),
              [](const switchu::ns::ExtApplicationRecord& a,
                 const switchu::ns::ExtApplicationRecord& b) {
                  return a.id < b.id;
              });
    return true;
}

static bool queryApplicationViews(const std::vector<switchu::ns::ExtApplicationRecord>& records,
                                  std::vector<switchu::ns::ExtApplicationView>& views,
                                  const char* tag) {
    views.clear();
    if (records.empty())
        return true;

    std::vector<uint64_t> tids(records.size());
    for (size_t i = 0; i < records.size(); ++i)
        tids[i] = records[i].id;

    views.resize(records.size());
    Result rc = switchu::ns::queryApplicationViews(
        tids.data(),
        static_cast<int>(tids.size()),
        views.data());
    if (R_FAILED(rc)) {
        switchu::FileLog::log("[%s] queryApplicationViews FAIL: 0x%X", tag, rc);
        std::fill(views.begin(), views.end(), switchu::ns::ExtApplicationView{});
        return false;
    }

    return true;
}

// In-RAM copy of the on-disk control-cache .meta files that the catalog needs
// (display name + startup-user policy). A rebuild used to open one .meta file
// per installed title (plus a second open for the hasMeta() check) on the
// daemon's single main thread: ~1.6-2 s for ~175 titles, long enough to starve
// the HOME handshake and to fight the menu for the SD card. Only successful
// reads are cached; the control-cache worker only writes a title's .meta when
// none exists, so a positive entry never goes stale except on uninstall (see
// invalidateControlMeta in purgeRemovedControlCache).
struct CachedControlMeta {
    bool present = false;
    uint8_t startupUserAccount = 1;
    uint8_t startupUserAccountOption = 0;
    std::string name;
};
static std::mutex g_controlMetaCacheMutex;
static std::unordered_map<uint64_t, CachedControlMeta> g_controlMetaCache;

static bool lookupControlMetaCachedOnly(uint64_t titleId, CachedControlMeta& out) {
    std::lock_guard<std::mutex> lock(g_controlMetaCacheMutex);
    const auto it = g_controlMetaCache.find(titleId);
    if (it == g_controlMetaCache.end())
        return false;
    out = it->second;
    return true;
}

static CachedControlMeta lookupControlMeta(uint64_t titleId) {
    CachedControlMeta cached;
    if (lookupControlMetaCachedOnly(titleId, cached))
        return cached;

    CachedControlMeta out;
    if (g_sdCardRemoved.load(std::memory_order_acquire))
        return out;
    switchu::control_cache::Meta meta{};
    if (!switchu::control_cache::readMeta(titleId, meta))
        return out;

    out.present = true;
    out.startupUserAccount = meta.startup_user_account;
    out.startupUserAccountOption = meta.startup_user_account_option;
    const std::size_t nameLength = strnlen(meta.name, sizeof(meta.name));
    if (nameLength > 0 &&
        switchu::control_cache::isValidUtf8(meta.name, nameLength + 1)) {
        out.name.assign(meta.name, nameLength);
    }

    std::lock_guard<std::mutex> lock(g_controlMetaCacheMutex);
    g_controlMetaCache[titleId] = out;
    return out;
}

static void invalidateControlMeta(uint64_t titleId) {
    std::lock_guard<std::mutex> lock(g_controlMetaCacheMutex);
    g_controlMetaCache.erase(titleId);
}

static void enqueueControlCacheRecords(const std::vector<switchu::ns::ExtApplicationRecord>& records) {
    bool queued = false;
    std::lock_guard<std::mutex> lock(g_controlCacheQueueMutex);
    for (const auto& record : records) {
        if (record.id == 0)
            continue;
        CachedControlMeta cached;
        if (lookupControlMetaCachedOnly(record.id, cached) && cached.present)
            continue;
        if (std::find(g_controlCacheQueue.begin(), g_controlCacheQueue.end(), record.id) ==
            g_controlCacheQueue.end()) {
            g_controlCacheQueue.push_back(record.id);
            queued = true;
        }
    }
    if (queued)
        ueventSignal(&g_controlCacheWakeEvent);
}

static bool hasPendingControlCacheTitles() {
    std::lock_guard<std::mutex> lock(g_controlCacheQueueMutex);
    return !g_controlCacheQueue.empty();
}

static bool popControlCacheTitle(uint64_t& outTitleId) {
    std::lock_guard<std::mutex> lock(g_controlCacheQueueMutex);
    if (g_controlCacheQueue.empty())
        return false;

    outTitleId = g_controlCacheQueue.front();
    g_controlCacheQueue.erase(g_controlCacheQueue.begin());
    return true;
}

// Last catalog bytes successfully published to kAppCatalogPath. Record-update
// events fire on every game launch/close (play-time bookkeeping) without any
// title or name changing, so most rebuilds produce byte-identical output.
static std::string g_lastCatalogBytes;
static bool g_lastCatalogBytesValid = false;

static std::string serializeAppCatalog() {
    std::string out;
    out.reserve(sizeof(uint32_t) + g_appCatalog.size() * (sizeof(smi::AppEntryHeader) + 48));
    const uint32_t count = static_cast<uint32_t>(g_appCatalog.size());
    out.append(reinterpret_cast<const char*>(&count), sizeof(count));
    for (const auto& ent : g_appCatalog) {
        smi::AppEntryHeader eh{};
        eh.title_id = ent.titleId;
        eh.name_len = static_cast<uint32_t>(ent.name.size());
        eh.icon_data_len = 0;
        eh.view_flags = ent.viewFlags;
        eh.startup_user_account = ent.startupUserAccount;
        eh.startup_user_account_option = ent.startupUserAccountOption;
        eh.startup_user_known = ent.startupUserKnown ? 1 : 0;
        out.append(reinterpret_cast<const char*>(&eh), sizeof(eh));
        if (eh.name_len > 0)
            out.append(ent.name.data(), eh.name_len);
    }
    return out;
}

static bool writeAppCatalogFile(bool* outSkipped = nullptr) {
    if (outSkipped)
        *outSkipped = false;
    if (g_sdCardRemoved.load(std::memory_order_acquire))
        return false;

    std::error_code fsEc;
    const std::string bytes = serializeAppCatalog();
    if (g_lastCatalogBytesValid && bytes == g_lastCatalogBytes &&
        std::filesystem::exists(kAppCatalogPath, fsEc)) {
        if (outSkipped)
            *outSkipped = true;
        return true;
    }
    fsEc.clear();

    std::filesystem::create_directory("sdmc:/config", fsEc);
    fsEc.clear();
    std::filesystem::create_directory("sdmc:/config/ChrysalisNX", fsEc);

    std::ofstream f(kAppCatalogTmpPath, std::ios::binary | std::ios::trunc);
    if (!f.is_open()) {
        switchu::FileLog::log("[catalog] fopen tmp FAIL");
        return false;
    }

    bool ok = static_cast<bool>(f.write(bytes.data(), static_cast<std::streamsize>(bytes.size())));

    f.close();
    ok = ok && static_cast<bool>(f);
    if (!ok) {
        fsEc.clear();
        std::filesystem::remove(kAppCatalogTmpPath, fsEc);
        switchu::FileLog::log("[catalog] write FAIL");
        return false;
    }

    // FAT does not guarantee replace-existing rename semantics. Keep the last
    // complete catalog in applist.bak until the new applist.bin is renamed AND
    // committed to the SD card so a power loss never leaves a corrupt catalog.
    fsEc.clear();
    std::filesystem::remove(kAppCatalogBackupPath, fsEc);
    fsEc.clear();
    const bool hadMain = std::filesystem::exists(kAppCatalogPath, fsEc);
    if (hadMain) {
        fsEc.clear();
        std::filesystem::rename(kAppCatalogPath, kAppCatalogBackupPath, fsEc);
        if (fsEc) {
            std::filesystem::remove(kAppCatalogTmpPath, fsEc);
            switchu::FileLog::log("[catalog] backup rename FAIL");
            return false;
        }
    }

    fsEc.clear();
    std::filesystem::rename(kAppCatalogTmpPath, kAppCatalogPath, fsEc);
    if (fsEc) {
        std::error_code restoreEc;
        if (hadMain && std::filesystem::exists(kAppCatalogBackupPath, restoreEc)) {
            restoreEc.clear();
            std::filesystem::rename(kAppCatalogBackupPath, kAppCatalogPath, restoreEc);
        }
        fsEc.clear();
        std::filesystem::remove(kAppCatalogTmpPath, fsEc);
        switchu::FileLog::log("[catalog] commit rename FAIL restore=%d",
                              restoreEc ? 0 : 1);
        return false;
    }

    if (!switchu::commitSdCard("applist-write")) {
        std::error_code restoreEc;
        if (hadMain && std::filesystem::exists(kAppCatalogBackupPath, restoreEc)) {
            restoreEc.clear();
            std::filesystem::remove(kAppCatalogPath, restoreEc);
            restoreEc.clear();
            std::filesystem::rename(kAppCatalogBackupPath, kAppCatalogPath, restoreEc);
            switchu::commitSdCard("applist-rollback");
        }
        switchu::FileLog::log("[catalog] commitSdCard FAIL");
        return false;
    }

    fsEc.clear();
    std::filesystem::remove(kAppCatalogBackupPath, fsEc);
    g_lastCatalogBytes = bytes;
    g_lastCatalogBytesValid = true;
    return true;
}

// Boot fast path: treat the applist.bin left by the previous session as the
// catalog the menu is about to read, and remember its bytes so the deferred
// rebuild can tell whether anything really changed.
// Seeded view_flags from applist.bin on warm boot so boot-deferred catalog
// rebuilds can reuse cached flags for unchanged titles instead of stalling for
// minutes running queryApplicationViews on 500+ titles.
static std::mutex g_seededViewFlagsMutex;
static std::unordered_map<uint64_t, uint32_t> g_seededViewFlags;

// Safely capped well below Stratosphere's allocator capacity (5 MiB) so a
// corrupt or huge applist.bin can never trigger OOM on startup.
static constexpr std::streamoff kMaxCatalogSeedFileBytes = 1024 * 1024;

static bool seedCatalogFromFile(const char* path) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f.is_open())
        return false;
    const std::streamoff size = f.tellg();
    // Header is a u32 count; entries are >= sizeof(AppEntryHeader) each.
    if (size < static_cast<std::streamoff>(sizeof(uint32_t)) ||
        size > kMaxCatalogSeedFileBytes)
        return false;
    f.seekg(0, std::ios::beg);
    std::string bytes(static_cast<size_t>(size), '\0');
    if (!f.read(bytes.data(), size))
        return false;
    uint32_t count = 0;
    std::memcpy(&count, bytes.data(), sizeof(count));
    if (count == 0 ||
        count > static_cast<uint32_t>(kMaxTrackedApplicationRecords) ||
        bytes.size() < sizeof(count) + static_cast<size_t>(count) * sizeof(smi::AppEntryHeader))
        return false;
    // Also seed the in-RAM meta cache from the same file so the deferred
    // rebuild does not reopen ~170 .meta files on a cold SD. applist.bin was
    // itself built from those .meta files (name + startup-user policy). Spot
    // check that the control cache still exists first, otherwise (cache wiped
    // by hand) fall back to the normal path that regenerates it.
    struct SeedEntry { uint64_t tid; CachedControlMeta meta; };
    std::vector<SeedEntry> seeds;
    seeds.reserve(count);
    std::unordered_map<uint64_t, uint32_t> seededViews;
    seededViews.reserve(static_cast<size_t>(count) * 2 + 1);
    size_t pos = sizeof(count);
    for (uint32_t i = 0; i < count; ++i) {
        smi::AppEntryHeader eh{};
        if (pos + sizeof(eh) > bytes.size())
            return false; // Reject truncated file
        std::memcpy(&eh, bytes.data() + pos, sizeof(eh));
        pos += sizeof(eh);
        if (eh.name_len > bytes.size() - pos ||
            eh.icon_data_len > bytes.size() - pos - eh.name_len)
            return false; // Reject truncated entry / overflow
        const size_t payload = static_cast<size_t>(eh.name_len) + eh.icon_data_len;
        if (eh.title_id != 0)
            seededViews[eh.title_id] = eh.view_flags;
        if (eh.title_id != 0 && eh.startup_user_known != 0) {
            SeedEntry s;
            s.tid = eh.title_id;
            s.meta.present = true;
            s.meta.startupUserAccount = eh.startup_user_account;
            s.meta.startupUserAccountOption = eh.startup_user_account_option;
            char fallbackName[17] = {};
            std::snprintf(fallbackName, sizeof(fallbackName), "%016lX",
                          static_cast<unsigned long>(eh.title_id));
            std::string name(bytes.data() + pos, eh.name_len);
            if (name != fallbackName)
                s.meta.name = std::move(name);
            seeds.push_back(std::move(s));
        }
        pos += payload;
    }
    if (pos != bytes.size())
        return false; // Reject trailing mismatch

    if (!seeds.empty() && switchu::control_cache::hasMeta(seeds.front().tid) &&
        switchu::control_cache::hasMeta(seeds.back().tid)) {
        std::lock_guard<std::mutex> lock(g_controlMetaCacheMutex);
        for (auto& s : seeds)
            g_controlMetaCache[s.tid] = std::move(s.meta);
        switchu::FileLog::log("[catalog] seeded %u meta entries from %s",
                              static_cast<unsigned>(seeds.size()), path);
    }

    {
        std::lock_guard<std::mutex> lock(g_seededViewFlagsMutex);
        g_seededViewFlags = std::move(seededViews);
    }

    g_lastCatalogBytes = std::move(bytes);
    g_lastCatalogBytesValid = true;
    return true;
}

static bool seedCatalogFromDisk() {
    if (seedCatalogFromFile(kAppCatalogPath))
        return true;
    // Recover from applist.bak if power was lost mid-rename or applist.bin was truncated.
    if (seedCatalogFromFile(kAppCatalogBackupPath)) {
        std::error_code ec;
        std::filesystem::remove(kAppCatalogPath, ec);
        ec.clear();
        std::filesystem::rename(kAppCatalogBackupPath, kAppCatalogPath, ec);
        if (!ec) {
            switchu::commitSdCard("applist-bak-recover");
            switchu::FileLog::log("[catalog] recovered applist.bin from applist.bak");
        } else {
            switchu::FileLog::log("[catalog] seeded from applist.bak (promote ec=%d)", ec.value());
        }
        return true;
    }
    return false;
}

static bool rewriteAppCatalogFromLastSnapshot() {
    if (g_sdCardRemoved.load(std::memory_order_acquire))
        return false;
    if (!g_lastRecordSnapshotValid || g_lastRecordCount <= 0)
        return false;

    const s32 count = std::min<s32>(g_lastRecordCount, kMaxTrackedApplicationRecords);
    g_appCatalog.clear();
    g_appCatalog.reserve(static_cast<size_t>(count));
    for (s32 i = 0; i < count; ++i) {
        const uint64_t tid = g_lastRecordTids[i];
        DaemonAppCatalogEntry ent;
        ent.titleId = tid;
        ent.viewFlags = g_lastViewFlags[i];
        char fallbackName[17] = {};
        std::snprintf(fallbackName, sizeof(fallbackName), "%016lX",
                      static_cast<unsigned long>(tid));
        ent.name = fallbackName;

        CachedControlMeta meta;
        if (lookupControlMetaCachedOnly(tid, meta) && meta.present) {
            if (!meta.name.empty())
                ent.name = meta.name;
            ent.startupUserAccount = meta.startupUserAccount;
            ent.startupUserAccountOption = meta.startupUserAccountOption;
            ent.startupUserKnown = true;
        }
        g_appCatalog.push_back(std::move(ent));
    }

    bool writeSkipped = false;
    const bool ok = writeAppCatalogFile(&writeSkipped);
    switchu::FileLog::log("[catalog] control-cache rewrite apps=%d ok=%d skipped=%d",
                          static_cast<int>(g_appCatalog.size()),
                          ok ? 1 : 0, writeSkipped ? 1 : 0);
    g_appCatalog.clear();
    g_appCatalog.shrink_to_fit();
    return ok && !writeSkipped;
}

static void queryApplicationViewsBootSeeded(
    const std::vector<switchu::ns::ExtApplicationRecord>& records,
    std::vector<switchu::ns::ExtApplicationView>& outViews) {
    std::unordered_map<uint64_t, uint32_t> seeded;
    {
        std::lock_guard<std::mutex> lock(g_seededViewFlagsMutex);
        seeded.swap(g_seededViewFlags);
    }
    if (seeded.empty()) {
        queryApplicationViews(records, outViews, "catalog");
        return;
    }

    outViews.assign(records.size(), switchu::ns::ExtApplicationView{});
    std::vector<switchu::ns::ExtApplicationRecord> deltaRecords;
    std::vector<size_t> deltaIndices;
    size_t reused = 0;

    for (size_t i = 0; i < records.size(); ++i) {
        const auto it = seeded.find(records[i].id);
        if (it != seeded.end()) {
            const uint32_t flags = it->second;
            const bool isDownloading =
                switchu::ns::viewHasFlag(flags, switchu::ns::AppViewFlag_IsDownloading);
            const bool isGameCard =
                switchu::ns::viewHasFlag(flags, switchu::ns::AppViewFlag_IsGameCard);
            if (!isDownloading && !isGameCard) {
                outViews[i].flags = flags;
                ++reused;
                continue;
            }
        }
        deltaRecords.push_back(records[i]);
        deltaIndices.push_back(i);
    }

    if (!deltaRecords.empty()) {
        std::vector<switchu::ns::ExtApplicationView> deltaViews;
        if (queryApplicationViews(deltaRecords, deltaViews, "catalog-boot-delta")) {
            for (size_t k = 0; k < deltaRecords.size() && k < deltaViews.size(); ++k)
                outViews[deltaIndices[k]] = deltaViews[k];
        }
    }

    switchu::FileLog::log(
        "[catalog] boot-deferred reused %zu cached view(s), queried %zu delta",
        reused, deltaRecords.size());
}

// Last-known per-title state from the previous published catalog. Lets a
// record-event rebuild reuse NS view flags for titles whose record stamp and
// flags are unchanged, instead of re-querying all ~170 titles (6s cold).
struct KnownViewState {
    uint32_t flags = 0;
    uint64_t updated = 0;
    uint16_t meta = 0;
};

// Record-event rebuilds: reuse last-known flags for titles whose record stamp
// (last_updated / packed meta) is unchanged and which are neither gamecard nor
// downloading. Only new/changed/gamecard/downloading titles hit ns.
static void queryApplicationViewsDelta(
    const std::vector<switchu::ns::ExtApplicationRecord>& records,
    std::vector<switchu::ns::ExtApplicationView>& outViews,
    const std::unordered_map<uint64_t, KnownViewState>& known) {
    if (known.empty()) {
        queryApplicationViews(records, outViews, "catalog");
        return;
    }

    outViews.assign(records.size(), switchu::ns::ExtApplicationView{});
    std::vector<switchu::ns::ExtApplicationRecord> deltaRecords;
    std::vector<size_t> deltaIndices;
    size_t reused = 0;

    for (size_t i = 0; i < records.size(); ++i) {
        const auto it = known.find(records[i].id);
        if (it != known.end()) {
            const KnownViewState& k = it->second;
            const bool changed = records[i].last_updated != k.updated ||
                                 packRecordMeta(records[i]) != k.meta;
            const bool isDownloading =
                switchu::ns::viewHasFlag(k.flags, switchu::ns::AppViewFlag_IsDownloading);
            const bool isGameCard =
                switchu::ns::viewHasFlag(k.flags, switchu::ns::AppViewFlag_IsGameCard);
            if (!changed && !isDownloading && !isGameCard) {
                outViews[i].flags = k.flags;
                ++reused;
                continue;
            }
        }
        deltaRecords.push_back(records[i]);
        deltaIndices.push_back(i);
    }

    if (!deltaRecords.empty()) {
        std::vector<switchu::ns::ExtApplicationView> deltaViews;
        const bool ok = queryApplicationViews(deltaRecords, deltaViews, "catalog-delta");
        for (size_t k = 0; k < deltaRecords.size(); ++k) {
            const size_t idx = deltaIndices[k];
            if (ok && k < deltaViews.size()) {
                outViews[idx] = deltaViews[k];
            } else {
                // Query failed: keep last-known flags rather than publishing 0.
                const auto it = known.find(deltaRecords[k].id);
                if (it != known.end())
                    outViews[idx].flags = it->second.flags;
            }
        }
    }

    switchu::FileLog::log(
        "[catalog] delta reused %zu cached view(s), queried %zu delta",
        reused, deltaRecords.size());
}

static void loadHomeSettleOverride() {
    std::ifstream f(kHomeSettleOverridePath);
    if (!f.is_open())
        return;
    long ms = -1;
    f >> ms;
    if (ms < 0 || ms > 1000) {
        switchu::FileLog::log("[settle] ignoring invalid %s", kHomeSettleOverridePath);
        return;
    }
    g_homeMenuSettleNsSuspended = static_cast<uint64_t>(ms) * 1'000'000ULL;
    switchu::FileLog::log("[settle] suspended-title HOME settle override=%ldms", ms);
}

static void purgeRemovedControlCache(
    const std::vector<switchu::ns::ExtApplicationRecord>& records) {
    if (g_lastRecordCount <= 0)
        return;

    int purged = 0;
    for (s32 i = 0; i < g_lastRecordCount && i < kMaxTrackedApplicationRecords; ++i) {
        const uint64_t tid = g_lastRecordTids[i];
        if (tid == 0)
            continue;

        bool stillInstalled = false;
        for (const auto& record : records) {
            if (record.id == tid) {
                stillInstalled = true;
                break;
            }
        }
        if (stillInstalled)
            continue;

        invalidateControlMeta(tid);
        if (switchu::control_cache::remove(tid))
            ++purged;
    }

    if (purged > 0)
        switchu::FileLog::log("[control-cache] purged %d stale title(s) after uninstall",
                              purged);
}

// A rebuild is: list records + cache bookkeeping (fast), query the per-title
// application views through ns (1.4s warm, 7.5s on a cold boot for ~170
// titles), then resolve names/flags and publish applist.bin. All ns work used
// to run on the daemon main thread (and later only views moved off); listing
// records can also stall and freeze SMI / Close Software, so the async path
// keeps both list + views on the worker (see startAsyncCatalogRebuild).
struct CatalogRebuildCtx {
    const char* reason = "?";
    uint64_t startedAt = 0;
    unsigned long recordsDoneMs = 0;
    unsigned long metaLoadDoneMs = 0;
    unsigned long viewsDoneMs = 0;
    std::vector<switchu::ns::ExtApplicationRecord> records;
    std::vector<switchu::ns::ExtApplicationView> views;
    std::unordered_map<uint64_t, KnownViewState> knownViews;
};

// Shared catalog bookkeeping that must stay on the main thread (touches
// g_lastRecordTids / control-cache invalidation used by finishCatalogRebuild).
static void applyCatalogRebuildBookkeeping(CatalogRebuildCtx& ctx) {
    const uint64_t bookStart = armGetSystemTick();
    purgeRemovedControlCache(ctx.records);
    enqueueControlCacheRecords(ctx.records);
    ctx.metaLoadDoneMs = elapsedMsSince(bookStart);
}

static bool beginCatalogRebuild(const char* reason, CatalogRebuildCtx& ctx) {
    ctx.reason = reason ? reason : "?";
    ctx.startedAt = armGetSystemTick();
    switchu::FileLog::log("[catalog] rebuild start reason=%s tick_ms=%lu",
                          ctx.reason, tickMsNow());
    if (!listApplicationRecords(ctx.records, "catalog")) {
        switchu::FileLog::log("[catalog] rebuild abort reason=%s list_failed duration_ms=%lu",
                              ctx.reason, elapsedMsSince(ctx.startedAt));
        return false;
    }
    ctx.recordsDoneMs = elapsedMsSince(ctx.startedAt);
    applyCatalogRebuildBookkeeping(ctx);
    return true;
}

static bool finishCatalogRebuild(CatalogRebuildCtx& ctx, bool* outChanged,
                                 bool allowDiskMetaLookup = false) {
    const char* reason = ctx.reason;
    const uint64_t rebuildStartedAt = ctx.startedAt;
    const unsigned long recordsDoneMs = ctx.recordsDoneMs;
    const unsigned long metaLoadDoneMs = ctx.metaLoadDoneMs;
    const unsigned long listViewsDoneMs = ctx.viewsDoneMs;
    const auto& records = ctx.records;
    const auto& views = ctx.views;
    const s32 count = static_cast<s32>(records.size());
    g_appCatalog.clear();
    g_appCatalog.reserve(count);

    // Resolve display name and startup-user policy here, on the daemon, so the
    // menu can build its grid straight from applist.bin. In the async path
    // catalogViewsThreadFunc already pre-warmed g_controlMetaCache off the main
    // thread, so main thread stays RAM-only and never blocks on SD .meta opens.
    for (s32 i = 0; i < count; ++i) {
        const uint64_t tid = records[i].id;
        DaemonAppCatalogEntry ent;
        ent.titleId = tid;
        ent.viewFlags = views[i].flags;
        char fallbackName[17] = {};
        std::snprintf(fallbackName, sizeof(fallbackName), "%016lX",
                      static_cast<unsigned long>(tid));
        ent.name = fallbackName;

        CachedControlMeta meta;
        const bool haveMeta = allowDiskMetaLookup
            ? ((meta = lookupControlMeta(tid)), meta.present)
            : (lookupControlMetaCachedOnly(tid, meta) && meta.present);
        if (haveMeta) {
            if (!meta.name.empty())
                ent.name = meta.name;
            ent.startupUserAccount = meta.startupUserAccount;
            ent.startupUserAccountOption = meta.startupUserAccountOption;
            ent.startupUserKnown = true;
        }
        g_appCatalog.push_back(std::move(ent));
    }
    const unsigned long metaDoneMs = elapsedMsSince(rebuildStartedAt);

    const s32 prevCount = g_lastRecordCount;
    bool changed = prevCount != count;
    if (!changed) {
        for (s32 i = 0; i < count; ++i) {
            if (g_lastRecordTids[i] != records[i].id) {
                changed = true;
                break;
            }
        }
    }
    // Build previous flags lookup so view-flag transitions (e.g. gamecard
    // insert/eject) are pushed to the active menu instead of silently
    // overwritten before sendViewFlagsUpdates() can diff them (#252).
    std::unordered_map<uint64_t, uint32_t> prevFlagsMap;
    if (g_lastRecordSnapshotValid && prevCount > 0) {
        prevFlagsMap.reserve(static_cast<std::size_t>(prevCount) * 2 + 1);
        for (s32 j = 0; j < prevCount; ++j)
            prevFlagsMap[g_lastRecordTids[j]] = g_lastViewFlags[j];
    }

    g_lastRecordCount = count;
    int pushedFlags = 0;
    for (s32 i = 0; i < count; ++i) {
        g_lastRecordTids[i] = records[i].id;
        g_lastViewFlags[i] = views[i].flags;
        g_lastRecordUpdated[i] = records[i].last_updated;
        g_lastRecordMeta[i] = packRecordMeta(records[i]);
        if (!changed && !prevFlagsMap.empty()) {
            const auto it = prevFlagsMap.find(records[i].id);
            if (it != prevFlagsMap.end() && it->second != views[i].flags) {
                if (daemon::menu_la::isActive()) {
                    pushNotification(smi::MenuMessage::AppViewFlagsUpdate,
                                     records[i].id, views[i].flags);
                    ++pushedFlags;
                }
            }
        }
    }
    if (pushedFlags > 0) {
        switchu::FileLog::log("[catalog] pushed %d view-flag update(s) during rebuild",
                              pushedFlags);
    }
    for (s32 i = count; i < prevCount && i < kMaxTrackedApplicationRecords; ++i) {
        g_lastRecordTids[i] = 0;
        g_lastViewFlags[i] = 0;
        g_lastRecordUpdated[i] = 0;
        g_lastRecordMeta[i] = 0;
    }
    g_lastRecordSnapshotValid = (count > 0);
    g_viewsFlagChangedSinceCatalog = false;

    bool writeSkipped = false;
    const bool ok = writeAppCatalogFile(&writeSkipped);
    // Deferred boot rebuild: there is no previous in-RAM record list to diff
    // against, so "changed" means "applist.bin differs from what the menu read".
    if (reason && std::strcmp(reason, "boot-deferred") == 0)
        changed = ok && !writeSkipped;
    switchu::FileLog::log(
        "[catalog] rebuilt %d/%d apps reason=%s write=%d skipped=%d changed=%d "
        "duration_ms=%lu records_ms=%lu meta_load_ms=%lu list_views_ms=%lu "
        "meta_done_ms=%lu tick_ms=%lu",
        (int)g_appCatalog.size(), (int)count, reason ? reason : "?", ok ? 1 : 0,
        writeSkipped ? 1 : 0, changed ? 1 : 0, elapsedMsSince(rebuildStartedAt),
        recordsDoneMs, metaLoadDoneMs, listViewsDoneMs, metaDoneMs, tickMsNow());
    g_appCatalog.clear();
    g_appCatalog.shrink_to_fit();
    if (outChanged)
        *outChanged = changed;
    return ok;
}

// Synchronous rebuild (first-install boot, or when the worker is unavailable).
static bool rebuildAppCatalog(const char* reason, bool* outChanged = nullptr) {
    CatalogRebuildCtx ctx;
    if (!beginCatalogRebuild(reason, ctx))
        return false;
    if (reason && std::strcmp(reason, "boot-deferred") == 0)
        queryApplicationViewsBootSeeded(ctx.records, ctx.views);
    else
        queryApplicationViews(ctx.records, ctx.views, "catalog");
    ctx.viewsDoneMs = elapsedMsSince(ctx.startedAt);
    return finishCatalogRebuild(ctx, outChanged, /*allowDiskMetaLookup=*/true);
}

static CatalogRebuildCtx g_asyncCatalog;
static std::atomic<bool> g_asyncCatalogInFlight{false}; // posted .. finished
static std::atomic<bool> g_asyncCatalogDone{false};     // worker -> main handoff
static std::atomic<bool> g_asyncCatalogFailed{false};   // worker list/views failed
static std::atomic<bool> g_catalogViewsRunning{false};
static bool g_catalogViewsStarted = false;
static UEvent g_catalogViewsWakeEvent{};

// Main thread: queue only — ns list + views run on the catalog worker so a
// stall cannot block SMI (Close Software / power / HOME).
static bool startAsyncCatalogRebuild(const char* reason) {
    if (g_asyncCatalogInFlight.load())
        return false;
    g_asyncCatalog = CatalogRebuildCtx{};
    g_asyncCatalog.reason = reason ? reason : "?";
    g_asyncCatalog.startedAt = armGetSystemTick();
    // Snapshot last-published per-title state on the main thread; the worker
    // only reads this copy (boot-deferred uses its own seeded map instead).
    if (g_lastRecordSnapshotValid && g_lastRecordCount > 0 &&
        std::strcmp(g_asyncCatalog.reason, "boot-deferred") != 0) {
        const s32 n = std::min<s32>(g_lastRecordCount, kMaxTrackedApplicationRecords);
        g_asyncCatalog.knownViews.reserve(static_cast<size_t>(n));
        for (s32 i = 0; i < n; ++i) {
            KnownViewState st;
            st.flags = g_lastViewFlags[i];
            st.updated = g_lastRecordUpdated[i];
            st.meta = g_lastRecordMeta[i];
            g_asyncCatalog.knownViews[g_lastRecordTids[i]] = st;
        }
    }
    switchu::FileLog::log("[catalog] rebuild queued reason=%s tick_ms=%lu",
                          g_asyncCatalog.reason, tickMsNow());
    g_asyncCatalogFailed.store(false);
    g_asyncCatalogDone.store(false);
    g_asyncCatalogInFlight.store(true);
    ueventSignal(&g_catalogViewsWakeEvent);
    return true;
}

static void cancelViewPolling(const char* reason) {
    const bool hadPendingEvent = g_eventRefreshPending.exchange(false);
    if (hadPendingEvent || g_eventPollsRemaining > 0) {
        switchu::FileLog::log("[views] cancelling background poll (%s) pending=%d remaining=%d",
                              reason,
                              hadPendingEvent ? 1 : 0,
                              g_eventPollsRemaining);
    }
    g_nextViewPollTick = 0;
    g_eventPollsRemaining = 0;
}

static std::atomic<uint8_t> g_nextStatusLockWake{0};
static std::atomic<bool> g_parentalLockActive{false};
static bool g_pctlPlayTimerEnabled = false;
static uint64_t g_lastParentalPollTick = 0;
static constexpr uint64_t kParentalPollNs = 2'000'000'000ULL;

static void requestParentalLock(const char* source);

static smi::SystemStatus buildSystemStatus() {
    smi::SystemStatus st{};
    st.suspended_app_id = daemon::app::suspendedTitleId();
    st.app_running = daemon::app::isRunning();
    st.web_clock_synced = g_webClockSyncedThisBoot.load(std::memory_order_acquire) ? 1 : 0;
    st.lock_wake = g_nextStatusLockWake.exchange(0);
    st.parental_lock = g_parentalLockActive.load() ? 1 : 0;
    st.suspended_is_homebrew = (st.app_running && g_fullRamHomebrewDonorId != 0 &&
                                st.suspended_app_id == g_fullRamHomebrewDonorId) ? 1 : 0;
    st.last_failure = g_lastOperationFailure;
    return st;
}

static void recordOperationResult(uint64_t requestId,
                                  smi::SystemMessage command,
                                  Result result,
                                  uint64_t titleId = 0) {
    if (R_SUCCEEDED(result)) {
        g_lastOperationFailure = {};
        return;
    }

    g_lastOperationFailure = {
        .request_id = requestId,
        .title_id = titleId,
        .command = static_cast<uint32_t>(command),
        .result = static_cast<uint32_t>(result),
    };
    switchu::FileLog::log(
        "[operation] request=%lu command=%u title=0x%016lX FAIL=0x%X",
        static_cast<unsigned long>(requestId),
        static_cast<unsigned>(command), titleId, result);
}

struct ScopedService {
    Service value{};

    ScopedService() = default;
    ScopedService(const ScopedService&) = delete;
    ScopedService& operator=(const ScopedService&) = delete;

    ~ScopedService() {
        serviceClose(&value);
    }
};

// CPU FastLoad boost can outlive the title that requested it (menu then draws
// at a crawl with GPU throttled). Clear boost when apps exit / menu is ready.
//
// Separately: with no resident title Horizon falls back to handheld default
// 0x00020003 (GPU 307 MHz). SwitchU's themed HOME is GPU-bound there (~33 ms
// frames) while HOME-with-suspended stays ~16 ms. When the menu is alone,
// bump to a stock higher-GPU profile — but NEVER on the same tick as menu
// launch / MenuReady→SetLockScreen (that caused ~600ms black / SMI stalls).
static bool isBoostPerformanceConfiguration(u32 config) {
    return config >= 0x92220009u && config <= 0x9222000Cu;
}

static constexpr u32 kMenuAloneHandheldPerfConfig = 0x92220008u; // Gpu460.8
static constexpr u32 kMenuAloneDockedPerfConfig   = 0x00010001u; // Gpu768
static constexpr uint64_t kMenuAlonePerfBumpDelayNs = 2'000'000'000ULL;
static std::atomic<bool> g_pendingMenuAlonePerfBump{false};
static uint64_t g_menuAlonePerfBumpNotBefore = 0;

static Result readPerformanceConfiguration(Service& apmSys, u32& out) {
    return serviceDispatchOut(&apmSys, 7, out);
}

// APM PerformanceMode 0/1 tracks docked state (sys-clk reads this via
// apm GetPerformanceMode). Handheld + dock power → "Official charger".
static u32 performanceModeForOperationMode() {
    return (appletGetOperationMode() == AppletOperationMode_Console) ? 1u : 0u;
}

static Service g_menuAloneApm{};
static Service g_menuAloneApmSession{};
static bool g_menuAloneApmActive = false;

static void closeMenuAloneApmSession(const char* reason) {
    g_pendingMenuAlonePerfBump.store(false, std::memory_order_release);
    g_menuAlonePerfBumpNotBefore = 0;
    if (!g_menuAloneApmActive)
        return;
    serviceClose(&g_menuAloneApmSession);
    serviceClose(&g_menuAloneApm);
    g_menuAloneApmSession = {};
    g_menuAloneApm = {};
    g_menuAloneApmActive = false;
    switchu::FileLog::log("[perf-config] closed menu-alone apm session (%s)",
                          reason ? reason : "-");
}

// Keep the apm ISession open while standalone HOME is alone: closing it
// immediately caused Horizon's apm sysmodule to drop the requested profile and
// revert HOME to 0x00020003 (307 MHz GPU). Closed on app launch, sleep, or
// shutdown so games and power transitions never share a pinned apm session.
static Result setApmPerformanceConfigurations(u32 handheld, u32 docked) {
    if (!g_menuAloneApmActive) {
        Result rc = smGetService(&g_menuAloneApm, "apm");
        if (R_FAILED(rc))
            return rc;

        rc = serviceDispatch(&g_menuAloneApm, 0,
                             .out_num_objects = 1,
                             .out_objects = &g_menuAloneApmSession);
        if (R_FAILED(rc)) {
            serviceClose(&g_menuAloneApm);
            g_menuAloneApm = {};
            return rc;
        }
        g_menuAloneApmActive = true;
    }

    struct {
        u32 mode;
        u32 conf;
    } in{};
    in.mode = static_cast<u32>(ApmPerformanceMode_Normal);
    in.conf = handheld;
    const Result rcH = serviceDispatchIn(&g_menuAloneApmSession, 0, in);
    in.mode = static_cast<u32>(ApmPerformanceMode_Boost);
    in.conf = docked;
    const Result rcD = serviceDispatchIn(&g_menuAloneApmSession, 0, in);
    const Result rc = R_FAILED(rcH) ? rcH : rcD;
    if (R_FAILED(rc)) {
        closeMenuAloneApmSession("apply-fail");
    }
    return rc;
}

/// Re-assert Handheld(0) / Docked(1) from OperationMode without clearing CPU
/// boost (safe while a title is running across dock/undock).
static void syncPerformanceModeFromOperation(const char* source) {
    if (hosversionBefore(7, 0, 0))
        return;

    ScopedService apmSys;
    const Result openRc = smGetService(&apmSys.value, "apm:sys");
    if (R_FAILED(openRc)) {
        switchu::FileLog::log("[perf-config] %s open apm:sys FAIL: 0x%X", source, openRc);
        return;
    }

    const u32 perfMode = performanceModeForOperationMode();
    const Result reqRc = serviceDispatchIn(&apmSys.value, 0, perfMode);
    const Result loadRc = serviceDispatch(&apmSys.value, 5);
    switchu::FileLog::log(
        "[perf-config] %s sync reqMode=%u req=0x%X load=0x%X",
        source, perfMode, reqRc, loadRc);
}

static void restoreNormalPerformance(const char* source) {
    if (hosversionBefore(7, 0, 0))
        return;

    ScopedService apmSys;
    const Result openRc = smGetService(&apmSys.value, "apm:sys");
    if (R_FAILED(openRc)) {
        switchu::FileLog::log("[perf-config] %s open apm:sys FAIL: 0x%X", source, openRc);
        return;
    }

    u32 before = 0;
    const Result beforeRc = readPerformanceConfiguration(apmSys.value, before);
    // Clear FastLoad / Type2 CPU boost only (apm:sys SetCpuBoostMode).
    const u32 boost = static_cast<u32>(ApmCpuBoostMode_Normal);
    const Result setRc = serviceDispatchIn(&apmSys.value, 6, boost);
    // Re-assert Handheld(0) / Docked(1) from OperationMode. Never force mode 0:
    // RequestPerformanceMode(0) while physically docked leaves APM in handheld
    // mode; sys-clk then picks "Official charger" instead of Docked (#222).
    const u32 perfMode = performanceModeForOperationMode();
    const Result reqRc = serviceDispatchIn(&apmSys.value, 0, perfMode);
    const Result loadRc = serviceDispatch(&apmSys.value, 5);

    const bool menuAlone = !daemon::app::isRunning();
    if (menuAlone) {
        g_pendingMenuAlonePerfBump.store(true, std::memory_order_release);
        g_menuAlonePerfBumpNotBefore =
            armGetSystemTick() + armNsToTicks(kMenuAlonePerfBumpDelayNs);
    } else {
        closeMenuAloneApmSession("app-running");
    }

    u32 after = 0;
    const Result afterRc = readPerformanceConfiguration(apmSys.value, after);

    switchu::FileLog::log(
        "[perf-config] %s boost reset before=0x%08X(boost=%d rc=0x%X) set=0x%X "
        "reqMode=%u req=0x%X load=0x%X alone=%d bumpQueued=%d "
        "after=0x%08X(boost=%d rc=0x%X)",
        source, before, isBoostPerformanceConfiguration(before) ? 1 : 0, beforeRc,
        setRc, perfMode, reqRc, loadRc, menuAlone ? 1 : 0, menuAlone ? 1 : 0, after,
        isBoostPerformanceConfiguration(after) ? 1 : 0, afterRc);
}

static void applyPendingMenuAlonePerformanceBump() {
    if (!g_pendingMenuAlonePerfBump.load(std::memory_order_acquire))
        return;
    if (g_menuAlonePerfBumpNotBefore != 0
        && armGetSystemTick() < g_menuAlonePerfBumpNotBefore)
        return;
    if (!g_pendingMenuAlonePerfBump.exchange(false, std::memory_order_acq_rel))
        return;
    g_menuAlonePerfBumpNotBefore = 0;
    if (daemon::app::isRunning() || g_sleepInProgress.load() || g_powerSequenceStarted.load()
        || hosversionBefore(7, 0, 0)) {
        closeMenuAloneApmSession("bump-skipped");
        return;
    }

    const Result bumpRc = setApmPerformanceConfigurations(
        kMenuAloneHandheldPerfConfig, kMenuAloneDockedPerfConfig);

    ScopedService apmSys;
    u32 after = 0;
    Result afterRc = 0xFFFFFFFF;
    Result reqRc = 0xFFFFFFFF;
    if (R_SUCCEEDED(smGetService(&apmSys.value, "apm:sys"))) {
        const u32 perfMode = performanceModeForOperationMode();
        if (R_SUCCEEDED(bumpRc))
            reqRc = serviceDispatchIn(&apmSys.value, 0, perfMode);
        afterRc = readPerformanceConfiguration(apmSys.value, after);
    }

    switchu::FileLog::log(
        "[perf-config] menu-alone bump=0x%X req=0x%X after=0x%08X(rc=0x%X) sessionHeld=%d",
        bumpRc, reqRc, after, afterRc, g_menuAloneApmActive ? 1 : 0);
}

static Result openTimeAdminService(ScopedService& out) {
    const Result rc = smGetService(&out.value, "time:a");
    switchu::FileLog::log(
        "[settings-time] daemon open time:a rc=0x%X", rc);
    return rc;
}

static Result setLiveAutomaticCorrection(bool enabled) {
    ScopedService admin;
    Result rc = openTimeAdminService(admin);
    if (R_SUCCEEDED(rc)) {
        const u8 flag = enabled ? 1 : 0;
        rc = serviceDispatchIn(&admin.value, 101, flag);
    }

    switchu::FileLog::log(
        "[settings-time] daemon live automaticCorrection enabled=%d rc=0x%X",
        enabled ? 1 : 0, rc);
    return rc;
}

// btm:sys accepts audio discovery and gamepad pairing from the system applet
// (stock HOME runs both in qlaunch); the menu's library applet can get 0x4028F.
// Open lazily only while an operation is active and close immediately when idle
// (and on menu exit / sleep / power / __appExit) so btm:sys is never pinned.
static constexpr uint64_t kGamepadPairingDurationNs = 30'000'000'000ULL;
static constexpr uint64_t kGamepadPairingPollNs     =    400'000'000ULL;

static Result ensureBtmsysOpen() {
    if (g_btmsysReady)
        return 0;
    const Result rc = btmsysInitialize();
    if (R_SUCCEEDED(rc))
        g_btmsysReady = true;
    return rc;
}

static void closeBtmsysIfIdle() {
    if (g_btmsysReady && !g_btAudioDiscoveryActive && !g_btGamepadPairingActive) {
        btmsysExit();
        g_btmsysReady = false;
    }
}

static Result setGamepadPairing(bool start, bool notifyMenu = false, uint32_t notifyStatus = 0);

static Result setAudioDeviceDiscovery(bool start) {
    if (!start) {
        Result rc = 0;
        if (g_btAudioDiscoveryActive) {
            if (g_btmsysReady)
                rc = btmsysStopAudioDeviceDiscovery();
            g_btAudioDiscoveryActive = false;
        }
        closeBtmsysIfIdle();
        return rc;
    }
    if (g_btGamepadPairingActive) {
        setGamepadPairing(false, /*notifyMenu=*/false, 0);
    }
    Result rc = ensureBtmsysOpen();
    if (R_FAILED(rc))
        return rc;
    rc = btmsysStartAudioDeviceDiscovery();
    if (R_SUCCEEDED(rc)) {
        g_btAudioDiscoveryActive = true;
    } else {
        closeBtmsysIfIdle();
    }
    return rc;
}

static Result setGamepadPairing(bool start, bool notifyMenu, uint32_t notifyStatus) {
    if (!start) {
        Result rc = 0;
        if (g_btGamepadPairingActive) {
            if (g_btmsysReady)
                rc = btmsysCancelGamepadPairing();
            g_btGamepadPairingActive = false;
            g_btGamepadPairingSawStarted = false;
            g_btGamepadPairingUntilTick = 0;
            g_btGamepadPairingNextPollTick = 0;
        }
        closeBtmsysIfIdle();
        if (notifyMenu && daemon::menu_la::isActive()) {
            pushNotification(smi::MenuMessage::GamepadPairingStatus, 0, notifyStatus);
        }
        return rc;
    }
    if (g_btAudioDiscoveryActive) {
        setAudioDeviceDiscovery(false);
    }
    Result rc = ensureBtmsysOpen();
    if (R_FAILED(rc))
        return rc;
    if (g_btGamepadPairingActive) {
        btmsysCancelGamepadPairing();
        g_btGamepadPairingActive = false;
        g_btGamepadPairingSawStarted = false;
    }
    u8 pairedBefore = 0;
    btmsysGetPairedGamepadCount(&pairedBefore);
    rc = btmsysStartGamepadPairing();
    if (R_FAILED(rc)) {
        closeBtmsysIfIdle();
        return rc;
    }
    const uint64_t now = armGetSystemTick();
    g_btGamepadPairingActive = true;
    g_btGamepadPairingSawStarted = false;
    g_btGamepadPairingStartCount = pairedBefore;
    g_btGamepadPairingUntilTick = now + armNsToTicks(kGamepadPairingDurationNs);
    g_btGamepadPairingNextPollTick = now + armNsToTicks(kGamepadPairingPollNs);
    switchu::FileLog::log("[bt] gamepad pairing started (paired_before=%u)",
                          static_cast<unsigned>(pairedBefore));
    return 0;
}

static void stopAllBtmsysOperations(const char* reason) {
    const bool hadAny = g_btAudioDiscoveryActive || g_btGamepadPairingActive || g_btmsysReady;
    if (!hadAny)
        return;
    if (g_btGamepadPairingActive) {
        if (g_btmsysReady)
            btmsysCancelGamepadPairing();
        g_btGamepadPairingActive = false;
        g_btGamepadPairingSawStarted = false;
        g_btGamepadPairingUntilTick = 0;
        g_btGamepadPairingNextPollTick = 0;
    }
    if (g_btAudioDiscoveryActive) {
        if (g_btmsysReady)
            btmsysStopAudioDeviceDiscovery();
        g_btAudioDiscoveryActive = false;
    }
    if (g_btmsysReady) {
        btmsysExit();
        g_btmsysReady = false;
    }
    switchu::FileLog::log("[bt] stopped all btm:sys operations (%s)",
                          reason ? reason : "?");
}

static void tickGamepadPairing() {
    if (!g_btGamepadPairingActive)
        return;
    const uint64_t now = armGetSystemTick();
    if (now < g_btGamepadPairingNextPollTick && now < g_btGamepadPairingUntilTick)
        return;
    g_btGamepadPairingNextPollTick = now + armNsToTicks(kGamepadPairingPollNs);

    u8 curCount = 0;
    const bool countOk = g_btmsysReady && R_SUCCEEDED(btmsysGetPairedGamepadCount(&curCount));
    if (countOk && curCount > g_btGamepadPairingStartCount) {
        switchu::FileLog::log("[bt] gamepad paired (count %u -> %u)",
                              static_cast<unsigned>(g_btGamepadPairingStartCount),
                              static_cast<unsigned>(curCount));
        setGamepadPairing(false, /*notifyMenu=*/true, /*notifyStatus=*/1);
        return;
    }

    bool stillStarted = true;
    if (g_btmsysReady && R_SUCCEEDED(btmsysIsGamepadPairingStarted(&stillStarted))) {
        if (stillStarted) {
            g_btGamepadPairingSawStarted = true;
        } else if (g_btGamepadPairingSawStarted) {
            bool radioOn = true;
            btmsysGetRadioOnOff(&radioOn);
            const uint32_t status = radioOn ? 1u : 0u;
            switchu::FileLog::log("[bt] gamepad pairing completed early (radio=%d count=%u)",
                                  radioOn ? 1 : 0, static_cast<unsigned>(curCount));
            setGamepadPairing(false, /*notifyMenu=*/true, status);
            return;
        }
    }

    if (now >= g_btGamepadPairingUntilTick) {
        switchu::FileLog::log("[bt] gamepad pairing timed out (count=%u)",
                              static_cast<unsigned>(curCount));
        setGamepadPairing(false, /*notifyMenu=*/true, /*notifyStatus=*/0);
    }
}

static Result setInternetTimeSync(bool enabled) {
    // setsys only — do not open time:a. That admin session is single-client and
    // Discord Activity / similar sysmodules can hold it for the whole boot.
    const Result setsysRc =
        setsysSetUserSystemClockAutomaticCorrectionEnabled(enabled);
    bool confirmed = !enabled;
    const Result confirmRc =
        setsysIsUserSystemClockAutomaticCorrectionEnabled(&confirmed);
    Result result = 0;
    if (R_FAILED(setsysRc)) {
        result = setsysRc;
    } else if (R_FAILED(confirmRc)) {
        result = confirmRc;
    } else if (confirmed != enabled) {
        result = MAKERESULT(Module_Libnx, 908);
    }

    switchu::FileLog::log(
        "[settings-time] daemon internetTimeSync enabled=%d setsys=0x%X confirm=0x%X state=%d result=0x%X",
        enabled ? 1 : 0, setsysRc, confirmRc,
        confirmed ? 1 : 0, result);
    return result;
}

static Result setClockFromPosix(u64 targetTimestamp) {
    // Open an on-demand time:s session for the write and release it immediately.
    // Never open time:a — that is the exclusive seat Discord can occupy.
    daemon::ScopedTimeSession timeGuard;
    if (!timeGuard.active) {
        switchu::FileLog::log(
            "[settings-time] daemon timeInitialize FAIL rc=0x%X posix=%llu",
            timeGuard.rc, (unsigned long long)targetTimestamp);
        return timeGuard.rc;
    }
    const Result userRc = timeSetCurrentTime(TimeType_UserSystemClock, targetTimestamp);
    const Result localRc = timeSetCurrentTime(TimeType_LocalSystemClock, targetTimestamp);
    switchu::FileLog::log(
        "[settings-time] daemon posix user=0x%X local=0x%X posix=%llu",
        userRc, localRc, (unsigned long long)targetTimestamp);
    if (R_SUCCEEDED(userRc) || R_SUCCEEDED(localRc))
        return 0;
    return R_FAILED(userRc) ? userRc : localRc;
}

static bool clockMatchesPosix(u64 targetTimestamp) {
    daemon::ScopedTimeSession timeGuard;
    if (!timeGuard.active)
        return false;
    u64 now = 0;
    Result rc = timeGetCurrentTime(TimeType_UserSystemClock, &now);
    if (R_FAILED(rc))
        rc = timeGetCurrentTime(TimeType_LocalSystemClock, &now);
    if (R_FAILED(rc))
        return false;
    const u64 delta = now > targetTimestamp ? now - targetTimestamp
                                            : targetTimestamp - now;
    return delta <= 15;
}

static std::atomic<u64> g_clockApplyPosix{0};
static std::atomic<bool> g_clockWorkerRunning{false};
static UEvent g_clockWakeEvent{};
static Thread g_clockThread{};
static bool g_clockWorkerStarted = false;

static void requestClockApply(u64 posixUtc) {
    if (posixUtc == 0)
        return;
    g_clockApplyPosix.store(posixUtc, std::memory_order_release);
    if (g_clockWorkerStarted)
        ueventSignal(&g_clockWakeEvent);
    else
        setClockFromPosix(posixUtc);
}

static void clockWorkerThreadFunc(void* arg) {
    (void)arg;
    switchu::FileLog::log("[settings-time] clock worker alive");
    int backoffMs = 50;
    while (g_clockWorkerRunning.load(std::memory_order_acquire)) {
        const u64 target = g_clockApplyPosix.load(std::memory_order_acquire);
        if (target == 0) {
            backoffMs = 50;
            waitSingle(waiterForUEvent(&g_clockWakeEvent), UINT64_MAX);
            continue;
        }

        const Result rc = setClockFromPosix(target);
        if (R_SUCCEEDED(rc) || clockMatchesPosix(target)) {
            u64 expected = target;
            g_clockApplyPosix.compare_exchange_strong(
                expected, 0, std::memory_order_acq_rel);
            g_webClockSyncedThisBoot.store(true, std::memory_order_release);
            if (g_setsysReady)
                setsysSetUserSystemClockAutomaticCorrectionEnabled(false);
            switchu::FileLog::log(
                "[settings-time] public clock applied posix=%llu rc=0x%X",
                (unsigned long long)target, rc);
            backoffMs = 50;
            continue;
        }

        switchu::FileLog::log(
            "[settings-time] clock apply retry posix=%llu rc=0x%X backoff=%dms",
            (unsigned long long)target, rc, backoffMs);
        waitSingle(waiterForUEvent(&g_clockWakeEvent),
                   static_cast<u64>(backoffMs) * 1'000'000ULL);
        if (backoffMs < 2000)
            backoffMs *= 2;
    }
    switchu::FileLog::log("[settings-time] clock worker exiting");
}

static Result startClockWorker() {
    if (g_clockWorkerStarted)
        return 0;
    ueventCreate(&g_clockWakeEvent, true);
    g_clockWorkerRunning.store(true, std::memory_order_release);
    Result rc = threadCreate(&g_clockThread, clockWorkerThreadFunc, nullptr,
                             nullptr, 0x4000, 0x2C, -2);
    if (R_FAILED(rc)) {
        g_clockWorkerRunning.store(false, std::memory_order_release);
        switchu::FileLog::log("[settings-time] clock threadCreate FAIL: 0x%X", rc);
        return rc;
    }
    rc = threadStart(&g_clockThread);
    if (R_FAILED(rc)) {
        g_clockWorkerRunning.store(false, std::memory_order_release);
        threadClose(&g_clockThread);
        switchu::FileLog::log("[settings-time] clock threadStart FAIL: 0x%X", rc);
        return rc;
    }
    g_clockWorkerStarted = true;
    switchu::FileLog::log("[settings-time] clock worker started");
    return 0;
}

static void stopClockWorker() {
    if (!g_clockWorkerStarted)
        return;
    g_clockWorkerRunning.store(false, std::memory_order_release);
    ueventSignal(&g_clockWakeEvent);
    threadWaitForExit(&g_clockThread);
    threadClose(&g_clockThread);
    g_clockWorkerStarted = false;
    switchu::FileLog::log("[settings-time] clock worker stopped");
}

static Result setManualDateTime(const smi::ManualDateTimeArgs& args) {
    TimeCalendarTime calendar{};
    calendar.year = static_cast<u16>(args.year);
    calendar.month = static_cast<u8>(args.month);
    calendar.day = static_cast<u8>(args.day);
    calendar.hour = static_cast<u8>(args.hour);
    calendar.minute = static_cast<u8>(args.minute);
    calendar.second = 0;

    u64 timestamps[2]{};
    s32 timestampCount = 0;
    Result rc = 0;
    {
        daemon::ScopedTimeSession timeGuard;
        rc = timeGuard.active
            ? timeToPosixTimeWithMyRule(&calendar, timestamps, 2, &timestampCount)
            : timeGuard.rc;
    }
    switchu::FileLog::log(
        "[settings-time] daemon convert %04u-%02u-%02u %02u:%02u rc=0x%X count=%d posix=%llu",
        args.year, args.month, args.day, args.hour, args.minute,
        rc, timestampCount,
        (unsigned long long)(timestampCount > 0 ? timestamps[0] : 0));
    if (R_SUCCEEDED(rc) && timestampCount <= 0)
        rc = MAKERESULT(Module_Libnx, 902);
    if (R_FAILED(rc))
        return rc;
    requestClockApply(timestamps[0]);
    return 0;
}

static bool pushNotification(smi::MenuMessage msg,
                             uint64_t app_id,
                             uint32_t payload) {
    if (!daemon::menu_la::isActive())
        return false;
    smi::DaemonNotification notif{};
    notif.magic   = smi::kNotifyMagic;
    notif.msg     = msg;
    notif.app_id  = app_id;
    notif.payload = payload;
    AppletStorage st;
    if (R_SUCCEEDED(appletCreateStorage(&st, sizeof(notif)))) {
        Result rc = appletStorageWrite(&st, 0, &notif, sizeof(notif));
        if (R_SUCCEEDED(rc)) {
            switchu::FileLog::log("[notify] push msg=%u", (unsigned)msg);
            return R_SUCCEEDED(daemon::menu_la::pushStorage(&st));
        }
        appletStorageClose(&st);
        switchu::FileLog::log("[notify] write FAIL: 0x%X msg=%u", rc, (unsigned)msg);
        return false;
    }
    switchu::FileLog::log("[notify] push FAIL (alloc) msg=%u", (unsigned)msg);
    return false;
}

static Result startControlCacheWorker();
static void stopControlCacheWorker();
static Result startEventManager();
static void stopEventManager();
static void stopCatalogViewsWorker();
static void handleGeneralChannel();
static void startPowerSequence(const char* source, smi::SystemMessage action);

static bool checkCriticalBatteryShutdown(const char* source) {
    if (!g_psmReady || g_powerSequenceStarted.load())
        return false;
    PsmBatteryVoltageState vs = PsmBatteryVoltageState_Normal;
    const Result rc = psmGetBatteryVoltageState(&vs);
    if (R_FAILED(rc))
        return false;
    if (vs == PsmBatteryVoltageState_NeedsShutdown) {
        switchu::FileLog::logCommit(
            "[power] critical battery voltage (NeedsShutdown) source=%s — shutting down cleanly",
            source ? source : "psm");
        startPowerSequence("low-battery-shutdown", smi::SystemMessage::Shutdown);
        return true;
    }
    return false;
}

static void refreshPctlPlayTimerEnabled() {
    bool enabled = false;
    const Result rc = switchu::pctl_honor::isPlayTimerEnabled(&enabled);
    if (R_SUCCEEDED(rc))
        g_pctlPlayTimerEnabled = enabled;
}

static void maybeStartPlayTimer(const char* tag) {
    refreshPctlPlayTimerEnabled();
    if (!g_pctlPlayTimerEnabled)
        return;
    const Result startRc = switchu::pctl_honor::startPlayTimer();
    switchu::FileLog::log("[%s] pctl StartPlayTimer rc=0x%X", tag ? tag : "pctl", startRc);
}

static void maybeStopPlayTimer(const char* tag) {
    if (!g_pctlPlayTimerEnabled && !g_parentalLockActive.load())
        return;
    const Result stopRc = switchu::pctl_honor::stopPlayTimer();
    if (R_FAILED(stopRc))
        switchu::FileLog::log("[%s] pctl StopPlayTimer rc=0x%X (non-fatal)", tag ? tag : "pctl", stopRc);
}

static void logHomeState(const char* source, const char* stage) {
    switchu::FileLog::log("[%s] HOME %s: appRunning=%d appFg=%d suspended=0x%016lX menuHolder=%d menuActive=%d fgApplet=%d",
                          source, stage,
                          daemon::app::isRunning() ? 1 : 0,
                          daemon::app::hasForeground() ? 1 : 0,
                          daemon::app::suspendedTitleId(),
                          daemon::menu_la::hasHolder() ? 1 : 0,
                          daemon::menu_la::isActive() ? 1 : 0,
                          g_foregroundAppletActive ? 1 : 0);
}

static void noteMenuLaunch(const char* source) {
    g_lastMenuLaunchTick = armGetSystemTick();
    g_lastMenuLaunchSuspended = daemon::app::suspendedTitleId();
    g_lastMenuLaunchSource = source ? source : "unknown";
    g_menuLockScreenSeenThisSession = false;
}

static void clearLastGfxFailMarker() {
    std::error_code ec;
    std::filesystem::remove(kLastGfxFailPath, ec);
}

static bool readLastGfxFailMarker(char* stepOut, size_t stepCap, Result* rcOut) {
    if (!stepOut || stepCap == 0 || !rcOut)
        return false;
    stepOut[0] = '\0';
    *rcOut = 0;
    FILE* f = std::fopen(kLastGfxFailPath, "r");
    if (!f)
        return false;
    char line[128] = {};
    const bool ok = std::fgets(line, sizeof(line), f) != nullptr;
    std::fclose(f);
    if (!ok)
        return false;
    unsigned rc = 0;
    char step[64] = {};
    if (std::sscanf(line, "step=%63s rc=0x%X", step, &rc) != 2)
        return false;
    std::snprintf(stepOut, stepCap, "%s", step);
    *rcOut = static_cast<Result>(rc);
    return true;
}

static bool takeForegroundFromRunningApp(const char* source) {
    if (!daemon::app::isRunning() || !daemon::app::hasForeground())
        return true;

    const uint64_t startedAt = armGetSystemTick();
    Result fgRc = appletRequestToGetForeground();
    switchu::FileLog::log("[%s] RequestToGetForeground rc=0x%X elapsed=%lums",
                          source, fgRc,
                          static_cast<unsigned long>(
                              armTicksToNs(armGetSystemTick() - startedAt) / 1'000'000ULL));
    if (R_FAILED(fgRc))
        return false;

    daemon::app::onHomeSuspend();
    pauseAndFlushTicoPlaytime("home-suspend", false, false);
    maybeStopPlayTimer(source);
    return true;
}

// PlayGuard / stock pctl: interrupt a foreground game when the play timer blocks.
// Do NOT re-show Lock every poll while the user is already on HOME — launch/resume
// gating handles that. Spamming ParentalLock every 2s made Lock fire on its own.
static void requestParentalLock(const char* source) {
    const bool gameHasFg = daemon::app::isRunning() && daemon::app::hasForeground();
    if (!gameHasFg) {
        g_parentalLockActive.store(true);
        return;
    }

    const bool already = g_parentalLockActive.exchange(true);
    switchu::FileLog::log("[pctl] parental lock from %s (already=%d game_fg=1)",
                          source ? source : "?", already ? 1 : 0);

    g_pendingHomeMenuLaunch = true;
    g_pendingHomeMenuSource = source ? source : "pctl";
    g_pendingHomeMenuStartedAt = armGetSystemTick();
    g_pendingHomeMenuRetryAt = 0;
    g_pendingHomeMenuMode = smi::MenuStartMode::LockScreen;
    g_pendingHomeMenuLockWake = 1;
    g_pendingHomeNeedFreshFg = true;
    armCatalogHold(kCatalogHoldAfterHomeNs);
}

static void honorPlayTimerTick() {
    if (g_powerSequenceStarted.load() || g_sleepInProgress.load())
        return;
    if (!g_pctlPlayTimerEnabled && !g_parentalLockActive.load())
        return;

    const bool gameHasFg = daemon::app::isRunning() && daemon::app::hasForeground();
    if (!gameHasFg && !g_parentalLockActive.load())
        return;

    const uint64_t now = armGetSystemTick();
    if (g_lastParentalPollTick != 0
        && armTicksToNs(now - g_lastParentalPollTick) < kParentalPollNs)
        return;
    g_lastParentalPollTick = now;

    // Single short-lived pctl session (eliminates 3x pctlInitialize/Exit per tick).
    const auto st = switchu::pctl_honor::queryPlayTimerState();
    if (!st.ok)
        return;
    g_pctlPlayTimerEnabled = st.enabled;
    if (!st.enabled || st.temporaryUnlocked) {
        if (g_parentalLockActive.exchange(false))
            switchu::FileLog::log("[pctl] play timer cleared parental lock (enabled=%d temp=%d)",
                                  st.enabled ? 1 : 0, st.temporaryUnlocked ? 1 : 0);
        return;
    }

    if (!st.restricted)
        return;

    // Only yank FG from a playing title. Idle HOME must stay quiet.
    if (!gameHasFg)
        return;

    requestParentalLock("play-timer");
}

static Result launchPendingHomeMenu() {
    if (!g_pendingHomeMenuLaunch || !g_systemHasForeground || g_sleepInProgress.load()
        || g_foregroundAppletActive || daemon::menu_la::hasHolder())
        return 0;

    daemon::app::onHomeSuspend();
    pauseAndFlushTicoPlaytime("home-suspend", false, false);
    maybeStopPlayTimer("home");

    const char* source = g_pendingHomeMenuSource ? g_pendingHomeMenuSource : "home";
    const uint64_t startedAt = g_pendingHomeMenuStartedAt;
    const smi::MenuStartMode mode = g_pendingHomeMenuMode;
    const uint8_t lockWakeKind = g_pendingHomeMenuLockWake;
    clearPendingHomeMenuLaunch();

    if (mode == smi::MenuStartMode::LockScreen)
        g_nextStatusLockWake.store(lockWakeKind != 0 ? lockWakeKind : 1);
    const auto status = buildSystemStatus();
    switchu::FileLog::log(
        "[%s] HOME foreground acquired; launching mode=%u lock_wake=%u status.running=%d suspended=0x%016lX",
        source, static_cast<unsigned>(mode), static_cast<unsigned>(status.lock_wake),
        status.app_running ? 1 : 0, status.suspended_app_id);
    // Give VI a beat after the app loses foreground before Album creates a layer.
    const uint64_t settleNs = (mode == smi::MenuStartMode::LockScreen)
        ? 80'000'000ULL
        : ((status.suspended_app_id != 0)
               ? g_homeMenuSettleNsSuspended
               : kHomeMenuSettleNsIdle);
    switchu::FileLog::log("[%s] HOME settle_ms=%lu mode=%u", source,
                          static_cast<unsigned long>(settleNs / 1'000'000ULL),
                          static_cast<unsigned>(mode));
    svcSleepThread(settleNs);
    g_menuReadyThisSession = false;
    g_menuGfxRelaunchTries = 0;
    g_menuGfxRelaunchPending = false;
    g_menuRelaunchCooldownUntilTick = 0;
    noteMenuLaunch(source);
    const uint64_t launchStartedAt = armGetSystemTick();
    const Result rc = daemon::menu_la::launch(mode, status);
    const uint64_t launchDoneAt = armGetSystemTick();
    if (R_FAILED(rc)) {
        g_pendingHomeMenuLaunch = true;
        g_pendingHomeMenuMode = mode;
        g_pendingHomeMenuSource = source;
        g_pendingHomeMenuStartedAt = startedAt;
        g_pendingHomeMenuLockWake = lockWakeKind;
        g_pendingHomeMenuRetryAt = armGetSystemTick() + armNsToTicks(kHomeMenuRetryNs);
    }
    switchu::FileLog::log(
        "[%s] HOME menu launch mode=%u rc=0x%X foreground_wait=%lums launch=%lums total=%lums",
        source, static_cast<unsigned>(mode), rc,
        static_cast<unsigned long>(armTicksToNs(launchStartedAt - startedAt) / 1'000'000ULL),
        static_cast<unsigned long>(armTicksToNs(launchDoneAt - launchStartedAt) / 1'000'000ULL),
        static_cast<unsigned long>(armTicksToNs(launchDoneAt - startedAt) / 1'000'000ULL));
    if (R_SUCCEEDED(rc))
        armCatalogHold(kCatalogHoldAfterHomeNs);
    logHomeState(source, "after");
    return rc;
}

// The foreground handoff waited past kHomeForegroundHandoffDeadlineNs with no
// ChangeIntoForeground: force-complete only if not asleep or already active.
static void expirePendingHomeHandoff(const char* source) {
    if (!g_pendingHomeMenuLaunch || g_sleepInProgress.load())
        return;
    const uint64_t waitedMs =
        armTicksToNs(armGetSystemTick() - g_pendingHomeMenuStartedAt) / 1'000'000ULL;
    if (daemon::menu_la::isActive()) {
        switchu::FileLog::log("[%s] HOME handoff expired after %lums; menu already active",
                              source, static_cast<unsigned long>(waitedMs));
        clearPendingHomeMenuLaunch();
        return;
    }
    switchu::FileLog::log("[%s] HOME: no ChangeIntoForeground after %lums; launching mode=%u",
                          source, static_cast<unsigned long>(waitedMs),
                          static_cast<unsigned>(g_pendingHomeMenuMode));
    g_systemHasForeground = true;
    g_pendingHomeNeedFreshFg = false;
    launchPendingHomeMenu();
}

static void requestPowerStateChange(const char* source, bool reboot) {
    // AutoRCM-safe: prefer appletStartRebootSequence / appletStartShutdownSequence
    // before falling back to raw spsmShutdown so Atmosphère / AutoRCM stays safe.
    Result rc = reboot ? appletStartRebootSequence() : appletStartShutdownSequence();
    if (R_SUCCEEDED(rc))
        return;

    char message[128]{};
    std::snprintf(message, sizeof(message),
                  "[power] %s applet power failed rc=0x%X; using spsm fallback",
                  source, rc);
    svcOutputDebugString(message, std::strlen(message));

    rc = spsmInitialize();
    if (R_SUCCEEDED(rc)) {
        spsmShutdown(reboot);
        spsmExit();
    }
}

static void clearBootStrikes() {
    if (g_sdCardRemoved.load(std::memory_order_acquire))
        return;
    std::error_code ec;
    if (std::filesystem::exists(kBootStrikesPath, ec)) {
        ec.clear();
        std::filesystem::remove(kBootStrikesPath, ec);
        switchu::commitSdCard("chrysalis-clear-strikes");
    }
}

static bool recordBootStrikeAndAutoRecover(const char* reason) {
    if (g_sdCardRemoved.load(std::memory_order_acquire))
        return false;
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::create_directories("sdmc:/config/ChrysalisNX", ec);
    uint32_t strikes = 0;
    {
        std::ifstream in(kBootStrikesPath, std::ios::binary);
        if (in) in.read(reinterpret_cast<char*>(&strikes), sizeof(strikes));
    }
    ++strikes;
    {
        std::ofstream out(kBootStrikesPath, std::ios::binary | std::ios::trunc);
        if (out) out.write(reinterpret_cast<const char*>(&strikes), sizeof(strikes));
    }
    switchu::commitSdCard("chrysalis-boot-strike");
    switchu::FileLog::logCommit("[recovery] boot strike %u/3 reason=%s", strikes, reason ? reason : "unknown");
    if (strikes >= 3) {
        if (g_powerSequenceStarted.exchange(true))
            return true;
        switchu::FileLog::logCommit("[recovery] 3 strikes hit — disabling 0100000000001000/exefs.nsp -> stock HOME");
        closeMenuAloneApmSession("3-strike-recovery");
        switchu::daemon::presence::stop();
        stopEventManager();
        stopCatalogViewsWorker();
        stopControlCacheWorker();
        stopClockWorker();
        fs::remove(kBootStrikesPath, ec);
        {
            std::ofstream rf(kRecoveryFlagPath, std::ios::binary | std::ios::trunc);
        }
        ec.clear();
        if (fs::exists(kActiveExefsNspPath, ec)) {
            ec.clear();
            fs::remove(kDisabledExefsNspPath, ec);
            ec.clear();
            fs::rename(kActiveExefsNspPath, kDisabledExefsNspPath, ec);
            if (ec) {
                switchu::FileLog::logCommit("[recovery] rename FAIL ec=%d — removing active exefs.nsp to guarantee unbrick", ec.value());
                ec.clear();
                fs::remove(kActiveExefsNspPath, ec);
            }
        }
        switchu::commitSdCard("chrysalis-3-strike-recovery");
        requestPowerStateChange("3-strike-recovery", true);
        return true;
    }
    return false;
}

static bool performRebootToHekate() {
    if (!g_sdCardRemoved.load(std::memory_order_acquire) &&
        !switchu::commitSdCard("reboot-to-hekate")) {
        switchu::FileLog::logCommit("[hekate] SD commit FAIL; aborting reboot");
        return false;
    }

    SetSysProductModel model = SetSysProductModel_Invalid;
    if (g_setsysReady) {
        if (R_FAILED(setsysGetProductModel(&model)))
            model = SetSysProductModel_Invalid;
    }
    if (model == SetSysProductModel_Invalid) {
        switchu::FileLog::logCommit("[hekate] product model unknown/invalid; aborting");
        return false;
    }

    if (model != SetSysProductModel_Nx) {
        // Mariko / OLED / Lite modchip: request Hekate menu via Max77620 RTC
        const bool asked = switchu::hekate_rtc::requestMenuOnNextBoot();
        switchu::FileLog::logCommit("[hekate] Mariko/OLED RTC request=%d", asked ? 1 : 0);
        if (!asked) return false;
        requestPowerStateChange("hekate-rtc", true);
        return true;
    }

    // Erista: load bootloader/update.bin (or reboot_payload.bin) into Atmosphère bpc:ams
    const char* payloadPath = nullptr;
    for (const char* cand : {"sdmc:/bootloader/update.bin", "sdmc:/atmosphere/reboot_payload.bin"}) {
        struct stat st{};
        if (stat(cand, &st) == 0 && st.st_size > 0 && st.st_size <= 0x24000) {
            payloadPath = cand;
            break;
        }
    }
    if (!payloadPath) {
        switchu::FileLog::logCommit("[hekate] no payload found on SD");
        return false;
    }
    constexpr size_t kPayloadSize = 0x24000;
    u8* payload = static_cast<u8*>(_memalign_r(_REENT, 0x1000, kPayloadSize));
    if (!payload) {
        switchu::FileLog::logCommit("[hekate] payload alloc FAIL");
        return false;
    }
    struct PayloadGuard {
        u8* p;
        ~PayloadGuard() { if (p) _free_r(_REENT, p); }
    } payloadGuard{payload};

    std::memset(payload, 0, kPayloadSize);
    FILE* f = std::fopen(payloadPath, "rb");
    if (!f) return false;
    const size_t got = std::fread(payload, 1, kPayloadSize, f);
    const bool readErr = std::ferror(f) != 0;
    std::fclose(f);
    if (readErr || got == 0) return false;
    // Patch Hekate boot storage so it opens the menu instead of autobooting CFW
    if (got > 0x98 && !payload[0x94] && !payload[0x95] && !payload[0x96] && !payload[0x97]) {
        payload[0x94] = 0x01;
        payload[0x95] = 0x00;
    }
    Handle port = 0;
    Result rc = svcConnectToNamedPort(&port, "bpc:ams");
    if (R_SUCCEEDED(rc)) {
        Service bpcAms{};
        serviceCreate(&bpcAms, port);
        rc = serviceDispatch(&bpcAms, 65001,
            .buffer_attrs = { SfBufferAttr_In | SfBufferAttr_HipcMapAlias },
            .buffers = { { payload, kPayloadSize } });
        serviceClose(&bpcAms);
    }
    switchu::FileLog::logCommit("[hekate] Erista bpc:ams payload=%s bytes=%zu rc=0x%X", payloadPath, got, rc);
    if (R_FAILED(rc)) return false;
    requestPowerStateChange("hekate-erista", true);
    return true;
}

static void restoreChainloaderState(const char* reason) {
    if (g_sdCardRemoved.load(std::memory_order_acquire))
        return;
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path hbmenu = "sdmc:/hbmenu.nro";
    bool touched = false;
    for (const char* origPath : {"sdmc:/hbmenu.nro.chrysalis-original"}) {
        ec.clear();
        if (fs::is_regular_file(origPath, ec)) {
            ec.clear();
            fs::remove(hbmenu, ec);
            ec.clear();
            fs::rename(origPath, hbmenu, ec);
            touched = true;
            switchu::FileLog::log("[chainloader] restored original hbmenu.nro from %s (reason=%s ec=%d)",
                                  origPath, reason ? reason : "-", ec.value());
            break;
        }
    }
    for (const char* p : {
             "sdmc:/config/ChrysalisNX/hbl_next.txt",
             "sdmc:/config/ChrysalisNX/hbl_chained.txt",
             "sdmc:/config/ChrysalisNX/hbl_now.txt"}) {
        ec.clear();
        if (fs::is_regular_file(p, ec)) {
            ec.clear();
            fs::remove(p, ec);
            touched = true;
        }
    }
    if (touched) {
        switchu::commitSdCard("restore-chainloader");
    }
}

static AccountUid resolveDefaultLaunchUid() {
    AccountUid uid{};
    if (R_SUCCEEDED(accountGetLastOpenedUser(&uid)) && accountUidIsValid(&uid)) {
        return uid;
    }
    AccountUid uids[8]{};
    s32 total = 0;
    if (R_SUCCEEDED(accountListAllUsers(uids, 8, &total))) {
        for (s32 i = 0; i < total; ++i) {
            if (accountUidIsValid(&uids[i])) return uids[i];
        }
    }
    return uid;
}

static bool isKnownBadDonorTitle(uint64_t tid) {
    // Skip system/applet-range 01000000000xxxxx titles and streaming/video apps
    // (YouTube/Hulu/Crunchyroll/Twitch/Niconico/Funimation) whose special NACP/service
    // profiles or LayeredFS patches frequently reject nx-hbloader with exit reason=5.
    if (tid < 0x0100001000000000ULL) return true;
    switch (tid) {
        case 0x01003A400C3DA000ULL: // YouTube
        case 0x0100A66003384000ULL: // Hulu
        case 0x0100D31015526000ULL: // Crunchyroll
        case 0x01007C40153A4000ULL: // Twitch
        case 0x010066E003368000ULL: // Niconico
        case 0x0100A5B00A236000ULL: // Funimation
            return true;
        default:
            return false;
    }
}

static void collectAtmosphereModdedTids(std::unordered_set<uint64_t>& anyMod,
                                        std::unordered_set<uint64_t>& exefsMod) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::directory_iterator it("sdmc:/atmosphere/contents",
                              fs::directory_options::skip_permission_denied, ec);
    fs::directory_iterator end;
    for (; !ec && it != end; it.increment(ec)) {
        std::error_code dec;
        if (!it->is_directory(dec) || dec) continue;
        const std::string name = it->path().filename().string();
        if (name.size() != 16) continue;
        bool hexOk = true;
        for (char c : name) {
            if (!std::isxdigit(static_cast<unsigned char>(c))) { hexOk = false; break; }
        }
        if (!hexOk) continue;
        const uint64_t tid = std::strtoull(name.c_str(), nullptr, 16);
        if (tid == 0) continue;
        anyMod.insert(tid);
        std::error_code e1, e2;
        if (fs::is_directory(it->path() / "exefs", e1) ||
            fs::is_regular_file(it->path() / "exefs.nsp", e2)) {
            exefsMod.insert(tid);
        }
    }
}

static uint64_t pickLaunchableDonorFromArrays(const uint64_t* tids, const uint32_t* flags, s32 count) {
    auto isRetail = [](uint64_t tid) {
        return tid != 0 && ((tid >> 48) == 0x0100ULL) && ((tid & 0xFFFULL) == 0ULL);
    };
    auto isSdLaunchable = [](uint32_t fl) {
        return switchu::ns::viewHasFlag(fl, switchu::ns::AppViewFlag_CanLaunch) &&
               !switchu::ns::viewHasFlag(fl, switchu::ns::AppViewFlag_IsGameCard) &&
               !switchu::ns::viewHasFlag(fl, switchu::ns::AppViewFlag_IsDownloading);
    };
    auto isCardLaunchable = [](uint32_t fl) {
        return switchu::ns::viewHasFlag(fl, switchu::ns::AppViewFlag_CanLaunch) &&
               switchu::ns::viewHasFlag(fl, switchu::ns::AppViewFlag_IsGameCardInserted) &&
               !switchu::ns::viewHasFlag(fl, switchu::ns::AppViewFlag_IsDownloading);
    };
    // Note: DO NOT penalize AppViewFlag_NeedsUpdate (1<<9) — Horizon sets it on most installed
    // retail titles and ECS replaces the game ExeFS anyway; penalizing it forced YouTube/video apps!
    auto noVerifyNeeded = [](uint32_t fl) {
        return !switchu::ns::viewHasFlag(fl, switchu::ns::AppViewFlag_NeedsVerify);
    };

    std::unordered_set<uint64_t> anyMod;
    std::unordered_set<uint64_t> exefsMod;
    collectAtmosphereModdedTids(anyMod, exefsMod);

    // Pass 1: completely unmodded SD/NAND retail game (no atmosphere/contents/<tid>, not bad/blacklisted)
    for (s32 i = 0; i < count; ++i) {
        const uint64_t tid = tids[i];
        const uint32_t fl  = flags[i];
        if (!isRetail(tid) || !isSdLaunchable(fl) || !noVerifyNeeded(fl)) continue;
        if (isKnownBadDonorTitle(tid) || g_failedDonorTids.count(tid) || anyMod.count(tid)) continue;
        return tid;
    }
    // Pass 2: SD/NAND retail game with NO ExeFS mod (RomFS-only mods do not clash with nx-hbloader)
    for (s32 i = 0; i < count; ++i) {
        const uint64_t tid = tids[i];
        const uint32_t fl  = flags[i];
        if (!isRetail(tid) || !isSdLaunchable(fl) || !noVerifyNeeded(fl)) continue;
        if (isKnownBadDonorTitle(tid) || g_failedDonorTids.count(tid) || exefsMod.count(tid)) continue;
        return tid;
    }
    // Pass 3: inserted GameCard retail game with no ExeFS mod
    for (s32 i = 0; i < count; ++i) {
        const uint64_t tid = tids[i];
        const uint32_t fl  = flags[i];
        if (!isRetail(tid) || !isCardLaunchable(fl) || !noVerifyNeeded(fl)) continue;
        if (isKnownBadDonorTitle(tid) || g_failedDonorTids.count(tid) || exefsMod.count(tid)) continue;
        return tid;
    }
    // Pass 4: any launchable SD/NAND or inserted GameCard retail title without ExeFS mod (allows NeedsVerify)
    for (s32 i = 0; i < count; ++i) {
        const uint64_t tid = tids[i];
        const uint32_t fl  = flags[i];
        if (!isRetail(tid) || (!isSdLaunchable(fl) && !isCardLaunchable(fl))) continue;
        if (isKnownBadDonorTitle(tid) || g_failedDonorTids.count(tid) || exefsMod.count(tid)) continue;
        return tid;
    }
    // Pass 5: last resort (any non-blacklisted launchable retail title)
    for (s32 i = 0; i < count; ++i) {
        const uint64_t tid = tids[i];
        const uint32_t fl  = flags[i];
        if (!isRetail(tid) || (!isSdLaunchable(fl) && !isCardLaunchable(fl))) continue;
        if (g_failedDonorTids.count(tid)) continue;
        return tid;
    }
    for (s32 i = 0; i < count; ++i) {
        const uint64_t tid = tids[i];
        const uint32_t fl  = flags[i];
        if (isRetail(tid) && (isSdLaunchable(fl) || isCardLaunchable(fl))) return tid;
    }
    return 0;
}

static uint64_t findFullRamDonorTitleId() {
    if (g_lastRecordSnapshotValid && g_lastRecordCount > 0) {
        if (uint64_t tid = pickLaunchableDonorFromArrays(g_lastRecordTids, g_lastViewFlags, g_lastRecordCount)) {
            return tid;
        }
    }
    // Warm-boot fast path: reuse view_flags seeded from applist.bin before
    // boot-deferred finishes so we never stall the main thread querying ns on 64 titles.
    {
        std::vector<uint64_t> seededTids;
        std::vector<uint32_t> seededFlags;
        {
            std::lock_guard<std::mutex> lock(g_seededViewFlagsMutex);
            if (!g_seededViewFlags.empty()) {
                seededTids.reserve(g_seededViewFlags.size());
                seededFlags.reserve(g_seededViewFlags.size());
                for (const auto& kv : g_seededViewFlags) {
                    seededTids.push_back(kv.first);
                    seededFlags.push_back(kv.second);
                }
            }
        }
        if (!seededTids.empty()) {
            if (uint64_t tid = pickLaunchableDonorFromArrays(
                    seededTids.data(), seededFlags.data(),
                    static_cast<s32>(seededTids.size()))) {
                return tid;
            }
        }
    }
    // Fallback: query ns records + real ExtApplicationView flags directly (never blindly take recs[0]!)
    std::vector<switchu::ns::ExtApplicationRecord> records(64);
    s32 count = 0;
    if (R_SUCCEEDED(nsListApplicationRecord(
            reinterpret_cast<NsApplicationRecord*>(records.data()),
            static_cast<s32>(records.size()), 0, &count)) && count > 0) {
        records.resize(static_cast<size_t>(count));
        std::vector<switchu::ns::ExtApplicationView> views;
        if (queryApplicationViews(records, views, "donor-find") && views.size() == records.size()) {
            std::vector<uint64_t> tids(count);
            std::vector<uint32_t> flags(count);
            for (s32 i = 0; i < count; ++i) {
                tids[i]  = records[i].id;
                flags[i] = views[i].flags;
            }
            if (uint64_t tid = pickLaunchableDonorFromArrays(tids.data(), flags.data(), count)) {
                return tid;
            }
        }
        // Absolute last resort: first installed 0100... base title if view query failed
        for (s32 i = 0; i < count; ++i) {
            const uint64_t tid = records[i].id;
            if ((tid >> 48) == 0x0100ULL && (tid & 0xFFFULL) == 0ULL &&
                !isKnownBadDonorTitle(tid) && !g_failedDonorTids.count(tid)) {
                return tid;
            }
        }
        for (s32 i = 0; i < count; ++i) {
            if ((records[i].id >> 48) == 0x0100ULL && (records[i].id & 0xFFFULL) == 0ULL) {
                return records[i].id;
            }
        }
    }
    return 0;
}

static bool stageChainloaderForFullRam(const char* nroPath, const char* argvStr) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const char* chainNro = fs::is_regular_file(kChrysalisChainloaderNro, ec)
        ? kChrysalisChainloaderNro : nullptr;
    if (!chainNro) {
        switchu::FileLog::log("[chainloader] FAIL: chainloader.nro missing");
        return false;
    }
    fs::create_directories("sdmc:/config/ChrysalisNX", ec);

    // Stage copy to a temp file FIRST using buffered stdio (devkitA64 std::filesystem::copy_file
    // fails on Switch FAT32 sdmc:/!), so sdmc:/hbmenu.nro is never left missing on error.
    const fs::path hbmenu = "sdmc:/hbmenu.nro";
    const fs::path hbTmp  = "sdmc:/hbmenu.nro.chrysalis-tmp";
    const fs::path hbOrig = "sdmc:/hbmenu.nro.chrysalis-original";
    fs::remove(hbTmp, ec);
    if (!copyFileBuffered(chainNro, hbTmp.c_str())) {
        switchu::FileLog::log("[chainloader] FAIL: copyFileBuffered(%s -> %s) failed",
                              chainNro, hbTmp.c_str());
        fs::remove(hbTmp, ec);
        return false;
    }

    // Preserve user's original sdmc:/hbmenu.nro once (restored by chainloader on exit!)
    ec.clear();
    if (fs::is_regular_file(hbmenu, ec) && !fs::is_regular_file(hbOrig, ec)) {
        ec.clear();
        fs::rename(hbmenu, hbOrig, ec);
        if (ec) {
            switchu::FileLog::log("[chainloader] FAIL: backup rename hbmenu.nro ec=%d", ec.value());
            fs::remove(hbTmp, ec);
            return false;
        }
    }
    ec.clear();
    fs::remove(hbmenu, ec);
    ec.clear();
    fs::rename(hbTmp, hbmenu, ec);
    if (ec) {
        switchu::FileLog::log("[chainloader] FAIL: rename tmp -> hbmenu.nro ec=%d", ec.value());
        fs::remove(hbTmp, ec);
        restoreChainloaderState("stage-rename-fail");
        return false;
    }

    fs::remove("sdmc:/config/ChrysalisNX/hbl_chained.txt", ec);
    fs::remove("sdmc:/config/ChrysalisNX/hbl_now.txt", ec);
    {
        std::ofstream next("sdmc:/config/ChrysalisNX/hbl_next.txt", std::ios::trunc);
        if (!next) {
            switchu::FileLog::log("[chainloader] FAIL: could not write hbl_next.txt");
            restoreChainloaderState("stage-next-fail");
            return false;
        }
        next << (nroPath ? nroPath : "") << "\n";
        if (argvStr && argvStr[0]) next << argvStr << "\n";
    }
    switchu::commitSdCard("stage-chainloader");
    switchu::FileLog::log("[chainloader] staged %s -> %s", chainNro, nroPath ? nroPath : "");
    return true;
}

// Sleep is not a power-down: the process keeps running, the card stays mounted
// and the daemon has to be alive on the other side to handle the wake. The menu
// does need a handoff before the console stops responding. Left on its own it
// keeps submitting frames, playing music and running its per-frame work for the
// whole sleep, which is what flattened the battery in sleep mode.
static std::atomic<bool> g_lockScreenEnabled{false};
// 0=Sleep, 1=Lock only, 2=Lock then Sleep (when Lock Screen is enabled)
static std::atomic<uint8_t> g_powerButtonAction{0};

static void startSleepSequence(const char* source, bool lowBattery = false) {
    if (g_sleepInProgress.exchange(true))
        return;

    closeMenuAloneApmSession("sleep");
    stopAllBtmsysOperations("sleep");
    pauseAndFlushTicoPlaytime("sleep", false, false);

    // Clear queued navigation actions and pending Close Software handoff so
    // pre-sleep actions can never execute on wake past the Lock Screen.
    if (!g_actionQueue.empty()) {
        switchu::FileLog::log("[power] clearing %zu queued action(s) before sleep",
                              g_actionQueue.size());
        g_actionQueue.clear();
    }
    if (g_pendingTerminateAfterMenuExit) {
        switchu::FileLog::log("[power] clearing pending terminate-after-menu-exit before sleep");
        g_pendingTerminateAfterMenuExit = false;
        g_pendingTerminateAfterMenuExitTitle = 0;
        g_pendingTerminateAfterMenuExitRequestId = 0;
    }

    switchu::FileLog::logCommit(
        "[power] sleep requested source=%s lowBat=%d menuActive=%d pending=%d mode=%u",
        source, lowBattery ? 1 : 0, daemon::menu_la::isActive() ? 1 : 0,
        g_pendingHomeMenuLaunch ? 1 : 0,
        static_cast<unsigned>(g_pendingHomeMenuMode));

    if (g_pendingHomeMenuLaunch) {
        switchu::FileLog::log("[power] clearing pending HOME foreground handoff before sleep");
        clearPendingHomeMenuLaunch();
    }

    // Preserve final SD state before Horizon suspends the SoC.
    if (!g_sdCardRemoved.load(std::memory_order_acquire))
        switchu::commitSdCard("sleep");

    // Exact CardsNX sleep sequence:
    // - If HOME menu is currently active, notify SleepSequence and give a short
    //   150ms settle so it pauses audio/MTP/Discord cleanly (NEVER launch a new
    //   menu or yank foreground from a game during sleep entry!).
    // - Invalidate the AM transition layer when Lock Screen is enabled so wake
    //   doesn't flash stale game/menu frames.
    if (daemon::menu_la::isActive()) {
        pushNotification(smi::MenuMessage::SleepSequence);
        svcSleepThread(150'000'000ULL);
    }
    if (g_lockScreenEnabled.load() || g_parentalLockActive.load()) {
        appletInvalidateTransitionLayer();
    }

    const Result rc = appletStartSleepSequence(true);
    switchu::FileLog::log("[power] StartSleepSequence rc=0x%X", rc);
    if (R_FAILED(rc)) {
        g_sleepInProgress.store(false);
        if (lowBattery) {
            if (checkCriticalBatteryShutdown("low-battery-sleep-failed"))
                return;
        }
        if (daemon::menu_la::isActive()) {
            pushNotification(smi::MenuMessage::WakeUp);
        } else if (daemon::app::isRunning() && daemon::app::hasForeground()) {
            resumeTicoPlaytimeTracking("sleep-fail");
        }
    }
}

static void startPowerSequence(const char* source, smi::SystemMessage action) {
    cancelViewPolling(source);

    // Sleep keeps the filesystem mounted, the running game intact, and the
    // daemon alive (CardsNX pattern: enter startSleepSequence BEFORE touching
    // foreground ownership!).
    if (action == smi::SystemMessage::EnterSleep) {
        startSleepSequence(source);
        return;
    }

    if (g_sleepInProgress.load())
        return;
    if (g_powerSequenceStarted.exchange(true))
        return;

    closeMenuAloneApmSession(source);
    stopAllBtmsysOperations(source);
    takeForegroundFromRunningApp(source);

    // The menu committed its writers before sending this command. The daemon
    // can still write cache/catalog/presence/log data in the small IPC gap, so
    // join all background writers and commit once more from this process.
    // The views worker only queries ns (no SD writes), so it is not joined here:
    // an in-flight query must not delay a power request.
    switchu::daemon::presence::stop();
    stopEventManager();
    stopControlCacheWorker();
    stopClockWorker();
    if (!g_sdCardRemoved.load(std::memory_order_acquire) &&
        !switchu::commitSdCard("daemon power handoff")) {
        constexpr const char* failure =
            "[SwitchU-daemon] SD commit failed; power cancelled";
        svcOutputDebugString(failure, std::strlen(failure));
        g_powerSequenceStarted.store(false);
        startControlCacheWorker();
        startEventManager();
        startClockWorker();
        switchu::daemon::presence::startIfEnabled();
        return;
    }

    switch (action) {
        case smi::SystemMessage::Shutdown:
            requestPowerStateChange(source, false);
            break;
        case smi::SystemMessage::Reboot:
            requestPowerStateChange(source, true);
            break;
        default:
            break;
    }
}

static void openMenuFromHome(const char* source) {
    const uint64_t homeStartedAt = armGetSystemTick();
    switchu::FileLog::log("[%s] HOME request tick_ms=%lu", source, tickMsNow());
    logHomeState(source, "request");
    cancelViewPolling("home");

    if (g_sleepInProgress.load())
        return;

    if (g_pendingHomeMenuLaunch) {
        if (armTicksToNs(homeStartedAt - g_pendingHomeMenuStartedAt)
                >= kHomeForegroundHandoffDeadlineNs) {
            expirePendingHomeHandoff(source);
            return;
        }
        // Reset retry timer so mainLoop asks AM cleanly if still waiting.
        g_pendingHomeMenuRetryAt = 0;
        switchu::FileLog::log("[%s] HOME ignored: foreground handoff already pending", source);
        return;
    }

    // CardsNX unified foreground handoff: whenever no menu/applet holds the screen,
    // queue g_pendingHomeMenuLaunch and let mainLoop confirm ChangeIntoForeground
    // before launching the AllForeground menu applet.
    if (!daemon::menu_la::hasHolder() && !g_foregroundAppletActive) {
        g_menuGfxRelaunchTries = 0;
        g_menuGfxRelaunchPending = false;
        g_menuRelaunchCooldownUntilTick = 0;
        g_pendingHomeMenuLaunch = true;
        g_pendingHomeMenuSource = source;
        g_pendingHomeMenuStartedAt = homeStartedAt;
        g_pendingHomeMenuRetryAt = 0;
        g_pendingHomeMenuMode = smi::MenuStartMode::MainMenu;
        g_pendingHomeMenuLockWake = 0;
        g_pendingHomeNeedFreshFg = daemon::app::isRunning() && daemon::app::hasForeground();
        armCatalogHold(kCatalogHoldAfterHomeNs);
        switchu::FileLog::log("[%s] HOME queued foreground handoff (sysFg=%d needFreshFg=%d)",
                              source, g_systemHasForeground ? 1 : 0,
                              g_pendingHomeNeedFreshFg ? 1 : 0);
        return;
    }

    if (daemon::menu_la::isActive()) {
        switchu::FileLog::log("[%s] HOME forwarding HomeRequest to active menu", source);
        pushNotification(smi::MenuMessage::HomeRequest);
    } else if (g_foregroundAppletActive) {
        switchu::FileLog::log("[%s] HOME requested while foreground applet active", source);
        g_pendingForegroundAppletHome = true;
    }
}

static bool sendViewFlagsUpdates(bool* outStopPolling = nullptr) {
    if (outStopPolling)
        *outStopPolling = false;

    std::vector<switchu::ns::ExtApplicationRecord> records;
    if (!listApplicationRecords(records, "views"))
        return false;

    const s32 count = static_cast<s32>(records.size());

    if (!g_lastRecordSnapshotValid || count != g_lastRecordCount) {
        switchu::FileLog::log("[views] title count changed %d -> %d, full reload needed",
                              g_lastRecordCount, count);
        g_lastRecordSnapshotValid = false;
        g_appCatalogRefreshPending.store(true);
        return true;
    }

    // Build lookup from previous snapshot so we only query NS views for titles
    // whose record metadata actually changed (or that are downloading / on a
    // gamecard). Avoids stalling the daemon main thread for 18-22s on 500+
    // title libraries every time a game launches or exits.
    struct PrevEntry {
        uint32_t flags;
        uint64_t updated;
        uint16_t meta;
    };
    std::unordered_map<uint64_t, PrevEntry> prevMap;
    prevMap.reserve(static_cast<std::size_t>(g_lastRecordCount) * 2 + 1);
    for (s32 j = 0; j < g_lastRecordCount; ++j) {
        prevMap[g_lastRecordTids[j]] = PrevEntry{
            g_lastViewFlags[j], g_lastRecordUpdated[j], g_lastRecordMeta[j]};
    }

    std::vector<switchu::ns::ExtApplicationRecord> deltaRecords;
    std::vector<s32> deltaIndices;
    std::vector<uint32_t> resolvedFlags(static_cast<std::size_t>(count), 0);
    bool anyDownloading = false;

    for (s32 i = 0; i < count; ++i) {
        const auto it = prevMap.find(records[i].id);
        if (it == prevMap.end()) {
            switchu::FileLog::log("[views] new title 0x%016lX detected, full reload needed",
                                  static_cast<unsigned long>(records[i].id));
            g_lastRecordSnapshotValid = false;
            g_appCatalogRefreshPending.store(true);
            return true;
        }
        const PrevEntry& prev = it->second;
        resolvedFlags[static_cast<std::size_t>(i)] = prev.flags;
        const bool isDownloading =
            switchu::ns::viewHasFlag(prev.flags, switchu::ns::AppViewFlag_IsDownloading);
        const bool isGameCard =
            switchu::ns::viewHasFlag(prev.flags, switchu::ns::AppViewFlag_IsGameCard);
        if (isDownloading)
            anyDownloading = true;
        const uint16_t curMeta = packRecordMeta(records[i]);
        if (records[i].last_updated != prev.updated || curMeta != prev.meta ||
            isDownloading || isGameCard) {
            deltaRecords.push_back(records[i]);
            deltaIndices.push_back(i);
        }
    }

    int pushed = 0;
    if (!deltaRecords.empty()) {
        std::vector<switchu::ns::ExtApplicationView> deltaViews;
        if (queryApplicationViews(deltaRecords, deltaViews, "views")) {
            for (std::size_t k = 0; k < deltaRecords.size(); ++k) {
                const s32 idx = deltaIndices[k];
                const uint32_t oldFlags = resolvedFlags[static_cast<std::size_t>(idx)];
                const uint32_t newFlags = deltaViews[k].flags;
                resolvedFlags[static_cast<std::size_t>(idx)] = newFlags;
                if (switchu::ns::viewHasFlag(newFlags, switchu::ns::AppViewFlag_IsDownloading))
                    anyDownloading = true;
                if (newFlags != oldFlags) {
                    pushNotification(smi::MenuMessage::AppViewFlagsUpdate,
                                     deltaRecords[k].id, newFlags);
                    ++pushed;
                }
            }
        }
    }

    for (s32 i = 0; i < count; ++i) {
        g_lastRecordTids[i]    = records[i].id;
        g_lastViewFlags[i]     = resolvedFlags[static_cast<std::size_t>(i)];
        g_lastRecordUpdated[i] = records[i].last_updated;
        g_lastRecordMeta[i]    = packRecordMeta(records[i]);
    }
    g_lastRecordCount = count;

    if (pushed > 0)
        g_viewsFlagChangedSinceCatalog = true;
    if (outStopPolling && pushed == 0 && !anyDownloading)
        *outStopPolling = true;

    switchu::FileLog::log("[views] checked %d titles (delta=%zu), pushed %d flag updates",
                          count, deltaRecords.size(), pushed);
    return false;
}

static bool recordEventNeedsCatalogRebuild() {
    if (!g_lastRecordSnapshotValid || g_lastRecordCount <= 0)
        return true;
    if (g_viewsFlagChangedSinceCatalog)
        return true;

    std::vector<switchu::ns::ExtApplicationRecord> records;
    if (!listApplicationRecords(records, "catalog-check"))
        return true;

    const s32 count = static_cast<s32>(records.size());
    if (count != g_lastRecordCount)
        return true;

    struct PrevEntry {
        uint32_t flags;
        uint64_t updated;
        uint16_t meta;
    };
    std::unordered_map<uint64_t, PrevEntry> prevMap;
    prevMap.reserve(static_cast<std::size_t>(g_lastRecordCount) * 2 + 1);
    for (s32 j = 0; j < g_lastRecordCount; ++j) {
        prevMap[g_lastRecordTids[j]] = PrevEntry{
            g_lastViewFlags[j], g_lastRecordUpdated[j], g_lastRecordMeta[j]};
    }

    std::vector<switchu::ns::ExtApplicationRecord> deltaRecords;
    std::vector<uint32_t> deltaOldFlags;
    for (s32 i = 0; i < count; ++i) {
        const auto it = prevMap.find(records[i].id);
        if (it == prevMap.end())
            return true;
        const PrevEntry& prev = it->second;
        const bool isDownloading =
            switchu::ns::viewHasFlag(prev.flags, switchu::ns::AppViewFlag_IsDownloading);
        const bool isGameCard =
            switchu::ns::viewHasFlag(prev.flags, switchu::ns::AppViewFlag_IsGameCard);
        if (records[i].last_updated != prev.updated ||
            packRecordMeta(records[i]) != prev.meta ||
            isDownloading || isGameCard) {
            deltaRecords.push_back(records[i]);
            deltaOldFlags.push_back(prev.flags);
        }
    }

    if (!deltaRecords.empty()) {
        std::vector<switchu::ns::ExtApplicationView> deltaViews;
        if (!queryApplicationViews(deltaRecords, deltaViews, "catalog-check"))
            return true;
        for (std::size_t k = 0; k < deltaRecords.size(); ++k) {
            if (deltaViews[k].flags != deltaOldFlags[k])
                return true;
        }
        // Update stored record timestamps/meta so subsequent checks stay idle.
        for (s32 i = 0; i < count; ++i) {
            const auto it = prevMap.find(records[i].id);
            g_lastRecordTids[i]    = records[i].id;
            g_lastViewFlags[i]     = it->second.flags;
            g_lastRecordUpdated[i] = records[i].last_updated;
            g_lastRecordMeta[i]    = packRecordMeta(records[i]);
        }
    }

    switchu::FileLog::log(
        "[catalog] skipped redundant record-event rebuild (%d titles unchanged, delta=%zu)",
        count, deltaRecords.size());
    return false;
}

static void handleGeneralChannel() {
    AppletStorage st;
    if (R_FAILED(appletPopFromGeneralChannel(&st))) return;

    struct SamsHeader {
        u32 magic;
        u32 version;
        u32 msg;
        u32 reserved;
    } hdr = {};

    s64 sz = 0;
    appletStorageGetSize(&st, &sz);
    if (sz > 0)
        appletStorageRead(&st, 0, &hdr, (size_t)sz < sizeof(hdr) ? (size_t)sz : sizeof(hdr));
    appletStorageClose(&st);

    if (hdr.magic != 0x534D4153) return;

    switchu::FileLog::log("[sams] msg=%u", hdr.msg);
    switch (hdr.msg) {
        case 2:
        switchu::FileLog::log("[sams] -> Home");
        openMenuFromHome("sams");
        break;
        case 3:
        switchu::FileLog::log("[sams] -> Sleep");
        startPowerSequence("sams-sleep", smi::SystemMessage::EnterSleep);
        break;
        case 5:
        switchu::FileLog::log("[sams] -> Shutdown");
        startPowerSequence("sams-shutdown", smi::SystemMessage::Shutdown);
        break;
        case 6:
        switchu::FileLog::log("[sams] -> Reboot");
        startPowerSequence("sams-reboot", smi::SystemMessage::Reboot);
        break;
    }
}

static void finishSleepSequence() {
    g_sleepInProgress.exchange(false);
    const bool menuLive = daemon::menu_la::isActive() && !daemon::menu_la::isFinished();
    switchu::FileLog::log("[power] wake (menuActive=%d menuLive=%d appRunning=%d fgApplet=%d lock=%d)",
                          daemon::menu_la::isActive() ? 1 : 0,
                          menuLive ? 1 : 0,
                          daemon::app::isRunning() ? 1 : 0,
                          g_foregroundAppletActive ? 1 : 0,
                          (g_lockScreenEnabled.load() || g_parentalLockActive.load()) ? 1 : 0);
    refreshPctlPlayTimerEnabled();
    switchu::daemon::presence::notifyStateChanged(false);

    const bool lockEnabled = g_lockScreenEnabled.load() || g_parentalLockActive.load();
    if (g_foregroundAppletActive && !lockEnabled)
        return;

    if (lockEnabled)
        appletInvalidateTransitionLayer();

    // Exact CardsNX wakeTarget routing:
    // 1. Existing live (non-finished) menu -> push WakeUp + OperationModeChanged + keep FG.
    if (menuLive) {
        pushNotification(smi::MenuMessage::WakeUp);
        const auto mode = static_cast<uint32_t>(appletGetOperationMode());
        pushNotification(smi::MenuMessage::OperationModeChanged, 0, mode);
        appletRequestToGetForeground();
        if (!daemon::app::isRunning()) {
            g_pendingMenuAlonePerfBump.store(true, std::memory_order_release);
            g_menuAlonePerfBumpNotBefore =
                armGetSystemTick() + armNsToTicks(kMenuAlonePerfBumpDelayNs);
        }
        return;
    }

    // 2. Lock Screen / Parental lock active -> defer to mainLoop foreground handoff
    //    (NEVER call appletRequestToGetForeground synchronously inside AE msg=26!).
    if (lockEnabled) {
        g_pendingHomeMenuLaunch = true;
        g_pendingHomeMenuMode = smi::MenuStartMode::LockScreen;
        g_pendingHomeMenuLockWake = 1;
        g_pendingHomeMenuSource = "wake-lock";
        g_pendingHomeMenuStartedAt = armGetSystemTick();
        g_pendingHomeMenuRetryAt = 0;
        g_pendingHomeNeedFreshFg = daemon::app::isRunning() && daemon::app::hasForeground();
        armCatalogHold(kCatalogHoldAfterHomeNs);
        if (g_foregroundAppletActive) {
            g_pendingForegroundAppletHome = true;
        }
        return;
    }

    if (g_pendingHomeMenuLaunch) {
        g_pendingHomeMenuRetryAt = 0;
        return;
    }

    // 3. Running game with lock screen off -> resume game directly.
    if (daemon::app::isRunning()) {
        if (daemon::app::hasForeground() || R_SUCCEEDED(daemon::app::resume())) {
            g_systemHasForeground = false;
            resumeTicoPlaytimeTracking("wake-resume");
            return;
        }
    }

    // 4. Otherwise open HOME menu cleanly via foreground handoff.
    openMenuFromHome("wake");
}

static bool handleAppletMessages() {
    u32 msg = 0;
    Result rc = appletGetMessage(&msg);
    if (R_FAILED(rc))
        return false;

    switchu::FileLog::log("[ae] msg=%u", msg);

    // appletGetMessage only dequeues — libnx caches (operation/performance/
    // focus) refresh in appletProcessMessage. Do that before we read mode.
    if (msg == AppletMessage_OperationModeChanged
        || msg == AppletMessage_PerformanceModeChanged
        || msg == AppletMessage_FocusStateChanged) {
        appletProcessMessage(msg);
    }

    switch (msg) {
        case 1:
        if (!g_systemHasForeground)
            g_pendingHomeMenuRetryAt = 0;
        g_systemHasForeground = true;
        if (g_pendingHomeMenuLaunch && g_pendingHomeMenuStartedAt != 0) {
            switchu::FileLog::log(
                "[ae] -> ChangeIntoForeground pending_wait_ms=%lu tick_ms=%lu",
                elapsedMsSince(g_pendingHomeMenuStartedAt), tickMsNow());
        } else {
            switchu::FileLog::log("[ae] -> ChangeIntoForeground tick_ms=%lu", tickMsNow());
        }
        break;

        case 2:
        // AppletMessage_ChangeIntoBackground: another foreground participant is
        // taking over.
        g_systemHasForeground = false;
        switchu::FileLog::log("[ae] -> ChangeIntoBackground");
        break;

        case 20:
        if (g_sleepInProgress.load())
            finishSleepSequence();
        else
            openMenuFromHome("ae");
        break;

        case 22: { // DetectShortPressingPowerButton
            const uint8_t pb = g_lockScreenEnabled.load() ? g_powerButtonAction.load() : 0;
            if (pb == 1 && !g_sleepInProgress.load()) {
                // Lock only (stay awake)
                switchu::FileLog::log("[ae] -> Power button Lock-only");
                if (daemon::menu_la::isActive() && !daemon::menu_la::isFinished()) {
                    pushNotification(smi::MenuMessage::ShowLock);
                } else {
                    g_pendingHomeMenuLaunch = true;
                    g_pendingHomeMenuMode = smi::MenuStartMode::LockScreen;
                    g_pendingHomeMenuLockWake = 1;
                    g_pendingHomeMenuSource = "power-lock";
                    g_pendingHomeMenuStartedAt = armGetSystemTick();
                    g_pendingHomeMenuRetryAt = 0;
                    g_pendingHomeNeedFreshFg = daemon::app::isRunning() && daemon::app::hasForeground();
                    armCatalogHold(kCatalogHoldAfterHomeNs);
                    if (g_foregroundAppletActive)
                        g_pendingForegroundAppletHome = true;
                }
                break;
            }
            if (pb == 2 && !g_sleepInProgress.load() &&
                daemon::menu_la::isActive() && !daemon::menu_la::isFinished()) {
                pushNotification(smi::MenuMessage::ShowLock);
            }
            switchu::FileLog::log("[ae] -> Sleep (msg=22 pb=%u)", static_cast<unsigned>(pb));
            startSleepSequence("applet-sleep");
            break;
        }

        case 28: // low battery sleep request
        switchu::FileLog::log("[ae] -> LowBatterySleep (msg=28)");
        startSleepSequence("applet-low-battery-sleep", /*lowBattery=*/true);
        break;

        case 27: // thermal sleep request
        case 29:
        case 32:
        switchu::FileLog::log("[ae] -> Sleep (msg=%u)", msg);
        startSleepSequence("applet-sleep");
        break;

        case 26:
        finishSleepSequence();
        break;

        case 33: { // AppletMessage_SdCardRemoved
            g_sdCardRemoved.store(true, std::memory_order_release);
            switchu::daemon::presence::onSdCardRemoved();
            constexpr const char* kSdMsg = "[Chrysalis-daemon] SdCardRemoved (msg=33) — halting SD writes";
            svcOutputDebugString(kSdMsg, std::strlen(kSdMsg));
            switchu::FileLog::haltWrites();
            if (daemon::menu_la::isActive()) {
                g_sdCardEjectedNotified = pushNotification(smi::MenuMessage::SdCardEjected);
            }
            break;
        }

        case AppletMessage_OperationModeChanged: {
            // Live dock/undock: tell the menu so it can resize its VI layer.
            // payload carries Console(1)/Handheld(0) — menu libnx cache is stale.
            const auto mode = static_cast<uint32_t>(appletGetOperationMode());
            switchu::FileLog::log("[ae] -> OperationModeChanged mode=%u", mode);
            // Undock correctly drops APM to handheld; redock does not always
            // promote it back to Docked — sys-clk then sticks on Official charger.
            syncPerformanceModeFromOperation("operation-mode");
            pushNotification(smi::MenuMessage::OperationModeChanged, 0, mode);
            break;
        }
    }
    return true;
}

static void pumpForegroundAppletMessages() {
    handleGeneralChannel();
    while (handleAppletMessages()) {}
}

static bool consumeForegroundAppletHomeRequest() {
    if (!g_pendingForegroundAppletHome)
        return false;
    g_pendingForegroundAppletHome = false;
    return true;
}

static Result launchLibraryApplet(AppletId id, const char* name,
                                  const void* inData = nullptr, size_t inDataSize = 0,
                                  u32 libAppletVersion = 0,
                                  void (*onStarted)() = nullptr) {
    switchu::FileLog::log("[applet] launching %s id=0x%X version=0x%X in=%zu",
                          name, (u32)id, libAppletVersion, inDataSize);
    closeMenuAloneApmSession(name ? name : "library-applet");
    Result fgRc = appletRequestToGetForeground();
    switchu::FileLog::log("[applet] %s RequestToGetForeground rc=0x%X", name, fgRc);

    g_foregroundAppletActive = true;
    g_pendingForegroundAppletHome = false;
    daemon::LibraryAppletInput input{inData, inDataSize};
    const daemon::LibraryAppletRequest request{
        .id = id,
        .name = name,
        .version = libAppletVersion,
        .pushCommonArgs = libAppletVersion != 0,
        .playStartupSound = true,
        .inputs = inData && inDataSize ? &input : nullptr,
        .inputCount = inData && inDataSize ? 1U : 0U,
        .onStarted = onStarted,
    };
    const Result rc = daemon::runLibraryApplet(
        request, pumpForegroundAppletMessages,
        consumeForegroundAppletHomeRequest);
    g_foregroundAppletActive = false;
    return rc;
}

// fsp-ldr allows one session, and ldr already holds it. Mounting the stock
// Album ExeFS from this process fails with 0x615. Native Album instead holds
// Atmosphere's override key only until the Album process has started.
static bool g_nativeAlbumHiddbg = false;
static bool g_nativeAlbumHdls = false;
static bool g_nativeAlbumPad = false;
static HiddbgHdlsSessionId g_nativeAlbumHdlsSession = {};
static HiddbgHdlsHandle g_nativeAlbumHdlsHandle = {};
alignas(0x1000) static u8 g_nativeAlbumHdlsBuffer[0x1000];

static std::string trimCopy(std::string value) {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t' || value.front() == '\r'))
        value.erase(value.begin());
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t' || value.back() == '\r'))
        value.pop_back();
    return value;
}

static u64 albumOverrideButton(const std::string& name) {
    if (name == "A") return HidNpadButton_A;
    if (name == "B") return HidNpadButton_B;
    if (name == "X") return HidNpadButton_X;
    if (name == "Y") return HidNpadButton_Y;
    if (name == "L") return HidNpadButton_L;
    if (name == "R") return HidNpadButton_R;
    if (name == "ZL") return HidNpadButton_ZL;
    if (name == "ZR") return HidNpadButton_ZR;
    if (name == "PLUS") return HidNpadButton_Plus;
    if (name == "MINUS") return HidNpadButton_Minus;
    return HidNpadButton_R;
}

// Returns true when Atmosphere opens hbmenu for Album unless the override key
// is held. That is the stock `!R` default.
static bool albumNeedsOverrideKeyHeld(u64* keyOut) {
    bool overrideByDefault = true;
    u64 key = HidNpadButton_R;
    u64 programId = smi::kMenuTakeoverProgramId;
    std::ifstream in("sdmc:/atmosphere/config/override_config.ini");
    if (in) {
        std::string line;
        bool inHbl = false;
        while (std::getline(in, line)) {
            line = trimCopy(line);
            if (line.empty() || line[0] == ';' || line[0] == '#')
                continue;
            if (line.front() == '[' && line.back() == ']') {
                std::string section = line.substr(1, line.size() - 2);
                for (char& ch : section)
                    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                inHbl = section == "hbl_config";
                continue;
            }
            if (!inHbl)
                continue;
            const auto eq = line.find('=');
            if (eq == std::string::npos)
                continue;
            std::string name = trimCopy(line.substr(0, eq));
            std::string value = trimCopy(line.substr(eq + 1));
            for (char& ch : name)
                ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            if (name == "program_id" || name == "title_id" || name == "program_id_0") {
                programId = std::strtoull(value.c_str(), nullptr, 16);
            } else if (name == "override_key" || name == "override_key_0") {
                overrideByDefault = !value.empty() && value.front() == '!';
                std::string button = overrideByDefault ? value.substr(1) : value;
                for (char& ch : button)
                    ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
                key = albumOverrideButton(trimCopy(button));
            }
        }
    }
    if (keyOut)
        *keyOut = key;
    // A different HBL title means Album already launches as the stock applet.
    if (programId != smi::kMenuTakeoverProgramId)
        return false;
    return overrideByDefault;
}

static void releaseNativeAlbumKeyHold() {
    if (g_nativeAlbumPad) {
        hiddbgDetachHdlsVirtualDevice(g_nativeAlbumHdlsHandle);
        g_nativeAlbumPad = false;
        g_nativeAlbumHdlsHandle = {};
    }
    if (g_nativeAlbumHdls) {
        hiddbgReleaseHdlsWorkBuffer(g_nativeAlbumHdlsSession);
        g_nativeAlbumHdls = false;
        g_nativeAlbumHdlsSession = {};
    }
    if (g_nativeAlbumHiddbg) {
        hiddbgExit();
        g_nativeAlbumHiddbg = false;
    }
}

static Result holdNativeAlbumOverrideKey() {
    releaseNativeAlbumKeyHold();
    u64 key = HidNpadButton_R;
    if (!albumNeedsOverrideKeyHeld(&key)) {
        switchu::FileLog::log("[album] native launch needs no override key");
        return 0;
    }

    Result rc = hiddbgInitialize();
    if (R_FAILED(rc)) {
        switchu::FileLog::log("[album] hiddbgInitialize FAIL: 0x%X", rc);
        return rc;
    }
    g_nativeAlbumHiddbg = true;

    rc = hiddbgAttachHdlsWorkBuffer(&g_nativeAlbumHdlsSession,
                                    g_nativeAlbumHdlsBuffer,
                                    sizeof(g_nativeAlbumHdlsBuffer));
    if (R_FAILED(rc)) {
        switchu::FileLog::log("[album] Hdls work buffer FAIL: 0x%X", rc);
        releaseNativeAlbumKeyHold();
        return rc;
    }
    g_nativeAlbumHdls = true;

    HiddbgHdlsDeviceInfo info{};
    info.deviceType = HidDeviceType_FullKey3;
    info.npadInterfaceType = HidNpadInterfaceType_Bluetooth;
    rc = hiddbgAttachHdlsVirtualDevice(&g_nativeAlbumHdlsHandle, &info);
    if (R_FAILED(rc)) {
        switchu::FileLog::log("[album] Hdls virtual pad FAIL: 0x%X", rc);
        releaseNativeAlbumKeyHold();
        return rc;
    }
    g_nativeAlbumPad = true;

    HiddbgHdlsState state{};
    state.battery_level = 4;
    state.flags = BIT(0);
    state.buttons = key;
    rc = hiddbgSetHdlsState(g_nativeAlbumHdlsHandle, &state);
    if (R_FAILED(rc)) {
        switchu::FileLog::log("[album] Hdls state FAIL: 0x%X", rc);
        releaseNativeAlbumKeyHold();
        return rc;
    }
    // Give HID a moment to publish the virtual pad before Album starts.
    svcSleepThread(80'000'000ULL);
    switchu::FileLog::log("[album] holding override key 0x%llX for native Album",
                          static_cast<unsigned long long>(key));
    return 0;
}

static u32 controllerAppletVersion() {
    if (hosversionAtLeast(11, 0, 0)) return 0x8;
    if (hosversionAtLeast(8, 0, 0)) return 0x7;
    if (hosversionAtLeast(6, 0, 0)) return 0x5;
    if (hosversionAtLeast(3, 0, 0)) return 0x4;
    return 0x3;
}

static Result setupControllerPrivateArg(HidLaControllerSupportArgPrivate& privateArg,
                                        HidLaControllerSupportMode mode,
                                        size_t publicArgSize,
                                        bool homeMenuStyle) {
    privateArg.private_size = sizeof(privateArg);
    privateArg.arg_size = publicArgSize;
    privateArg.flag0 = homeMenuStyle ? 1 : 0;
    privateArg.flag1 = 1;
    privateArg.mode = mode;
    if (hosversionAtLeast(3, 0, 0)) {
        Result setupRc = hidGetSupportedNpadStyleSet(&privateArg.npad_style_set);
        // Always Horizontal for HOME-style Controllers so SL+SR single Joy-Con
        // registration matches qlaunch (issue #218).
        privateArg.npad_joy_hold_type = HidNpadJoyHoldType_Horizontal;
        return setupRc;
    } else {
        privateArg.npad_style_set = 0;
        privateArg.npad_joy_hold_type = HidNpadJoyHoldType_Horizontal;
    }
    return 0;
}

static Result runControllerApplet(const char* name,
                                  HidLaControllerSupportArgPrivate& privateArg,
                                  const void* publicArg,
                                  size_t publicArgSize) {
    HidLaControllerSupportResultInfoInternal output{};
    const daemon::LibraryAppletInput inputs[] = {
        {&privateArg, sizeof(privateArg)},
        {publicArg, publicArgSize},
    };
    daemon::LibraryAppletRequest request{
        .id = AppletId_LibraryAppletController,
        .name = name,
        .version = controllerAppletVersion(),
        .playStartupSound = true,
        .inputs = inputs,
        .inputCount = 2,
        .output = &output,
        .outputSize = sizeof(output),
    };

    closeMenuAloneApmSession(name ? name : "controller-applet");
    appletRequestToGetForeground();
    g_foregroundAppletActive = true;
    g_pendingForegroundAppletHome = false;
    Result rc = daemon::runLibraryApplet(
        request, pumpForegroundAppletMessages,
        consumeForegroundAppletHomeRequest);
    g_foregroundAppletActive = false;
    switchu::FileLog::log(
        "[applet] %s output res=0x%X players=%d selected=%u runner=0x%X",
        name, output.res, output.info.player_count, output.info.selected_id, rc);
    if (R_SUCCEEDED(rc) && output.res == 1) {
        switchu::FileLog::log("[applet] %s completed outcome=cancelled", name);
    } else if (R_SUCCEEDED(rc) && output.res != 0) {
         rc = MAKERESULT(Module_Libnx, LibnxError_LibAppletBadExit);
    }
    return rc;
}

static Result launchControllerPairing() {
    switchu::FileLog::log("[applet] launching Controller pairing");
    HidLaControllerSupportArg arg;
    hidLaCreateControllerSupportArg(&arg);
    arg.hdr.player_count_max = 8;
    // Match stock HOME Change Grip/Order: disconnect active wireless pads so
    // controllers perform a clean handshake, re-pair, and player-order reset.
    arg.hdr.enable_take_over_connection = 0;
    arg.hdr.enable_single_mode = false;

    HidLaControllerSupportArgV3 legacyArg{};
    const void* publicArg = &arg;
    size_t publicArgSize = sizeof(arg);
    if (hosversionBefore(8, 0, 0)) {
        legacyArg.hdr = arg.hdr;
        std::memcpy(legacyArg.identification_color, arg.identification_color,
                    sizeof(legacyArg.identification_color));
        legacyArg.enable_explain_text = arg.enable_explain_text;
        std::memcpy(legacyArg.explain_text, arg.explain_text,
                    sizeof(legacyArg.explain_text));
        legacyArg.hdr.player_count_min = std::min<s8>(legacyArg.hdr.player_count_min, 4);
        legacyArg.hdr.player_count_max = std::min<s8>(legacyArg.hdr.player_count_max, 4);
        publicArg = &legacyArg;
        publicArgSize = sizeof(legacyArg);
    }

    HidLaControllerSupportArgPrivate privateArg{};
    Result rc = setupControllerPrivateArg(
        privateArg, HidLaControllerSupportMode_ShowControllerSupport,
        publicArgSize, true);
    if (R_SUCCEEDED(rc))
        rc = runControllerApplet("Controllers", privateArg, publicArg, publicArgSize);
    if (R_FAILED(rc))
        switchu::FileLog::log("[applet] Controller FAIL: 0x%X", rc);
    else
        switchu::FileLog::log("[applet] Controller pairing done");
    return rc;
}

static Result launchControllerRemapping() {
    if (hosversionBefore(11, 0, 0))
        return MAKERESULT(Module_Libnx, LibnxError_IncompatSysVer);

    HidLaControllerKeyRemappingArg arg{};
    hidLaCreateControllerKeyRemappingArg(&arg);
    HidLaControllerSupportArgPrivate privateArg{};
    privateArg.controller_support_caller = HidLaControllerSupportCaller_System;
    Result rc = setupControllerPrivateArg(
        privateArg,
        HidLaControllerSupportMode_ShowControllerKeyRemappingForSystem,
        sizeof(arg), false);
    // setup initializes individual fields but deliberately preserves caller.
    privateArg.controller_support_caller = HidLaControllerSupportCaller_System;
    if (R_SUCCEEDED(rc))
        rc = runControllerApplet("ControllerRemapping", privateArg, &arg, sizeof(arg));
    return rc;
}

static Result launchUserProfile(AccountUid uid) {
    FriendsLaArg current{};
    current.hdr.type = FriendsLaArgType_ShowMyProfile;
    current.hdr.uid = uid;

    FriendsLaArgV1 legacy{};
    const void* input = &current;
    size_t inputSize = sizeof(current);
    u32 version = 0x10000;
    if (hosversionBefore(9, 0, 0)) {
        legacy.hdr = current.hdr;
        legacy.data = current.data.common;
        input = &legacy;
        inputSize = sizeof(legacy);
        version = 0x1;
    }

    closeMenuAloneApmSession("UserProfile");
    appletRequestToGetForeground();
    g_foregroundAppletActive = true;
    g_pendingForegroundAppletHome = false;
    const daemon::LibraryAppletInput appletInput{input, inputSize};
    const daemon::LibraryAppletRequest request{
        .id = AppletId_LibraryAppletMyPage,
        .name = "UserProfile",
        .version = version,
        .playStartupSound = true,
        .inputs = &appletInput,
        .inputCount = 1,
    };
    const Result rc = daemon::runLibraryApplet(
        request, pumpForegroundAppletMessages,
        consumeForegroundAppletHomeRequest);
    g_foregroundAppletActive = false;
    return rc;
}

static Result launchShop(AccountUid uid) {
    WebCommonConfig cfg{};
    Result rc = webPageCreate(&cfg, "https://bugyo.hac.lp1.eshop.nintendo.net/ashigaru/");
    if (R_FAILED(rc)) return rc;
    if (accountUidIsValid(&uid)) webConfigSetUid(&cfg, uid);
    reinterpret_cast<WebArgHeader*>(cfg.arg.data)->shimKind = WebShimKind_Shop;
    return launchLibraryApplet(AppletId_LibraryAppletShop, "Shop",
                               &cfg.arg, sizeof(cfg.arg), cfg.version);
}

static Result launchWebBrowser(const char* url) {
    const char* target = (url && url[0]) ? url : "https://www.google.com";
    WebWifiConfig cfg{};
    webWifiCreate(&cfg, nullptr, target, Uuid{}, 0);
    return launchLibraryApplet(AppletId_LibraryAppletWifiWebAuth, "WebBrowser",
                               &cfg.arg, sizeof(cfg.arg), 0);
}

static void pushCommandResult(uint64_t requestId, Result result, const char* command) {
    const smi::CommandHeader response{
        smi::kCommandMagic,
        static_cast<uint32_t>(result),
        requestId,
    };
    AppletStorage storage{};
    Result rc = appletCreateStorage(&storage, sizeof(response));
    const bool created = R_SUCCEEDED(rc);
    if (created)
        rc = appletStorageWrite(&storage, 0, &response, sizeof(response));
    if (R_SUCCEEDED(rc)) {
        daemon::menu_la::pushStorage(&storage);
        return;
    }
    if (created)
        appletStorageClose(&storage);
    switchu::FileLog::log(
        "[smi] %s response create FAIL: 0x%X", command, rc);
}

static bool handleMenuCommand() {
    if (!daemon::menu_la::isActive()) return false;

    AppletStorage st;
    if (R_FAILED(daemon::menu_la::popStorage(&st))) return false;

    smi::StorageReader reader(st);
    if (!reader.valid()) return true;

    auto msg = reader.systemMessage();
    const uint64_t requestId = reader.requestId();
    const uint32_t rawMsg = static_cast<uint32_t>(msg);
    constexpr Result kBadInputRc = MAKERESULT(Module_Libnx, LibnxError_BadInput);
    switchu::FileLog::log("[smi] command=%u", rawMsg);

    if (rawMsg == kChrysalisCmdRebootToHekate) {
        switchu::FileLog::logCommit("[smi] RebootToHekate requested");
        if (g_sleepInProgress.load() || g_powerSequenceStarted.exchange(true)) {
            pushNotification(smi::MenuMessage::OperationFailed, 0,
                             MAKERESULT(Module_Libnx, 0x1FD));
            return true;
        }
        cancelViewPolling("reboot-to-hekate");
        closeMenuAloneApmSession("reboot-to-hekate");
        stopAllBtmsysOperations("reboot-to-hekate");
        takeForegroundFromRunningApp("reboot-to-hekate");
        switchu::daemon::presence::stop();
        stopEventManager();
        stopControlCacheWorker();
        stopClockWorker();
        if (!performRebootToHekate()) {
            g_powerSequenceStarted.store(false);
            pushNotification(smi::MenuMessage::OperationFailed, 0,
                             MAKERESULT(Module_Libnx, LibnxError_NotFound));
            startControlCacheWorker();
            startEventManager();
            startClockWorker();
            switchu::daemon::presence::startIfEnabled();
        }
        return true;
    }
    if (rawMsg == kChrysalisCmdLaunchHomebrewWithArgs) {
        ChrysalisHomebrewWithArgsPayload args{};
        if (!reader.tryPop(args)) {
            recordOperationResult(requestId, smi::SystemMessage::LaunchHomebrewNro, kBadInputRc);
            return true;
        }
        daemon::SystemAction action{};
        action.type = daemon::SystemActionType::LaunchHomebrewWithArgs;
        action.requestId = requestId;
        const size_t pathLen = strnlen(args.path, sizeof(args.path));
        const size_t argvLen = strnlen(args.argv, sizeof(args.argv));
        std::snprintf(action.homebrewPath, sizeof(action.homebrewPath), "%.*s",
                      static_cast<int>(pathLen), args.path);
        std::snprintf(action.homebrewArgv, sizeof(action.homebrewArgv), "%.*s",
                      static_cast<int>(argvLen), args.argv);
        action.homebrewFullRam = (args.full_ram != 0);
        action.homebrew39Bit = (args.full_ram == 2) ||
                               (action.homebrewFullRam && pathNeeds39BitAddressSpace(action.homebrewPath));
        Result qrc = g_actionQueue.enqueue(action);
        recordOperationResult(requestId, smi::SystemMessage::LaunchHomebrewNro, qrc);
        switchu::FileLog::log("[smi] queued Chrysalis homebrew path=%s fullRam=%d bit39=%d",
                              action.homebrewPath, action.homebrewFullRam ? 1 : 0, action.homebrew39Bit ? 1 : 0);
        return true;
    }

    if (rawMsg == kChrysalisCmdLaunchShop) {
        smi::UserArgs args{};
        if (!reader.tryPop(args)) {
            recordOperationResult(requestId, static_cast<smi::SystemMessage>(kChrysalisCmdLaunchShop), kBadInputRc);
            return true;
        }
        daemon::SystemAction action{};
        action.type = daemon::SystemActionType::OpenShop;
        action.requestId = requestId;
        std::memcpy(&action.uid, args.user_uid, sizeof(action.uid));
        Result qrc = g_actionQueue.enqueue(action);
        recordOperationResult(requestId, static_cast<smi::SystemMessage>(kChrysalisCmdLaunchShop), qrc);
        switchu::FileLog::log("[smi] queued Chrysalis Nintendo eShop");
        return true;
    }

    if (rawMsg == kChrysalisCmdLaunchWebBrowser) {
        ChrysalisWebBrowserPayload args{};
        if (!reader.tryPop(args)) {
            recordOperationResult(requestId, static_cast<smi::SystemMessage>(kChrysalisCmdLaunchWebBrowser), kBadInputRc);
            return true;
        }
        daemon::SystemAction action{};
        action.type = daemon::SystemActionType::OpenWebBrowser;
        action.requestId = requestId;
        const size_t urlLen = strnlen(args.url, sizeof(args.url));
        if (urlLen > 0) {
            std::snprintf(action.webUrl, sizeof(action.webUrl), "%.*s",
                          static_cast<int>(urlLen), args.url);
        } else {
            std::snprintf(action.webUrl, sizeof(action.webUrl), "%s", "https://www.google.com");
        }
        Result qrc = g_actionQueue.enqueue(action);
        recordOperationResult(requestId, static_cast<smi::SystemMessage>(kChrysalisCmdLaunchWebBrowser), qrc);
        switchu::FileLog::log("[smi] queued Chrysalis WebBrowser url=%s", action.webUrl);
        return true;
    }

    if (rawMsg == kChrysalisCmdStartGamepadPairing || rawMsg == kChrysalisCmdStopGamepadPairing) {
        const bool start = (rawMsg == kChrysalisCmdStartGamepadPairing);
        const Result pairRc = setGamepadPairing(start, /*notifyMenu=*/false, 0);
        switchu::FileLog::log("[smi] Bluetooth gamepad pairing %s rc=0x%X",
                              start ? "start" : "stop", pairRc);
        pushCommandResult(requestId, pairRc,
                          start ? "StartGamepadPairing" : "StopGamepadPairing");
        if (start && R_FAILED(pairRc) && daemon::menu_la::isActive()) {
            pushNotification(smi::MenuMessage::GamepadPairingStatus,
                             static_cast<uint64_t>(pairRc), 2u);
        }
        return true;
    }

    Result result = 0;

    switch (msg) {
    case smi::SystemMessage::LaunchApplication: {
        smi::LaunchAppArgs args{};
        if (!reader.tryPop(args)) {
            recordOperationResult(requestId, msg, kBadInputRc);
            return true;
        }
        if (switchu::pctl_honor::shouldBlockApplicationStart()) {
            switchu::FileLog::log(
                "[smi] launch blocked by pctl play timer tid=0x%016lX", args.title_id);
            g_parentalLockActive.store(true);
            recordOperationResult(requestId, msg, kBadInputRc, args.title_id);
            pushNotification(smi::MenuMessage::ParentalLock, args.title_id, 1);
            return true;
        }
        daemon::SystemAction action{};
        action.type = daemon::SystemActionType::LaunchApplication;
        action.requestId = requestId;
        action.titleId = args.title_id;
        std::memcpy(&action.uid, args.user_uid, sizeof(action.uid));
        result = g_actionQueue.enqueue(action);
        recordOperationResult(requestId, msg, result, args.title_id);
        switchu::FileLog::log("[smi] queued launch 0x%016lX (actions=%zu)", args.title_id, g_actionQueue.size());
        break;
    }

    case smi::SystemMessage::ResumeApplication:
        {
            if (switchu::pctl_honor::shouldBlockApplicationStart()) {
                switchu::FileLog::log("[smi] resume blocked by pctl play timer");
                g_parentalLockActive.store(true);
                recordOperationResult(requestId, msg, kBadInputRc,
                                      daemon::app::suspendedTitleId());
                pushNotification(smi::MenuMessage::ParentalLock, 0, 1);
                return true;
            }
            daemon::SystemAction action{};
            action.type = daemon::SystemActionType::ResumeApplication;
            action.requestId = requestId;
            result = g_actionQueue.enqueue(action);
            recordOperationResult(requestId, msg, result,
                                  daemon::app::suspendedTitleId());
        }
        switchu::FileLog::log("[smi] queued resume (actions=%zu)", g_actionQueue.size());
        break;

    case smi::SystemMessage::ParentalAuthenticate: {
        smi::ParentalAuthArgs args{};
        if (!reader.tryPop(args)) {
            recordOperationResult(requestId, msg, kBadInputRc);
            return true;
        }
        daemon::SystemAction action{};
        action.type = daemon::SystemActionType::ParentalAuthenticate;
        action.requestId = requestId;
        action.parentalAuthMode = args.mode;
        action.titleId = args.title_id;
        std::memcpy(&action.uid, args.user_uid, sizeof(action.uid));
        result = g_actionQueue.enqueue(action);
        recordOperationResult(requestId, msg, result);
        switchu::FileLog::log(
            "[smi] queued parental auth mode=%u tid=0x%016lX (actions=%zu)",
            (unsigned)args.mode, args.title_id, g_actionQueue.size());
        break;
    }

    case smi::SystemMessage::ParentalDismissLock: {
        // Unlock→HOME: allow browsing; launch/resume still gated by pctl.
        g_parentalLockActive.store(false);
        g_lastOperationFailure = {};
        switchu::FileLog::log("[smi] parental dismiss Lock (HOME browse; play still gated)");
        break;
    }

    case smi::SystemMessage::TerminateApplication:
        {
        // Default: RequestExit under a live menu can freeze AM (forwarders and
        // retail). Kick the menu out first; menu-exit handler terminates then
        // soft-returns HOME. Optional fast close keeps HOME resident and uses
        // 1.5-style caller-thread RequestExit.
        const uint64_t terminatingTitleId = daemon::app::suspendedTitleId();
        bool fastClose = false;
        smi::TerminateApplicationArgs termArgs{};
        if (reader.tryPop(termArgs)) {
            fastClose = termArgs.fast_close != 0;
        }
        if (!fastClose) {
            switchu::FileLog::log(
                "[smi] terminate via menu-exit handoff title=0x%016lX",
                terminatingTitleId);
            g_actionQueue.clear();
            g_pendingTerminateAfterMenuExit = true;
            g_pendingTerminateAfterMenuExitTitle = terminatingTitleId;
            g_pendingTerminateAfterMenuExitRequestId = requestId;
            result = daemon::menu_la::requestExit();
            recordOperationResult(requestId, msg, result, terminatingTitleId);
            if (R_FAILED(result)) {
                g_pendingTerminateAfterMenuExit = false;
                g_pendingTerminateAfterMenuExitTitle = 0;
                g_pendingTerminateAfterMenuExitRequestId = 0;
                pushNotification(smi::MenuMessage::OperationFailed,
                                 terminatingTitleId,
                                 static_cast<uint32_t>(result));
            }
            break;
        }
        switchu::FileLog::log(
            "[smi] terminate in place title=0x%016lX fast=1 menu=1 caller-thread",
            terminatingTitleId);
        result = daemon::app::terminateInPlace();
        clearFullRamHomebrewEcs("fast-close");
        restoreNormalPerformance("fast-close");
        switchu::daemon::presence::notifyStateChanged(false);
        recordOperationResult(requestId, msg, result, terminatingTitleId);
        if (R_SUCCEEDED(result)) {
            armCatalogHold(kCatalogHoldAfterAppExitNs);
            pushNotification(smi::MenuMessage::ApplicationExited);
        } else {
            pushNotification(smi::MenuMessage::OperationFailed,
                             terminatingTitleId,
                             static_cast<uint32_t>(result));
        }
        }
        break;

    case smi::SystemMessage::LaunchAlbum:
        {
            daemon::SystemAction action{};
            action.type = daemon::SystemActionType::OpenAlbum;
            action.requestId = requestId;
            result = g_actionQueue.enqueue(action);
            recordOperationResult(requestId, msg, result);
        }
        switchu::FileLog::log("[smi] queued album launch (actions=%zu)", g_actionQueue.size());
        break;

    case smi::SystemMessage::LaunchNativeAlbum:
        {
            daemon::SystemAction action{};
            action.type = daemon::SystemActionType::OpenNativeAlbum;
            action.requestId = requestId;
            result = g_actionQueue.enqueue(action);
            recordOperationResult(requestId, msg, result);
        }
        switchu::FileLog::log("[smi] queued Nintendo Album launch (actions=%zu)", g_actionQueue.size());
        break;

    case smi::SystemMessage::LaunchMiiEditor:
        {
            daemon::SystemAction action{};
            action.type = daemon::SystemActionType::OpenMiiEditor;
            action.requestId = requestId;
            result = g_actionQueue.enqueue(action);
            recordOperationResult(requestId, msg, result);
        }
        switchu::FileLog::log("[smi] queued Mii Editor launch (actions=%zu)", g_actionQueue.size());
        break;

    case smi::SystemMessage::LaunchNetConnect:
        {
            daemon::SystemAction action{};
            action.type = daemon::SystemActionType::OpenNetConnect;
            action.requestId = requestId;
            result = g_actionQueue.enqueue(action);
            recordOperationResult(requestId, msg, result);
        }
        switchu::FileLog::log("[smi] queued NetConnect launch (actions=%zu)", g_actionQueue.size());
        break;

    case smi::SystemMessage::LaunchUserPage: {
        smi::UserArgs args{};
        if (!reader.tryPop(args)) {
            recordOperationResult(requestId, msg, kBadInputRc);
            return true;
        }
        daemon::SystemAction action{};
        action.type = daemon::SystemActionType::OpenUserPage;
        action.requestId = requestId;
        std::memcpy(&action.uid, args.user_uid, sizeof(action.uid));
        result = g_actionQueue.enqueue(action);
        recordOperationResult(requestId, msg, result);
        switchu::FileLog::log("[smi] queued User Page launch (actions=%zu)", g_actionQueue.size());
        break;
    }

    case smi::SystemMessage::LaunchUserCreator:
        {
            daemon::SystemAction action{};
            action.type = daemon::SystemActionType::OpenUserCreator;
            action.requestId = requestId;
            result = g_actionQueue.enqueue(action);
            recordOperationResult(requestId, msg, result);
        }
        switchu::FileLog::log("[smi] queued user creator launch (actions=%zu)",
                              g_actionQueue.size());
        break;

    case smi::SystemMessage::LaunchControllers:
        {
            daemon::SystemAction action{};
            action.type = daemon::SystemActionType::OpenControllers;
            action.requestId = requestId;
            result = g_actionQueue.enqueue(action);
            recordOperationResult(requestId, msg, result);
        }
        switchu::FileLog::log("[smi] queued Controller launch (actions=%zu)", g_actionQueue.size());
        break;

    case smi::SystemMessage::LaunchControllerRemapping:
        {
            daemon::SystemAction action{};
            action.type = daemon::SystemActionType::OpenControllerRemapping;
            action.requestId = requestId;
            result = g_actionQueue.enqueue(action);
            recordOperationResult(requestId, msg, result);
        }
        switchu::FileLog::log("[smi] queued controller remapping (actions=%zu)",
                              g_actionQueue.size());
        break;

    case smi::SystemMessage::LaunchHomebrewNro: {
        smi::LaunchHomebrewArgs args{};
        if (!reader.tryPop(args)) {
            recordOperationResult(requestId, msg, kBadInputRc);
            return true;
        }
        daemon::SystemAction action{};
        action.type = daemon::SystemActionType::LaunchHomebrewNro;
        action.requestId = requestId;
        const size_t pathLen = strnlen(args.path, sizeof(args.path));
        std::snprintf(action.homebrewPath, sizeof(action.homebrewPath), "%.*s",
                      static_cast<int>(pathLen), args.path);
        result = g_actionQueue.enqueue(action);
        recordOperationResult(requestId, msg, result);
        switchu::FileLog::log("[smi] queued homebrew NRO path=%s (actions=%zu)",
                              action.homebrewPath, g_actionQueue.size());
        break;
    }

    case smi::SystemMessage::LaunchHomebrewFullRam: {
        smi::LaunchAppArgs args{};
        if (!reader.tryPop(args)) {
            recordOperationResult(requestId, msg, kBadInputRc);
            return true;
        }
        daemon::SystemAction action{};
        action.type = daemon::SystemActionType::LaunchHomebrewFullRam;
        action.requestId = requestId;
        action.titleId = args.title_id;
        std::memcpy(&action.uid, args.user_uid, sizeof(action.uid));
        result = g_actionQueue.enqueue(action);
        recordOperationResult(requestId, msg, result, action.titleId);
        switchu::FileLog::log("[smi] queued Full-RAM homebrew donor=0x%016lX (actions=%zu)",
                              action.titleId, g_actionQueue.size());
        break;
    }

    case smi::SystemMessage::EnterSleep:
        startPowerSequence("smi-sleep", smi::SystemMessage::EnterSleep);
        break;

    case smi::SystemMessage::Shutdown:
        startPowerSequence("smi-shutdown", smi::SystemMessage::Shutdown);
        break;

    case smi::SystemMessage::Reboot:
        startPowerSequence("smi-reboot", smi::SystemMessage::Reboot);
        break;

    case smi::SystemMessage::RequestForeground:
        appletRequestToGetForeground();
        break;

    case smi::SystemMessage::GetAppList: {
        break;
    }

    case smi::SystemMessage::GetSystemStatus: {
        auto status = buildSystemStatus();
        smi::StorageWriter writer((Result)0, requestId);
        writer.push(status);
        AppletStorage respSt;
        Result respRc = writer.createStorage(respSt);
        if (R_SUCCEEDED(respRc))
            daemon::menu_la::pushStorage(&respSt);
        else
            switchu::FileLog::log("[smi] GetSystemStatus response create FAIL: 0x%X", respRc);
        return true;
    }

    case smi::SystemMessage::SetManualDateTime: {
        smi::ManualDateTimeArgs args{};
        if (!reader.tryPop(args)) {
            pushCommandResult(requestId, kBadInputRc, "SetManualDateTime");
            return true;
        }
        result = setManualDateTime(args);
        pushCommandResult(requestId, result, "SetManualDateTime");
        return true;
    }

    case smi::SystemMessage::SetPosixNetworkTime: {
        smi::PosixTimeArgs args{};
        if (!reader.tryPop(args)) {
            pushCommandResult(requestId, kBadInputRc, "SetPosixNetworkTime");
            return true;
        }
        switchu::FileLog::log(
            "[settings-time] daemon SetPosixNetworkTime queued posix=%llu",
            (unsigned long long)args.posix_utc);
        requestClockApply(args.posix_utc);
        pushCommandResult(requestId, 0, "SetPosixNetworkTime");
        return true;
    }

    case smi::SystemMessage::SetInternetTimeSync: {
        smi::InternetTimeSyncArgs args{};
        if (!reader.tryPop(args)) {
            pushCommandResult(requestId, kBadInputRc, "SetInternetTimeSync");
            return true;
        }
        result = setInternetTimeSync(args.enabled != 0);
        pushCommandResult(requestId, result, "SetInternetTimeSync");
        return true;
    }

    case smi::SystemMessage::StartAudioDiscovery:
    case smi::SystemMessage::StopAudioDiscovery: {
        const bool start = msg == smi::SystemMessage::StartAudioDiscovery;
        result = setAudioDeviceDiscovery(start);
        switchu::FileLog::log("[smi] Bluetooth audio search %s rc=0x%X",
                              start ? "start" : "stop", result);
        pushCommandResult(requestId, result,
                          start ? "StartAudioDiscovery" : "StopAudioDiscovery");
        return true;
    }

    case smi::SystemMessage::SetLockScreen: {
        smi::LockScreenArgs args{};
        if (!reader.tryPop(args)) {
            pushCommandResult(requestId, kBadInputRc, "SetLockScreen");
            return true;
        }
        g_lockScreenEnabled.store(args.enabled != 0);
        const uint8_t pb = args.power_button > 2 ? 0 : args.power_button;
        g_powerButtonAction.store(pb);
        switchu::FileLog::log("[smi] lock screen %s power_button=%u",
                              args.enabled ? "enabled" : "disabled",
                              (unsigned)pb);
        pushCommandResult(requestId, 0, "SetLockScreen");
        g_bootLockScreenSeen = true;
        g_menuLockScreenSeenThisSession = true;
        return true;
    }

    case smi::SystemMessage::SetBrightness: {
        smi::BrightnessArgs args{};
        if (!reader.tryPop(args)) {
            pushCommandResult(requestId, kBadInputRc, "SetBrightness");
            return true;
        }
        // Check IEEE-754 exponent bits directly so -ffast-math (-ffinite-math-only)
        // cannot elide the NaN/Inf guard.
        uint32_t brightBits = 0;
        std::memcpy(&brightBits, &args.brightness, sizeof(brightBits));
        if ((brightBits & 0x7F800000u) == 0x7F800000u) {
            pushCommandResult(requestId, kBadInputRc, "SetBrightness");
            return true;
        }
        Result rc = lblInitialize();
        const bool lblOk = R_SUCCEEDED(rc);
        if (lblOk) {
            const float v = args.brightness < 0.05f ? 0.05f
                : (args.brightness > 1.f ? 1.f : args.brightness);
            lblDisableAutoBrightnessControl();
            rc = lblSetCurrentBrightnessSetting(v);
            if (R_SUCCEEDED(rc))
                rc = lblApplyCurrentBrightnessSettingToBacklight();
            if (R_SUCCEEDED(rc))
                lblSaveCurrentSetting();
            lblExit();
        }
        switchu::FileLog::log("[smi] SetBrightness %.3f lbl=%d rc=0x%X",
                              args.brightness, lblOk ? 1 : 0, rc);
        pushCommandResult(requestId, rc, "SetBrightness");
        return true;
    }

    case smi::SystemMessage::MenuReady:
        switchu::FileLog::log("[smi] menu ready");
        clearBootStrikes();
        g_menuReadyThisSession = true;
        g_menuReadyTick = armGetSystemTick();
        g_menuGfxRelaunchTries = 0;
        g_menuGfxRelaunchAtTick = 0;
        g_menuGfxRelaunchPending = false;
        g_menuGfxAwaitingReady = false;
        g_menuGfxReadyDeadlineTick = 0;
        clearLastGfxFailMarker();
        g_lastOperationFailure = {};
        if (g_sdCardRemoved.load(std::memory_order_acquire) && !g_sdCardEjectedNotified) {
            g_sdCardEjectedNotified = pushNotification(smi::MenuMessage::SdCardEjected);
        }
        refreshPctlPlayTimerEnabled();
        shortenCatalogHold(kCatalogHoldAfterMenuReadyNs);
        restoreNormalPerformance("menu-ready");
        switchu::daemon::presence::notifyStateChanged(true);
        break;

    case smi::SystemMessage::MenuClosing:
        switchu::FileLog::log("[smi] menu closing");
        break;

    }
    return true;
}

static Result launchMenuWithRetry(smi::MenuStartMode mode,
                                  const char* source,
                                  uint64_t catalogHoldNs = 0,
                                  uint8_t lockWakeKind = 0) {
    if (mode == smi::MenuStartMode::LockScreen)
        g_nextStatusLockWake.store(lockWakeKind != 0 ? lockWakeKind : 1);
    const auto status = buildSystemStatus();
    if (catalogHoldNs > 0)
        armCatalogHold(catalogHoldNs);
    g_menuReadyThisSession = false;
    noteMenuLaunch(source);
    const Result rc = daemon::menu_la::launch(mode, status);
    if (R_FAILED(rc)) {
        switchu::FileLog::log(
            "[menu] %s launch mode=%u FAIL: 0x%X — arming retry",
            source ? source : "?", static_cast<unsigned>(mode), rc);
        g_pendingHomeMenuLaunch = true;
        g_pendingHomeMenuMode = mode;
        g_pendingHomeMenuSource = source ? source : "menu-retry";
        g_pendingHomeMenuStartedAt = armGetSystemTick();
        g_pendingHomeMenuRetryAt = armGetSystemTick() + armNsToTicks(kHomeMenuRetryNs);
        g_pendingHomeMenuLockWake = lockWakeKind;
        g_pendingHomeNeedFreshFg = false;
    }
    return rc;
}

static Result relaunchMenuAfterApplet(const char* appletName) {
    // If sleep/wake (e.g. Lock Screen) armed a pending HOME launch while the
    // library applet was open, preserve that mode & lock_wake instead of
    // clobbering it with an unlocked AppletReturn menu.
    if (g_pendingHomeMenuLaunch) {
        g_pendingHomeMenuStartedAt = armGetSystemTick();
        g_pendingHomeMenuRetryAt = 0;
        switchu::FileLog::log(
            "[action] %s deferring menu restore to pending HOME launch (mode=%u lock_wake=%u)",
            appletName ? appletName : "applet-return",
            static_cast<unsigned>(g_pendingHomeMenuMode),
            static_cast<unsigned>(g_pendingHomeMenuLockWake));
        ueventSignal(&g_mainWakeEvent);
        return 0;
    }
    const Result rc = launchMenuWithRetry(
        smi::MenuStartMode::AppletReturn,
        appletName ? appletName : "applet-return",
        kCatalogHoldAfterMenuLaunchNs);
    switchu::FileLog::log(
        "[action] %s menu restore rc=0x%X module=%u desc=%u running=%d suspended=0x%016lX",
        appletName ? appletName : "applet-return", rc, R_MODULE(rc), R_DESCRIPTION(rc),
        daemon::app::isRunning() ? 1 : 0, daemon::app::suspendedTitleId());
    return rc;
}

static Result runPctlAuthApplet(bool validateOnly) {
    PctlAuthArg arg{};
    arg.unk_x0 = 0;
    arg.type = PctlAuthType_Show;
    arg.arg0 = validateOnly ? 1 : 0;
    const u32 version = hosversionAtLeast(4, 0, 0) ? 0x2 : 0x1;
    constexpr Result kAppletCanceled = 0x690;
    Result authReply = kAppletCanceled;
    std::size_t transferSize = 0;

    closeMenuAloneApmSession("ParentalAuth");
    const Result fgPreRc = appletRequestToGetForeground();
    switchu::FileLog::log(
        "[action] parental auth RequestToGetForeground (pre) rc=0x%X", fgPreRc);

    g_foregroundAppletActive = true;
    g_pendingForegroundAppletHome = false;
    const daemon::LibraryAppletInput input{&arg, sizeof(arg)};
    const daemon::LibraryAppletRequest request{
        .id = AppletId_LibraryAppletAuth,
        .name = "ParentalAuth",
        .version = version,
        .pushCommonArgs = true,
        .playStartupSound = false,
        .inputs = &input,
        .inputCount = 1,
        .output = &authReply,
        .outputSize = sizeof(authReply),
        .outputTransferSize = &transferSize,
    };
    // pctlauth needs the privileged session free — no held pctl handle here.
    Result rc = daemon::runLibraryApplet(
        request, pumpForegroundAppletMessages,
        consumeForegroundAppletHomeRequest);
    g_foregroundAppletActive = false;
    while (handleAppletMessages()) {}

    if (R_SUCCEEDED(rc)) {
        rc = (transferSize == sizeof(authReply)) ? authReply : kAppletCanceled;
    }
    return rc;
}

static Result runUserCreatorApplet() {
    // pselShowUserCreator() first calls accountIsUserRegistrationRequestPermitted(),
    // which acc denies us and turns into 0x6159; drive LibraryAppletPlayerSelect
    // directly through our non-blocking runner so sleep/power/HOME stay responsive.
    PselUiSettings ui{};
    Result rc = pselUiCreate(&ui, PselUiMode_UserCreator);
    if (R_FAILED(rc))
        return rc;

    u32 version = 0x1;
    std::size_t inSize = sizeof(PselUiSettingsV1);
    if (hosversionAtLeast(6, 0, 0)) {
        version = 0x20000;
        inSize = sizeof(PselUiSettings);
    } else if (hosversionAtLeast(2, 0, 0)) {
        version = 0x10000;
        inSize = sizeof(PselUiSettings);
    }

    PselUiReturnArg retArg{};
    std::size_t transferSize = 0;

    closeMenuAloneApmSession("UserCreator");
    appletRequestToGetForeground();
    g_foregroundAppletActive = true;
    g_pendingForegroundAppletHome = false;
    const daemon::LibraryAppletInput input{&ui, inSize};
    const daemon::LibraryAppletRequest request{
        .id = AppletId_LibraryAppletPlayerSelect,
        .name = "UserCreator",
        .version = version,
        .pushCommonArgs = true,
        .playStartupSound = false,
        .inputs = &input,
        .inputCount = 1,
        .output = &retArg,
        .outputSize = sizeof(retArg),
        .outputTransferSize = &transferSize,
    };
    rc = daemon::runLibraryApplet(
        request, pumpForegroundAppletMessages,
        consumeForegroundAppletHomeRequest);
    g_foregroundAppletActive = false;
    while (handleAppletMessages()) {}

    if (R_SUCCEEDED(rc) && transferSize >= sizeof(retArg.res))
        rc = retArg.res;
    if (rc == MAKERESULT(124, 1)) // nn::account::ResultCancelledByUser
        rc = 0;
    return rc;
}

static bool handleAction(daemon::SystemAction& action) {
    if (daemon::menu_la::hasHolder() || g_foregroundAppletActive)
        return false;

    switchu::FileLog::log("[action] handling type=%u", (u32)action.type);
    switch (action.type) {
        case daemon::SystemActionType::LaunchApplication: {
            if (switchu::pctl_honor::shouldBlockApplicationStart()) {
                switchu::FileLog::log(
                    "[action] launch blocked by pctl tid=0x%016lX", action.titleId);
                g_parentalLockActive.store(true);
                recordOperationResult(action.requestId, smi::SystemMessage::LaunchApplication,
                                      MAKERESULT(Module_Libnx, LibnxError_BadInput),
                                      action.titleId);
                launchMenuWithRetry(smi::MenuStartMode::LockScreen, "pctl-launch-block", 0, 1);
                return true;
            }
            closeMenuAloneApmSession("launch-app");
            // Terminate any existing running app BEFORE clearing Full-RAM chainloader
            // state so a suspended Full-RAM homebrew sees hbl_chained.txt and exits cleanly.
            if (daemon::app::isRunning()) {
                const Result termRc = daemon::app::terminate();
                if (R_FAILED(termRc)) {
                    switchu::FileLog::log("[action] pre-launch terminate FAIL: 0x%X", termRc);
                    recordOperationResult(action.requestId, smi::SystemMessage::LaunchApplication,
                                          termRc, action.titleId);
                    launchMenuWithRetry(smi::MenuStartMode::MainMenu, "launch-term-fail");
                    return true;
                }
            }
            clearFullRamHomebrewEcs("launch-app");
            Result rc = daemon::app::launch(action.titleId, action.uid);
            recordOperationResult(action.requestId, smi::SystemMessage::LaunchApplication,
                                  rc, action.titleId);
            if (R_FAILED(rc)) {
                switchu::FileLog::log("[action] launch 0x%016lX FAIL: 0x%X", action.titleId, rc);
                launchMenuWithRetry(smi::MenuStartMode::MainMenu, "launch-fail");
            } else {
                g_systemHasForeground = false;
                maybeStartPlayTimer("action");
                switchu::daemon::presence::notifyStateChanged(true);
            }
            return true;
        }

        case daemon::SystemActionType::ResumeApplication: {
            if (switchu::pctl_honor::shouldBlockApplicationStart()) {
                switchu::FileLog::log("[action] resume blocked by pctl");
                g_parentalLockActive.store(true);
                recordOperationResult(action.requestId, smi::SystemMessage::ResumeApplication,
                                      MAKERESULT(Module_Libnx, LibnxError_BadInput),
                                      daemon::app::suspendedTitleId());
                launchMenuWithRetry(smi::MenuStartMode::LockScreen, "pctl-resume-block", 0, 1);
                return true;
            }
            closeMenuAloneApmSession("resume-app");
            switchu::FileLog::log("[action] resume: calling app::resume()");
            Result rc = daemon::app::resume();
            switchu::FileLog::log("[action] resume: app::resume() -> 0x%X", rc);
            recordOperationResult(action.requestId, smi::SystemMessage::ResumeApplication,
                                  rc, daemon::app::suspendedTitleId());
            if (R_FAILED(rc)) {
                switchu::FileLog::log("[action] resume FAIL: 0x%X", rc);
                launchMenuWithRetry(smi::MenuStartMode::MainMenu, "resume-fail");
            } else {
                g_systemHasForeground = false;
                resumeTicoPlaytimeTracking("resume-app");
                maybeStartPlayTimer("action");
                switchu::daemon::presence::notifyStateChanged(true);
            }
            return true;
        }

        case daemon::SystemActionType::ParentalAuthenticate: {
            const auto mode = static_cast<smi::ParentalAuthMode>(action.parentalAuthMode);
            switchu::FileLog::log("[action] parental auth (pctlauth) mode=%u tid=0x%016lX",
                                  (unsigned)action.parentalAuthMode, action.titleId);
            const Result rc = runPctlAuthApplet(false);
            switchu::FileLog::log("[action] pctlauthShow rc=0x%X", rc);
            // If wake-lock armed a pending HOME launch while PIN screen was up, defer to it.
            if (g_pendingHomeMenuLaunch) {
                g_pendingHomeMenuStartedAt = armGetSystemTick();
                g_pendingHomeMenuRetryAt = 0;
                ueventSignal(&g_mainWakeEvent);
                return true;
            }
            // 0x690 = library applet canceled (user backed out of PIN). Not a hard failure.
            constexpr Result kAppletCanceled = 0x690;
            if (rc == kAppletCanceled) {
                switchu::FileLog::log(
                    "[action] parental auth canceled — HOME usable, play still gated");
                recordOperationResult(action.requestId, smi::SystemMessage::ParentalAuthenticate, 0);
                g_lastOperationFailure = {};
                g_parentalLockActive.store(true);
                launchMenuWithRetry(smi::MenuStartMode::MainMenu, "pctl-canceled");
                return true;
            }
            recordOperationResult(action.requestId, smi::SystemMessage::ParentalAuthenticate, rc);

            const auto pctlState = switchu::pctl_honor::queryPlayTimerState();
            if (pctlState.ok)
                g_pctlPlayTimerEnabled = pctlState.enabled;
            const bool unlocked = R_SUCCEEDED(rc)
                && (!pctlState.ok || pctlState.temporaryUnlocked || !pctlState.restricted);

            if (!unlocked) {
                g_parentalLockActive.store(true);
                launchMenuWithRetry(smi::MenuStartMode::LockScreen, "pctl-still-locked", 0, 1);
                return true;
            }

            g_parentalLockActive.store(false);
            if (mode == smi::ParentalAuthMode::Launch && action.titleId != 0) {
                closeMenuAloneApmSession("pctl-launch");
                // Intended title (e.g. PlayGuard) — not whatever was suspended.
                if (daemon::app::isRunning()
                    && daemon::app::suspendedTitleId() != action.titleId) {
                    const Result termRc = daemon::app::terminate();
                    switchu::FileLog::log(
                        "[action] parental auth terminate other before launch rc=0x%X", termRc);
                }
                clearFullRamHomebrewEcs("pctl-launch");
                Result launchRc = daemon::app::launch(action.titleId, action.uid);
                switchu::FileLog::log("[action] parental auth → launch 0x%016lX rc=0x%X",
                                      action.titleId, launchRc);
                if (R_SUCCEEDED(launchRc)) {
                    g_systemHasForeground = false;
                    maybeStartPlayTimer("pctl-launch");
                    switchu::daemon::presence::notifyStateChanged(true);
                    return true;
                }
            } else if (mode == smi::ParentalAuthMode::Resume && daemon::app::isRunning()) {
                closeMenuAloneApmSession("pctl-resume");
                Result resumeRc = daemon::app::resume();
                switchu::FileLog::log("[action] parental auth → resume rc=0x%X", resumeRc);
                if (R_SUCCEEDED(resumeRc)) {
                    g_systemHasForeground = false;
                    resumeTicoPlaytimeTracking("pctl-resume");
                    maybeStartPlayTimer("pctl-resume");
                    switchu::daemon::presence::notifyStateChanged(true);
                    return true;
                }
            }
            launchMenuWithRetry(smi::MenuStartMode::MainMenu, "pctl-done");
            return true;
        }

        case daemon::SystemActionType::LaunchHomebrewNro: {
            const char* nroPath = action.homebrewPath[0]
                ? action.homebrewPath
                : kChrysalisManagerNro;
            switchu::FileLog::log("[action] homebrew NRO path=%s", nroPath);

            Result rc = daemon::unregisterExternalContent(smi::kHomebrewLoaderProgramId);
            switchu::FileLog::log("[action] homebrew clear prior ECS rc=0x%X", rc);
            rc = daemon::registerExternalContent(smi::kHomebrewLoaderProgramId,
                                                 resolveLoaderExefsPath(false));
            if (R_FAILED(rc)) {
                switchu::FileLog::log("[action] homebrew ECS register FAIL: 0x%X", rc);
                recordOperationResult(action.requestId,
                                      smi::SystemMessage::LaunchHomebrewNro, rc);
                relaunchMenuAfterApplet("Homebrew");
                return true;
            }

            smi::HomebrewTargetInput target{};
            target.magic = smi::HomebrewTargetInput::Magic;
            target.target_once = 1;
            std::snprintf(target.nro_path, sizeof(target.nro_path), "%s", nroPath);
            std::snprintf(target.nro_argv, sizeof(target.nro_argv), "%s", nroPath);
            std::snprintf(target.menu_caption, sizeof(target.menu_caption), "%s",
                          "Chrysalis");

            rc = launchLibraryApplet(AppletId_LibraryAppletDataErase,
                                     "HomebrewLoader",
                                     &target,
                                     sizeof(target),
                                     0x1);
            switchu::FileLog::log("[action] homebrew loader finished rc=0x%X", rc);
            daemon::unregisterExternalContent(smi::kHomebrewLoaderProgramId);
            recordOperationResult(action.requestId,
                                  smi::SystemMessage::LaunchHomebrewNro, rc);
            relaunchMenuAfterApplet("Homebrew");
            return true;
        }

        case daemon::SystemActionType::LaunchHomebrewFullRam: {
            if (switchu::pctl_honor::shouldBlockApplicationStart()) {
                switchu::FileLog::log("[homebrew-fullram] launch blocked by pctl");
                g_parentalLockActive.store(true);
                recordOperationResult(action.requestId,
                                      smi::SystemMessage::LaunchHomebrewFullRam,
                                      MAKERESULT(Module_Libnx, LibnxError_BadInput), 0);
                launchMenuWithRetry(smi::MenuStartMode::LockScreen, "pctl-fullram-block", 0, 1);
                return true;
            }
            const uint64_t donor = action.titleId ? action.titleId : findFullRamDonorTitleId();
            if (donor == 0) {
                recordOperationResult(action.requestId,
                                      smi::SystemMessage::LaunchHomebrewFullRam,
                                      MAKERESULT(Module_Libnx, LibnxError_BadInput), 0);
                launchMenuWithRetry(smi::MenuStartMode::AppletReturn, "fullram-no-donor");
                return true;
            }
            closeMenuAloneApmSession("homebrew-fullram");
            // Terminate any existing running app FIRST while old hbl_chained.txt is
            // still intact so exiting Full-RAM homebrew exits cleanly instead of
            // falling through chainloader step 3.
            if (daemon::app::isRunning()) {
                const Result termRc = daemon::app::terminate();
                if (R_FAILED(termRc)) {
                    switchu::FileLog::log("[homebrew-fullram] pre-launch terminate FAIL: 0x%X", termRc);
                    recordOperationResult(action.requestId,
                                          smi::SystemMessage::LaunchHomebrewFullRam, termRc, donor);
                    launchMenuWithRetry(smi::MenuStartMode::AppletReturn, "fullram-term-fail");
                    return true;
                }
            }
            clearFullRamHomebrewEcs("re-launch");
            Result rc = daemon::unregisterExternalContent(donor);
            switchu::FileLog::log("[homebrew-fullram] clear prior ECS donor=0x%016lX rc=0x%X",
                                  donor, rc);
            rc = daemon::registerExternalContent(donor, resolveLoaderExefsPath(true));
            if (R_FAILED(rc)) {
                switchu::FileLog::log("[homebrew-fullram] ECS register FAIL donor=0x%016lX rc=0x%X",
                                      donor, rc);
                recordOperationResult(action.requestId,
                                      smi::SystemMessage::LaunchHomebrewFullRam, rc, donor);
                launchMenuWithRetry(smi::MenuStartMode::AppletReturn, "fullram-ecs-fail");
                return true;
            }
            g_fullRamHomebrewDonorId = donor;
            g_fullRamLaunchStartTick = armGetSystemTick();
            switchu::daemon::presence::detail::g_activeDonorTid.store(donor, std::memory_order_release);
            rc = daemon::app::launch(donor, action.uid, /*touchNsRecord=*/false);
            recordOperationResult(action.requestId,
                                  smi::SystemMessage::LaunchHomebrewFullRam, rc, donor);
            if (R_FAILED(rc)) {
                g_failedDonorTids.insert(donor);
                switchu::FileLog::log("[homebrew-fullram] launch FAIL donor=0x%016lX rc=0x%X (blacklisted)",
                                      donor, rc);
                clearFullRamHomebrewEcs("launch-fail");
                launchMenuWithRetry(smi::MenuStartMode::AppletReturn, "fullram-launch-fail");
            } else {
                g_systemHasForeground = false;
                maybeStartPlayTimer("homebrew-fullram");
                switchu::daemon::presence::notifyStateChanged(true);
            }
            return true;
        }

        case daemon::SystemActionType::LaunchHomebrewWithArgs: {
            const char* nroPath = action.homebrewPath[0] ? action.homebrewPath : kChrysalisManagerNro;
            const char* nroArgv = action.homebrewArgv[0] ? action.homebrewArgv : nroPath;
            switchu::FileLog::log("[action] Chrysalis homebrewWithArgs path=%s fullRam=%d",
                                  nroPath, action.homebrewFullRam ? 1 : 0);

            if (action.homebrewFullRam) {
                if (switchu::pctl_honor::shouldBlockApplicationStart()) {
                    switchu::FileLog::log("[action] Full-RAM homebrewWithArgs blocked by pctl");
                    g_parentalLockActive.store(true);
                    recordOperationResult(action.requestId,
                                          smi::SystemMessage::LaunchHomebrewFullRam,
                                          MAKERESULT(Module_Libnx, LibnxError_BadInput), 0);
                    launchMenuWithRetry(smi::MenuStartMode::LockScreen, "pctl-fullram-args-block", 0, 1);
                    return true;
                }
                const uint64_t donor = findFullRamDonorTitleId();
                const bool isDirectHbmenu =
                    (std::strcmp(nroPath, "sdmc:/hbmenu.nro") == 0 ||
                     std::strcmp(nroPath, "/hbmenu.nro") == 0 ||
                     std::strcmp(nroPath, "hbmenu") == 0);
                if (donor != 0) {
                    closeMenuAloneApmSession("chrysalis-hb-args");
                    // Terminate existing running app BEFORE clearing hbl_chained.txt or
                    // staging new hbl_next.txt so the exiting Full-RAM app cannot consume
                    // and delete the new hbl_next.txt in its dying PID!
                    bool preTermOk = true;
                    if (daemon::app::isRunning()) {
                        const Result termRc = daemon::app::terminate();
                        if (R_FAILED(termRc)) {
                            switchu::FileLog::log(
                                "[action] Full-RAM pre-launch terminate FAIL: 0x%X", termRc);
                            recordOperationResult(action.requestId,
                                                  smi::SystemMessage::LaunchHomebrewFullRam,
                                                  termRc, donor);
                            preTermOk = false;
                        }
                    }
                    if (!preTermOk) {
                        relaunchMenuAfterApplet("HomebrewTermFail");
                        return true;
                    }
                    clearFullRamHomebrewEcs("chrysalis-hb-args");
                    bool staged = true;
                    if (!isDirectHbmenu) {
                        staged = stageChainloaderForFullRam(nroPath, nroArgv);
                    }
                    if (staged) {
                        daemon::unregisterExternalContent(donor);
                        const char* loaderPath = resolveLoaderExefsPath(true, action.homebrew39Bit);
                        Result rc = daemon::registerExternalContent(donor, loaderPath);
                        if (R_SUCCEEDED(rc)) {
                            g_fullRamHomebrewDonorId = donor;
                            g_fullRamLaunchStartTick = armGetSystemTick();
                            switchu::daemon::presence::detail::g_activeDonorTid.store(donor, std::memory_order_release);
                            AccountUid uid = resolveDefaultLaunchUid();
                            switchu::FileLog::log("[action] Full-RAM launch donor=0x%016lX loader=%s directHb=%d uidValid=%d",
                                                  donor, loaderPath, isDirectHbmenu ? 1 : 0, accountUidIsValid(&uid) ? 1 : 0);
                            rc = daemon::app::launch(donor, uid, /*touchNsRecord=*/false);
                            if (R_SUCCEEDED(rc)) {
                                g_systemHasForeground = false;
                                beginTicoPlaytimeTracking();
                                recordOperationResult(action.requestId,
                                                      smi::SystemMessage::LaunchHomebrewFullRam, rc, donor);
                                maybeStartPlayTimer("chrysalis-hb-args");
                                switchu::daemon::presence::notifyStateChanged(true);
                                return true;
                            }
                            g_failedDonorTids.insert(donor);
                            clearFullRamHomebrewEcs("chrysalis-hb-args-fail");
                        } else {
                            // Also removes stale active_fullram.txt and restores chainloader state.
                            clearFullRamHomebrewEcs("ecs-reg-fail");
                        }
                        switchu::FileLog::log("[action] Full-RAM donor launch failed (donor=0x%016lX rc=0x%X)",
                                              donor, rc);
                    }
                } else {
                    switchu::FileLog::log("[action] Full-RAM launch skipped: no launchable donor title found");
                }
                if (action.homebrew39Bit) {
                    // Apps requiring 39-bit Full-RAM (e.g. Chromium NX) cannot run in Applet uLoader
                    // and would crash uLoader with OOM (0x95B). Return cleanly to Chrysalis instead.
                    recordOperationResult(action.requestId, smi::SystemMessage::LaunchHomebrewFullRam,
                                          MAKERESULT(Module_Libnx, LibnxError_OutOfMemory));
                    relaunchMenuAfterApplet("Homebrew39Fail");
                    return true;
                }
            }

            // Fallback: Applet uLoader (DataErase ECS) with full nro_argv support!
            daemon::unregisterExternalContent(smi::kHomebrewLoaderProgramId);
            Result rc = daemon::registerExternalContent(smi::kHomebrewLoaderProgramId,
                                                        resolveLoaderExefsPath(false));
            if (R_FAILED(rc)) {
                recordOperationResult(action.requestId, smi::SystemMessage::LaunchHomebrewNro, rc);
                relaunchMenuAfterApplet("HomebrewArgs");
                return true;
            }
            smi::HomebrewTargetInput target{};
            target.magic = smi::HomebrewTargetInput::Magic;
            target.target_once = 1;
            std::snprintf(target.nro_path, sizeof(target.nro_path), "%s", nroPath);
            std::snprintf(target.nro_argv, sizeof(target.nro_argv), "%s", nroArgv);
            std::snprintf(target.menu_caption, sizeof(target.menu_caption), "%s", "Chrysalis");
            rc = launchLibraryApplet(AppletId_LibraryAppletDataErase,
                                     "HomebrewLoader", &target, sizeof(target), 0x1);
            daemon::unregisterExternalContent(smi::kHomebrewLoaderProgramId);
            recordOperationResult(action.requestId, smi::SystemMessage::LaunchHomebrewNro, rc);
            relaunchMenuAfterApplet("HomebrewArgs");
            return true;
        }

        case daemon::SystemActionType::OpenAlbum:
        case daemon::SystemActionType::OpenNativeAlbum: {
            const bool native = action.type == daemon::SystemActionType::OpenNativeAlbum;
            const auto message = native ? smi::SystemMessage::LaunchNativeAlbum
                                        : smi::SystemMessage::LaunchAlbum;
            Result rc = 0;
            if (native) {
                rc = holdNativeAlbumOverrideKey();
                if (R_FAILED(rc)) {
                    recordOperationResult(action.requestId, message, rc);
                    relaunchMenuAfterApplet("Nintendo Album");
                    return true;
                }
            }
            const u8 albumArg = AlbumLaArg_ShowAllAlbumFilesForHomeMenu;
            rc = launchLibraryApplet(AppletId_LibraryAppletPhotoViewer,
                                     native ? "NintendoAlbum" : "Album",
                                     &albumArg,
                                     sizeof(albumArg),
                                     0x10000,
                                     native ? releaseNativeAlbumKeyHold : nullptr);
            if (native)
                releaseNativeAlbumKeyHold();
            recordOperationResult(action.requestId, message, rc);
            if (R_FAILED(rc))
                switchu::FileLog::log("[action] album FAIL: 0x%X", rc);
            relaunchMenuAfterApplet(native ? "Nintendo Album" : "Album");
            return true;
        }

        case daemon::SystemActionType::OpenMiiEditor: {
            const auto miiVer = hosversionAtLeast(10, 2, 0) ? 0x4 : 0x3;
            const MiiLaAppletInput in = {
                .version = miiVer,
                .mode = MiiLaAppletMode_ShowMiiEdit,
                .special_key_code = MiiSpecialKeyCode_Normal,
            };
            Result rc = launchLibraryApplet(AppletId_LibraryAppletMiiEdit,
                                            "MiiEditor", &in, sizeof(in));
            recordOperationResult(action.requestId, smi::SystemMessage::LaunchMiiEditor, rc);
            if (R_FAILED(rc))
                switchu::FileLog::log("[action] Mii Editor FAIL: 0x%X", rc);
            relaunchMenuAfterApplet("MiiEditor");
            return true;
        }

        case daemon::SystemActionType::OpenControllers: {
            stopAllBtmsysOperations("open-controllers");
            Result rc = launchControllerPairing();
            recordOperationResult(action.requestId, smi::SystemMessage::LaunchControllers, rc);
            if (R_FAILED(rc))
                switchu::FileLog::log("[action] Controllers FAIL: 0x%X", rc);
            relaunchMenuAfterApplet("Controllers");
            return true;
        }

        case daemon::SystemActionType::OpenControllerRemapping: {
            stopAllBtmsysOperations("open-controller-remapping");
            Result rc = launchControllerRemapping();
            recordOperationResult(action.requestId,
                                  smi::SystemMessage::LaunchControllerRemapping, rc);
            if (R_FAILED(rc))
                switchu::FileLog::log("[action] Controller remapping FAIL: 0x%X", rc);
            relaunchMenuAfterApplet("ControllerRemapping");
            return true;
        }

        case daemon::SystemActionType::OpenNetConnect: {
            const u32 netType = 1;
            Result rc = launchLibraryApplet(AppletId_LibraryAppletNetConnect,
                                            "NetConnect", &netType,
                                            sizeof(netType), 1);
            recordOperationResult(action.requestId, smi::SystemMessage::LaunchNetConnect, rc);
            if (R_FAILED(rc))
                switchu::FileLog::log("[action] NetConnect FAIL: 0x%X", rc);
            relaunchMenuAfterApplet("NetConnect");
            return true;
        }

        case daemon::SystemActionType::OpenUserPage: {
            Result rc = launchUserProfile(action.uid);
            recordOperationResult(action.requestId, smi::SystemMessage::LaunchUserPage, rc);
            if (R_FAILED(rc))
                switchu::FileLog::log("[action] User Page FAIL: 0x%X", rc);
            relaunchMenuAfterApplet("UserPage");
            return true;
        }

        case daemon::SystemActionType::OpenShop: {
            Result rc = launchShop(action.uid);
            recordOperationResult(action.requestId, static_cast<smi::SystemMessage>(kChrysalisCmdLaunchShop), rc);
            if (R_FAILED(rc))
                switchu::FileLog::log("[action] eShop FAIL: 0x%X", rc);
            relaunchMenuAfterApplet("Shop");
            return true;
        }

        case daemon::SystemActionType::OpenWebBrowser: {
            Result rc = launchWebBrowser(action.webUrl);
            recordOperationResult(action.requestId, static_cast<smi::SystemMessage>(kChrysalisCmdLaunchWebBrowser), rc);
            if (R_FAILED(rc))
                switchu::FileLog::log("[action] WebBrowser FAIL: 0x%X", rc);
            relaunchMenuAfterApplet("WebBrowser");
            return true;
        }

        case daemon::SystemActionType::OpenUserCreator: {
            switchu::FileLog::log("[applet] launching system user creator");
            const Result rc = runUserCreatorApplet();
            recordOperationResult(action.requestId,
                                  smi::SystemMessage::LaunchUserCreator, rc);
            if (R_FAILED(rc))
                switchu::FileLog::log("[action] user creator FAIL: 0x%X", rc);
            relaunchMenuAfterApplet("UserCreator");
            return true;
        }
    }

    return false;
}

static bool consumeOneAction() {
    if (g_actionQueue.empty() || daemon::menu_la::hasHolder() ||
        g_foregroundAppletActive)
        return false;

    daemon::SystemAction action{};
    if (!g_actionQueue.pop(action))
        return false;
    return handleAction(action);
}

static void mainLoop() {
    handleGeneralChannel();
    while (handleAppletMessages()) {}
    for (int cmdCount = 0; cmdCount < 16; ++cmdCount) {
        if (g_powerSequenceStarted.load() || g_sleepInProgress.load())
            break;
        if (!handleMenuCommand())
            break;
    }

    // SPSM terminates the process asynchronously; during sleep stay completely
    // quiet until Wakeup (msg=26) or HOME wake (msg=20) clears g_sleepInProgress.
    if (g_powerSequenceStarted.load() || g_sleepInProgress.load()) {
        updateDeferBackgroundWork();
        return;
    }

    // Always check critical 0% battery voltage on PSM state changes, even
    // during gameplay when the menu is not active.
    if (g_psmVoltageCheckPending.exchange(false, std::memory_order_acq_rel)) {
        if (checkCriticalBatteryShutdown("psm-event")) {
            updateDeferBackgroundWork();
            return;
        }
    }

    honorPlayTimerTick();

    bool didWork = false;
    const uint64_t nowTick = armGetSystemTick();

    if (g_eventRefreshPending.load() && shouldDeferViewPolling()) {
        g_nextViewPollTick = nowTick + armNsToTicks(kViewPollIntervalNs);
        g_eventPollsRemaining = 1;
    } else if (g_eventRefreshPending.exchange(false)) {
        if (!g_initialEventSkipped) {
            g_initialEventSkipped = true;
            g_appCatalogRefreshPending.store(false);
            clearCatalogHold();
            switchu::FileLog::log("[views] skipping initial catch-up event");
        } else {
            switchu::FileLog::log("[views] app record event — starting poll");
            // First poll runs almost immediately (~50ms) so gamecard
            // insert/eject reflects on HOME right away (#252).
            g_nextViewPollTick = nowTick + armNsToTicks(kViewPollInitialDelayNs);
            g_eventPollsRemaining = kViewPollAttempts;
        }
    }

    // Worker finished ns list + views: bookkeeping + publish stay on main.
    if (g_asyncCatalogDone.load()) {
        const bool failed = g_asyncCatalogFailed.exchange(false);
        bool catalogChanged = false;
        bool ok = false;
        if (!failed) {
            applyCatalogRebuildBookkeeping(g_asyncCatalog);
            ok = finishCatalogRebuild(g_asyncCatalog, &catalogChanged, /*allowDiskMetaLookup=*/false);
        }
        g_asyncCatalog = CatalogRebuildCtx{};
        g_asyncCatalogDone.store(false);
        g_asyncCatalogInFlight.store(false);
        if (ok && catalogChanged) {
            if (daemon::menu_la::isActive())
                pushNotification(smi::MenuMessage::AppRecordsChanged);
            else
                g_catalogChangedWhileMenuAway.store(true);
        }
        didWork = true;
    }
    if (g_appCatalogRefreshPending.load() && !g_asyncCatalogInFlight.load() &&
        !shouldDeferCatalogRebuild() && catalogHoldRemainingNs() == 0) {
        g_appCatalogRefreshPending.store(false);
        clearCatalogHold();
        if (recordEventNeedsCatalogRebuild()) {
            if (g_catalogViewsStarted) {
                if (startAsyncCatalogRebuild("record-event"))
                    didWork = true;
            } else if (!(daemon::menu_la::isActive() && daemon::app::isRunning())) {
                bool catalogChanged = false;
                if (rebuildAppCatalog("record-event", &catalogChanged)) {
                    if (catalogChanged) {
                        if (daemon::menu_la::isActive())
                            pushNotification(smi::MenuMessage::AppRecordsChanged);
                        else
                            g_catalogChangedWhileMenuAway.store(true);
                    }
                    didWork = true;
                }
            }
        }
    }
    if (g_bootCatalogRebuildPending && !g_asyncCatalogInFlight.load() &&
        !shouldDeferCatalogRebuild() && catalogHoldRemainingNs() == 0 &&
        (g_bootLockScreenSeen ||
         elapsedNsSince(g_bootCatalogScheduledTick) >= kBootRebuildMaxWaitNs)) {
        g_bootCatalogRebuildPending = false;
        if (g_catalogViewsStarted) {
            if (startAsyncCatalogRebuild("boot-deferred"))
                didWork = true;
        } else {
            bool catalogChanged = false;
            if (rebuildAppCatalog("boot-deferred", &catalogChanged)) {
                if (catalogChanged) {
                    if (daemon::menu_la::isActive())
                        pushNotification(smi::MenuMessage::AppRecordsChanged);
                    else
                        g_catalogChangedWhileMenuAway.store(true);
                }
                didWork = true;
            }
        }
    }
    if (g_controlCacheRefreshPending.load() && !controlCacheHoldActive() &&
        !shouldDeferViewPolling() && !g_asyncCatalogInFlight.load() &&
        g_controlCacheRefreshPending.exchange(false)) {
        g_controlCacheHoldStartTick.store(0);
        // Re-serialize applist.bin with newly cached real names & startup-user
        // policy so Stage 1A instant boot never flashes hex TitleIDs.
        rewriteAppCatalogFromLastSnapshot();
        if (daemon::menu_la::isActive())
            pushNotification(smi::MenuMessage::AppRecordsChanged);
        else
            g_catalogChangedWhileMenuAway.store(true);
        didWork = true;
    }
    if (g_eventPollsRemaining > 0 && shouldDeferViewPolling()) {
        g_nextViewPollTick = armGetSystemTick() + armNsToTicks(kViewPollIntervalNs);
    } else if (g_eventPollsRemaining > 0 && armGetSystemTick() >= g_nextViewPollTick) {
        bool stopPolling = false;
        bool needFullReload = sendViewFlagsUpdates(&stopPolling);
        if (needFullReload) {
            // sendViewFlagsUpdates() already armed g_appCatalogRefreshPending;
            // let the async catalog rebuild write the fresh applist.bin before
            // notifying the menu (pushing AppRecordsChanged here makes the menu
            // reload the stale catalog — #252).
            g_eventPollsRemaining = 0;
            g_nextViewPollTick = 0;
        } else if (stopPolling) {
            g_eventPollsRemaining = 0;
            g_nextViewPollTick = 0;
        } else {
            --g_eventPollsRemaining;
            if (g_eventPollsRemaining > 0)
                g_nextViewPollTick = armGetSystemTick() + armNsToTicks(kViewPollIntervalNs);
            else
                g_nextViewPollTick = 0;
        }
    }
    if (g_eventGcMountFailure.exchange(false)) {
        if (daemon::menu_la::isActive()) {
            pushNotification(smi::MenuMessage::GameCardMountFailure, 0,
                             (uint32_t)g_eventGcMountRc.load());
            // Give a re-seated card a moment to settle, then force one fresh
            // catalog read (the record-event gate may see no change and skip).
            g_gcMountRetryStartTick = armGetSystemTick();
        }
    }
    if (g_gcMountRetryStartTick != 0) {
        if (!daemon::menu_la::isActive() ||
            elapsedNsSince(g_gcMountRetryStartTick) > kGcMountRetryGiveUpNs) {
            g_gcMountRetryStartTick = 0;
        } else if (elapsedNsSince(g_gcMountRetryStartTick) >= kGcMountRetryDelayNs &&
                   g_catalogViewsStarted && !g_asyncCatalogInFlight.load() &&
                   !shouldDeferCatalogRebuild()) {
            g_gcMountRetryStartTick = 0;
            if (startAsyncCatalogRebuild("gc-mount-retry")) {
                switchu::FileLog::log("[gc] mount-failure re-check queued");
                didWork = true;
            }
        }
    }

    if (g_catalogChangedWhileMenuAway.load() && daemon::menu_la::isActive()) {
        g_catalogChangedWhileMenuAway.store(false);
        switchu::FileLog::log(
            "[catalog] delivering coalesced refresh after menu relaunch");
        pushNotification(smi::MenuMessage::AppRecordsChanged);
        didWork = true;
    }

    const uint64_t checkTick = armGetSystemTick();
    if (g_menuRelaunchCooldownUntilTick != 0 && checkTick >= g_menuRelaunchCooldownUntilTick)
        g_menuRelaunchCooldownUntilTick = 0;

    // Boot / gfx-relaunch zombie watchdog (monotonic wall-clock deadline):
    // holder alive, never reached MenuReady. Tear down and record boot strike.
    if (g_menuGfxAwaitingReady
        && g_menuGfxReadyDeadlineTick != 0
        && checkTick >= g_menuGfxReadyDeadlineTick
        && daemon::menu_la::hasHolder()
        && !g_menuReadyThisSession
        && !g_menuGfxRelaunchPending) {
        const uint64_t suspended = daemon::app::suspendedTitleId();
        switchu::FileLog::logCommit(
            "[main] gfx ready watchdog; terminating hung menu try=%d/%d suspended=0x%016lX",
            g_menuGfxRelaunchTries, kMenuGfxRelaunchMaxTries, suspended);
        g_menuGfxAwaitingReady = false;
        g_menuGfxReadyDeadlineTick = 0;
        const Result termRc = daemon::menu_la::terminate(kMenuGfxWatchdogTerminateNs);
        switchu::FileLog::logCommit("[main] gfx ready watchdog terminate rc=0x%X", termRc);
        g_menuReadyThisSession = false;
        g_menuGfxRelaunchPending = false;
        if (g_menuGfxRelaunchTries < kMenuGfxRelaunchMaxTries)
            g_menuGfxRelaunchTries = kMenuGfxRelaunchMaxTries;
        g_menuRelaunchCooldownUntilTick = armGetSystemTick() + armNsToTicks(kMenuRelaunchCooldownNs);
        switchu::FileLog::logCommit(
            "[main] gfx ready watchdog; NOT relaunching after hang (tries=%d/%d) "
            "press HOME again suspended=0x%016lX",
            g_menuGfxRelaunchTries, kMenuGfxRelaunchMaxTries, suspended);
        if (suspended == 0) {
            recordBootStrikeAndAutoRecover("boot-ready-timeout");
        }
        didWork = true;
    }

    if (daemon::menu_la::checkFinished()) {
        stopAllBtmsysOperations("menu-exit");
        g_menuGfxAwaitingReady = false;
        g_menuGfxReadyDeadlineTick = 0;
        const uint64_t runtimeNs = daemon::menu_la::lastRuntimeNs();
        const bool sawReady = g_menuReadyThisSession;
        g_menuReadyThisSession = false;
        const uint64_t suspended = daemon::app::suspendedTitleId();
        const unsigned long sinceLaunchMs = g_lastMenuLaunchTick
            ? static_cast<unsigned long>(
                  armTicksToNs(armGetSystemTick() - g_lastMenuLaunchTick) / 1'000'000ULL)
            : 0UL;
        char failStep[64] = {};
        Result failRc = 0;
        const bool haveGfxFail = !sawReady && readLastGfxFailMarker(failStep, sizeof(failStep), &failRc);
        if (sawReady) {
            switchu::FileLog::log(
                "[main] menu exited (reason=%d runtime=%lums ready=1 suspended=0x%016lX "
                "since_launch=%lums source=%s)",
                (int)daemon::menu_la::exitReason(),
                static_cast<unsigned long>(runtimeNs / 1'000'000ULL),
                suspended,
                sinceLaunchMs,
                g_lastMenuLaunchSource ? g_lastMenuLaunchSource : "unknown");
        } else {
            switchu::FileLog::logCommit(
                "[main] menu exited (reason=%d runtime=%lums ready=0 suspended=0x%016lX "
                "since_launch=%lums source=%s gfx_fail=%d step=%s rc=0x%X)",
                (int)daemon::menu_la::exitReason(),
                static_cast<unsigned long>(runtimeNs / 1'000'000ULL),
                suspended,
                sinceLaunchMs,
                g_lastMenuLaunchSource ? g_lastMenuLaunchSource : "unknown",
                haveGfxFail ? 1 : 0,
                haveGfxFail ? failStep : "-",
                haveGfxFail ? failRc : 0);
        }

        // Close Software handoff: menu is gone — same safe order as
        // replace-before-launch. Terminate then soft-return HOME.
        if (g_pendingTerminateAfterMenuExit) {
            const uint64_t closingId = g_pendingTerminateAfterMenuExitTitle != 0
                ? g_pendingTerminateAfterMenuExitTitle
                : suspended;
            const uint64_t closingReqId = g_pendingTerminateAfterMenuExitRequestId;
            g_pendingTerminateAfterMenuExit = false;
            g_pendingTerminateAfterMenuExitTitle = 0;
            g_pendingTerminateAfterMenuExitRequestId = 0;
            g_actionQueue.clear();
            switchu::FileLog::log(
                "[main] terminate after menu exit title=0x%016lX", closingId);
            const Result termRc = daemon::app::terminate();
            clearFullRamHomebrewEcs("close-software");
            recordOperationResult(closingReqId, smi::SystemMessage::TerminateApplication,
                                  termRc, closingId);
            switchu::FileLog::log(
                "[main] terminate-after-menu-exit rc=0x%X — AppletReturn", termRc);
            restoreNormalPerformance("close-software");
            switchu::daemon::presence::notifyStateChanged(false);
            launchMenuWithRetry(smi::MenuStartMode::AppletReturn,
                                "close-software", kCatalogHoldAfterAppExitNs);
            updateDeferBackgroundWork();
            // Skip gfx-relaunch / fast-exit handling for this intentional exit.
            return;
        }
        if (runtimeNs < 1'000'000'000ULL)
            ++g_menuFastExitCount;
        else
            g_menuFastExitCount = 0;
        if (g_menuFastExitCount >= 3) {
            g_menuRelaunchCooldownUntilTick = armGetSystemTick() + armNsToTicks(kMenuRelaunchCooldownNs);
            switchu::FileLog::log("[main] menu fast-exit guard active count=%d cooldown_ms=5000",
                                  g_menuFastExitCount);
            g_menuFastExitCount = 0;
        }
        // Exit before MenuReady:
        // - Sticky gfx_fail (0xF601): do NOT auto-relaunch; press HOME again.
        // - Early exit without marker: one soft auto-retry (often recovers).
        // - Hung MenuReady path above never schedules another open.
        const bool softRetryCandidate = !sawReady && !haveGfxFail
            && runtimeNs < kMenuEarlyExitNs;
        const bool stickyGfxFailStop = !sawReady && haveGfxFail;
        if (softRetryCandidate
            && g_menuRelaunchCooldownUntilTick == 0
            && g_actionQueue.empty()
            && !g_pendingHomeMenuLaunch
            && !g_foregroundAppletActive
            && !g_menuGfxRelaunchPending
            && g_menuGfxRelaunchTries < kMenuGfxRelaunchMaxTries) {
            ++g_menuGfxRelaunchTries;
            g_menuGfxRelaunchAtTick = armGetSystemTick() + armNsToTicks(kMenuGfxRelaunchDelayNsTry1);
            g_menuGfxRelaunchPending = true;
            switchu::FileLog::logCommit(
                "[main] menu died before ready; scheduling gfx relaunch try=%d/%d "
                "delay_ms=%lu suspended=0x%016lX gfx_fail=0 runtime=%lums",
                g_menuGfxRelaunchTries, kMenuGfxRelaunchMaxTries,
                static_cast<unsigned long>(kMenuGfxRelaunchDelayNsTry1 / 1'000'000ULL),
                suspended,
                static_cast<unsigned long>(runtimeNs / 1'000'000ULL));
        } else if (sawReady) {
            g_menuGfxRelaunchTries = 0;
            g_menuGfxRelaunchPending = false;
        } else if (stickyGfxFailStop || softRetryCandidate) {
            if (g_menuGfxRelaunchTries < kMenuGfxRelaunchMaxTries)
                g_menuGfxRelaunchTries = kMenuGfxRelaunchMaxTries;
            g_menuRelaunchCooldownUntilTick = armGetSystemTick() + armNsToTicks(kMenuRelaunchCooldownNs);
            switchu::FileLog::logCommit(
                "[main] menu died before ready; NOT relaunching "
                "(sticky_gfx_fail=%d tries=%d/%d pending_home=%d "
                "fg_applet=%d actions=%zu step=%s rc=0x%X) press HOME again "
                "suspended=0x%016lX",
                stickyGfxFailStop ? 1 : 0,
                g_menuGfxRelaunchTries, kMenuGfxRelaunchMaxTries,
                g_pendingHomeMenuLaunch ? 1 : 0, g_foregroundAppletActive ? 1 : 0,
                g_actionQueue.size(),
                haveGfxFail ? failStep : "-",
                haveGfxFail ? failRc : 0,
                suspended);
            if (suspended == 0) {
                recordBootStrikeAndAutoRecover(stickyGfxFailStop ? "sticky-gfx-fail" : "menu-early-crash");
            }
        } else if (!sawReady) {
            g_menuRelaunchCooldownUntilTick = armGetSystemTick() + armNsToTicks(kMenuRelaunchCooldownNs);
            switchu::FileLog::logCommit(
                "[main] menu exited without ready; no gfx recovery "
                "(runtime=%lums gfx_fail=0) suspended=0x%016lX",
                static_cast<unsigned long>(runtimeNs / 1'000'000ULL), suspended);
            if (suspended == 0) {
                recordBootStrikeAndAutoRecover("menu-exited-before-ready");
            }
        }
        didWork = true;
    }

    if (g_menuGfxRelaunchPending
        && armGetSystemTick() >= g_menuGfxRelaunchAtTick
        && !daemon::menu_la::hasHolder()
        && !g_pendingHomeMenuLaunch
        && !g_foregroundAppletActive
        && g_actionQueue.empty()
        && g_menuRelaunchCooldownUntilTick == 0) {
        g_menuGfxRelaunchPending = false;
        g_menuGfxRelaunchAtTick = 0;
        switchu::FileLog::logCommit(
            "[main] gfx relaunch firing try=%d/%d suspended=0x%016lX settle_ms=%lu",
            g_menuGfxRelaunchTries, kMenuGfxRelaunchMaxTries,
            daemon::app::suspendedTitleId(),
            static_cast<unsigned long>(kHomeMenuGfxFailSettleNs / 1'000'000ULL));
        g_menuReadyThisSession = false;
        g_menuGfxAwaitingReady = false;
        g_menuGfxReadyDeadlineTick = 0;
        svcSleepThread(kHomeMenuGfxFailSettleNs);
        noteMenuLaunch("gfx-relaunch");
        const Result rc = daemon::menu_la::launch(smi::MenuStartMode::MainMenu,
                                                  buildSystemStatus());
        switchu::FileLog::logCommit("[main] gfx relaunch rc=0x%X", rc);
        if (R_SUCCEEDED(rc)) {
            g_menuGfxAwaitingReady = true;
            g_menuGfxReadyDeadlineTick = armGetSystemTick() + armNsToTicks(kGfxRelaunchReadyWatchdogNs);
        } else {
            switchu::FileLog::logCommit(
                "[main] gfx relaunch failed; NOT retrying automatically "
                "(tries=%d/%d) press HOME again",
                g_menuGfxRelaunchTries, kMenuGfxRelaunchMaxTries);
            if (daemon::app::suspendedTitleId() == 0) {
                recordBootStrikeAndAutoRecover("gfx-relaunch-failed");
            }
        }
        didWork = true;
    }

    const bool consumedAction = consumeOneAction();
    didWork |= consumedAction;

    if (daemon::app::checkFinished()) {
        switchu::FileLog::log("[main] app exited");
        bool abnormalShortCrash = false;
        if (g_fullRamHomebrewDonorId != 0) {
            const auto snap = daemon::app::session().snapshot();
            const uint64_t nowTick = armGetSystemTick();
            const uint64_t runMs = (g_fullRamLaunchStartTick && nowTick >= g_fullRamLaunchStartTick)
                ? (armTicksToNs(nowTick - g_fullRamLaunchStartTick) / 1'000'000ULL)
                : 0ULL;
            std::error_code chEc;
            const bool chainedRan =
                std::filesystem::exists("sdmc:/config/ChrysalisNX/hbl_chained.txt", chEc) && !chEc;
            if (snap.lastExitReason != AppletApplicationExitReason_Normal &&
                runMs < 5000ULL && !chainedRan) {
                abnormalShortCrash = true;
                g_failedDonorTids.insert(g_fullRamHomebrewDonorId);
                switchu::FileLog::log(
                    "[homebrew-fullram] blacklisting bad donor=0x%016lX reason=%d runtime=%lums",
                    g_fullRamHomebrewDonorId, static_cast<int>(snap.lastExitReason),
                    static_cast<unsigned long>(runMs));
            }
        }
        pauseAndFlushTicoPlaytime("app-exit", /*isAppExit=*/true, abnormalShortCrash);
        g_pendingHomeNeedFreshFg = false;
        clearFullRamHomebrewEcs("app-exit");
        restoreNormalPerformance("app-exit");
        switchu::daemon::presence::notifyStateChanged(false);
        if (g_pendingHomeMenuLaunch) {
            switchu::FileLog::log("[main] app exited during foreground handoff");
        }
        if (daemon::menu_la::isActive()) {
            // Menu stayed up — still keep catalog/views off the nav path briefly
            // while the closed title's FS teardown settles.
            armCatalogHold(kCatalogHoldAfterAppExitNs);
            pushNotification(smi::MenuMessage::ApplicationExited);
        } else if (!g_pendingHomeMenuLaunch) {
            // AppletReturn: leave splash + lean init + no cold-boot Lock.
            launchMenuWithRetry(smi::MenuStartMode::AppletReturn,
                                "app-exit", kCatalogHoldAfterAppExitNs);
        }
        didWork = true;
    }

    // Exact CardsNX foreground handoff driver: wait for ChangeIntoForeground
    // (AE msg=1) before launching an AllForeground menu applet.
    // When a running app had foreground at HOME-arm time (g_pendingHomeNeedFreshFg),
    // ignore any stale cached g_systemHasForeground from menu teardown and always
    // request foreground so AM cleanly suspends the app before launching HOME.
    if (!consumedAction && g_pendingHomeMenuLaunch && !g_sleepInProgress.load()
        && !daemon::menu_la::hasHolder() && !g_foregroundAppletActive
        && armGetSystemTick() >= g_pendingHomeMenuRetryAt) {
        if (g_pendingHomeNeedFreshFg) {
            g_pendingHomeNeedFreshFg = false;
            g_systemHasForeground = false;
            const Result fgRc = appletRequestToGetForeground();
            g_pendingHomeMenuRetryAt = armGetSystemTick() + armNsToTicks(kHomeMenuRetryNs);
            switchu::FileLog::log("[%s] HOME foreground request (fresh-fg) rc=0x%X",
                                  g_pendingHomeMenuSource ? g_pendingHomeMenuSource : "home", fgRc);
        } else if (g_systemHasForeground) {
            launchPendingHomeMenu();
        } else {
            const Result fgRc = appletRequestToGetForeground();
            g_pendingHomeMenuRetryAt = armGetSystemTick() + armNsToTicks(kHomeMenuRetryNs);
            switchu::FileLog::log("[%s] HOME foreground request rc=0x%X",
                                  g_pendingHomeMenuSource ? g_pendingHomeMenuSource : "home", fgRc);
        }
        didWork = true;
    }

    if (g_pendingHomeMenuLaunch && !g_sleepInProgress.load()
        && armTicksToNs(armGetSystemTick() - g_pendingHomeMenuStartedAt)
               >= kHomeForegroundHandoffDeadlineNs) {
        expirePendingHomeHandoff("main");
        didWork = true;
    }

    if (!didWork && !g_pendingHomeMenuLaunch && !g_sleepInProgress.load()
        && g_menuRelaunchCooldownUntilTick == 0 && g_actionQueue.empty() &&
        !daemon::app::isRunning() && !daemon::menu_la::hasHolder() &&
        !g_foregroundAppletActive
        && !g_menuGfxRelaunchPending
        && !g_menuGfxAwaitingReady
        && g_menuGfxRelaunchTries < kMenuGfxRelaunchMaxTries) {
        // Soft session restore (Close Software / homebrew Exit often lands here
        // after the menu holder dies). Prefer AppletReturn over MainMenu so we
        // do not treat it like StartupBoot (Lock + cold laggy init).
        switchu::FileLog::log("[main] no app/menu active; soft-relaunching menu (AppletReturn)");
        armCatalogHold(kCatalogHoldAfterAppExitNs);
        g_menuReadyThisSession = false;
        noteMenuLaunch("soft-relaunch");
        const Result relaunchRc = daemon::menu_la::launch(
            smi::MenuStartMode::AppletReturn, buildSystemStatus());
        if (R_FAILED(relaunchRc)) {
            switchu::FileLog::logCommit("[main] soft-relaunch menu failed: 0x%X", relaunchRc);
            g_menuRelaunchCooldownUntilTick =
                armGetSystemTick() + armNsToTicks(kMenuRelaunchCooldownNs);
            recordBootStrikeAndAutoRecover("soft-relaunch-menu-failed");
        } else {
            g_menuGfxAwaitingReady = true;
            g_menuGfxReadyDeadlineTick =
                armGetSystemTick() + armNsToTicks(kGfxRelaunchReadyWatchdogNs);
        }
    }

    tickGamepadPairing();
    applyPendingMenuAlonePerformanceBump();
    updateDeferBackgroundWork();
}

// Compute the exact minimum remaining timeout across all active monotonic
// deadlines. Returns UINT64_MAX when idle or during gameplay with default
// settings (pure event-driven wait, 0 Hz wakeups).
static u64 computeMainWaitTimeoutNs() {
    if (g_powerSequenceStarted.load() || g_sleepInProgress.load())
        return UINT64_MAX;

    u64 timeoutNs = UINT64_MAX;
    const uint64_t now = armGetSystemTick();
    auto clampDeadline = [&](uint64_t deadlineTick) {
        if (deadlineTick == 0)
            return;
        if (deadlineTick <= now) {
            timeoutNs = 0;
            return;
        }
        const u64 remNs = armTicksToNs(deadlineTick - now);
        if (remNs < timeoutNs)
            timeoutNs = remNs;
    };

    if (g_asyncCatalogDone.load() || g_psmVoltageCheckPending.load())
        timeoutNs = 0;

    if (!g_actionQueue.empty() && !daemon::menu_la::hasHolder() && !g_foregroundAppletActive)
        timeoutNs = 0;

    if (g_pendingHomeMenuLaunch) {
        if (!daemon::menu_la::hasHolder() && !g_foregroundAppletActive) {
            if (g_pendingHomeMenuRetryAt == 0 || g_pendingHomeMenuRetryAt <= now)
                timeoutNs = 0;
            else
                clampDeadline(g_pendingHomeMenuRetryAt);
        }
        if (g_pendingHomeMenuStartedAt != 0)
            clampDeadline(g_pendingHomeMenuStartedAt + armNsToTicks(kHomeForegroundHandoffDeadlineNs));
    }

    if ((g_pctlPlayTimerEnabled || g_parentalLockActive.load()) &&
        ((daemon::app::isRunning() && daemon::app::hasForeground()) || g_parentalLockActive.load())) {
        if (g_lastParentalPollTick == 0)
            timeoutNs = 0;
        else
            clampDeadline(g_lastParentalPollTick + armNsToTicks(kParentalPollNs));
    }

    if (g_pendingMenuAlonePerfBump.load(std::memory_order_acquire) && !daemon::app::isRunning()) {
        if (g_menuAlonePerfBumpNotBefore == 0)
            timeoutNs = 0;
        else
            clampDeadline(g_menuAlonePerfBumpNotBefore);
    }

    if (g_menuGfxAwaitingReady && g_menuGfxReadyDeadlineTick != 0)
        clampDeadline(g_menuGfxReadyDeadlineTick);

    if (g_menuGfxRelaunchPending && g_menuGfxRelaunchAtTick != 0)
        clampDeadline(g_menuGfxRelaunchAtTick);

    if (g_menuRelaunchCooldownUntilTick != 0 &&
        !daemon::app::isRunning() && !daemon::menu_la::hasHolder()) {
        clampDeadline(g_menuRelaunchCooldownUntilTick);
    }

    if (g_btGamepadPairingActive) {
        clampDeadline(g_btGamepadPairingNextPollTick);
        clampDeadline(g_btGamepadPairingUntilTick);
    }

    if (g_gcMountRetryStartTick != 0 && daemon::menu_la::isActive())
        clampDeadline(g_gcMountRetryStartTick + armNsToTicks(kGcMountRetryDelayNs));

    if (!shouldDeferViewPolling()) {
        if (g_eventPollsRemaining > 0 && g_nextViewPollTick != 0)
            clampDeadline(g_nextViewPollTick);

        if (g_controlCacheRefreshPending.load() && !g_asyncCatalogInFlight.load()) {
            const uint64_t holdStart = g_controlCacheHoldStartTick.load();
            if (holdStart != 0)
                clampDeadline(holdStart + armNsToTicks(kControlCacheCoalesceNs));
            else
                timeoutNs = 0;
        }

        const bool wantCatalog =
            (g_bootCatalogRebuildPending || g_appCatalogRefreshPending.load()) &&
            !g_asyncCatalogInFlight.load();
        if (wantCatalog) {
            if (shouldDeferCatalogRebuild()) {
                // Waiting on SetLockScreen (wakes immediately on commandEvent);
                // cap wait at kMenuInitSettleMaxNs instead of spinning at 100 Hz.
                if (daemon::menu_la::isActive() && g_menuReadyThisSession &&
                    !g_menuLockScreenSeenThisSession && g_menuReadyTick != 0) {
                    clampDeadline(g_menuReadyTick + armNsToTicks(kMenuInitSettleMaxNs));
                }
            } else if (catalogHoldRemainingNs() > 0) {
                clampDeadline(g_catalogHoldStartTick + armNsToTicks(g_catalogHoldNs));
            } else if (g_bootCatalogRebuildPending && !g_bootLockScreenSeen &&
                       !g_appCatalogRefreshPending.load()) {
                clampDeadline(g_bootCatalogScheduledTick + armNsToTicks(kBootRebuildMaxWaitNs));
            } else {
                timeoutNs = 0;
            }
        }
    }

    // Fallback poll if the active menu has no command event handle.
    if (daemon::menu_la::isActive() && daemon::menu_la::commandEvent() == nullptr) {
        if (timeoutNs > 50'000'000ULL)
            timeoutNs = 50'000'000ULL;
    }

    if (timeoutNs == 0)
        return 10'000'000ULL; // 10ms floor prevents any accidental 0-ns busy spin
    return timeoutNs;
}

static void waitForMainWork() {
    Waiter waiters[6]{};
    s32 waiterCount = 0;

    if (Event* messageEvent = appletGetMessageEvent())
        waiters[waiterCount++] = waiterForEvent(messageEvent);
    if (g_generalChannelEventReady)
        waiters[waiterCount++] = waiterForEvent(&g_generalChannelEvent);

    waiters[waiterCount++] = waiterForUEvent(&g_mainWakeEvent);

    if (Event* commandEvent = daemon::menu_la::commandEvent())
        waiters[waiterCount++] = waiterForEvent(commandEvent);
    if (Event* menuStateEvent = daemon::menu_la::stateChangedEvent())
        waiters[waiterCount++] = waiterForEvent(menuStateEvent);
    if (Event* appStateEvent = daemon::app::stateChangedEvent())
        waiters[waiterCount++] = waiterForEvent(appStateEvent);

    if (waiterCount == 0) {
        svcSleepThread(1'000'000'000ULL);
        return;
    }

    s32 signalledIndex = -1;
    const u64 timeout = computeMainWaitTimeoutNs();
    static Result s_lastWaitFailure = 0;
    static uint32_t s_waitFailureRepeatCount = 0;
    const Result rc = waitObjects(&signalledIndex, waiters, waiterCount, timeout);
    if (R_FAILED(rc) && rc != KERNELRESULT(TimedOut)) {
        if (rc == s_lastWaitFailure) {
            ++s_waitFailureRepeatCount;
        } else {
            s_lastWaitFailure = rc;
            s_waitFailureRepeatCount = 1;
        }
        if (s_waitFailureRepeatCount <= 3 || (s_waitFailureRepeatCount % 120) == 0) {
            switchu::FileLog::log("[main] waitObjects FAIL: 0x%X count=%u waiters=%d",
                                  rc,
                                  (unsigned)s_waitFailureRepeatCount,
                                  (int)waiterCount);
        }
        // Applet holder or applet-manager events can be rejected by waitObjects
        // while foreground ownership is changing. The next main-loop tick polls
        // all holders and channels again, so keep a conservative backoff instead
        // of turning an invalid waiter into a hot loop.
        svcSleepThread(100'000'000ULL);
    } else {
        s_lastWaitFailure = 0;
        s_waitFailureRepeatCount = 0;
    }
}


static Thread g_eventThread = {};
static UEvent g_eventStopEvent = {};
static std::atomic<bool> g_eventRunning{false};

static void eventManagerThreadFunc(void* arg) {
    (void)arg;
    switchu::FileLog::log("[event] thread alive");

    Event recordEvent = {};
    Result rc = nsGetApplicationRecordUpdateSystemEvent(&recordEvent);
    if (R_FAILED(rc)) {
        switchu::FileLog::log("[event] nsGetApplicationRecordUpdateSystemEvent FAIL: 0x%X", rc);
        return;
    }
    switchu::FileLog::log("[event] registered ApplicationRecordUpdateSystemEvent");

    Event gcMountFailEvent = {};
    bool hasGcEvent = false;
    if (hosversionAtLeast(3, 0, 0)) {
        rc = nsGetGameCardMountFailureEvent(&gcMountFailEvent);
        if (R_SUCCEEDED(rc)) {
            hasGcEvent = true;
            switchu::FileLog::log("[event] registered GameCardMountFailureEvent");
        } else {
            switchu::FileLog::log("[event] nsGetGameCardMountFailureEvent FAIL: 0x%X", rc);
        }
    } else {
        switchu::FileLog::log("[event] GameCardMountFailureEvent not supported on this firmware");
    }

    PsmSession psmSession{};
    bool hasPsmEvent = false;
    if (g_psmReady) {
        rc = psmBindStateChangeEvent(&psmSession, true, true, true);
        if (R_SUCCEEDED(rc)) {
            hasPsmEvent = true;
            switchu::FileLog::log("[event] registered PSM state change event");
        } else {
            switchu::FileLog::log("[event] psmBindStateChangeEvent FAIL: 0x%X", rc);
        }
    } else {
        switchu::FileLog::log("[event] PSM unavailable; battery events disabled");
    }

    Waiter waiters[4]{};
    s32 waiterCount = 0;
    const s32 stopIdx = waiterCount;
    waiters[waiterCount++] = waiterForUEvent(&g_eventStopEvent);
    const s32 recordIdx = waiterCount;
    waiters[waiterCount++] = waiterForEvent(&recordEvent);
    s32 gcIdx = -1;
    if (hasGcEvent) {
        gcIdx = waiterCount;
        waiters[waiterCount++] = waiterForEvent(&gcMountFailEvent);
    }
    s32 psmIdx = -1;
    if (hasPsmEvent) {
        psmIdx = waiterCount;
        waiters[waiterCount++] = waiterForEvent(&psmSession.StateChangeEvent);
    }

    while (g_eventRunning.load(std::memory_order_acquire)) {
        s32 evIdx = -1;
        const Result waitRc = waitObjects(&evIdx, waiters, waiterCount, UINT64_MAX);
        if (R_FAILED(waitRc)) {
            svcSleepThread(50'000'000ULL);
            continue;
        }
        if (evIdx == stopIdx || !g_eventRunning.load(std::memory_order_acquire))
            break;

        if (evIdx == recordIdx) {
            eventClear(&recordEvent);
            switchu::FileLog::log("[event] ApplicationRecordUpdateSystemEvent fired");

            g_appCatalogRefreshPending.store(true);
            g_eventRefreshPending.store(true);
            ueventSignal(&g_mainWakeEvent);
        } else if (evIdx == gcIdx) {
            eventClear(&gcMountFailEvent);

            Result failRc = switchu::ns::getLastGameCardMountFailure();
            switchu::FileLog::log("[event] GameCardMountFailure rc=0x%X", failRc);

            g_eventGcMountRc.store(failRc);
            g_eventGcMountFailure.store(true);
            ueventSignal(&g_mainWakeEvent);
        } else if (evIdx == psmIdx) {
            eventClear(&psmSession.StateChangeEvent);
            switchu::FileLog::log("[event] PSM state change fired");
            g_psmVoltageCheckPending.store(true, std::memory_order_release);
            ueventSignal(&g_mainWakeEvent);
        }

        svcSleepThread(100'000ULL);
    }

    eventClose(&recordEvent);
    if (hasGcEvent) eventClose(&gcMountFailEvent);
    if (hasPsmEvent) psmUnbindStateChangeEvent(&psmSession);
    switchu::FileLog::log("[event] thread exiting");
}

static bool g_eventStarted = false;

static Result startEventManager() {
    if (g_eventStarted) return 0;
    ueventCreate(&g_eventStopEvent, true);
    g_eventRunning.store(true, std::memory_order_release);
    Result rc = threadCreate(&g_eventThread, eventManagerThreadFunc, nullptr,
                             nullptr, 0x4000, 0x2C, -2);
    if (R_FAILED(rc)) {
        g_eventRunning.store(false, std::memory_order_release);
        switchu::FileLog::log("[event] threadCreate FAIL: 0x%X", rc);
        return rc;
    }
    rc = threadStart(&g_eventThread);
    if (R_FAILED(rc)) {
        g_eventRunning.store(false, std::memory_order_release);
        switchu::FileLog::log("[event] threadStart FAIL: 0x%X", rc);
        threadClose(&g_eventThread);
        return rc;
    }
    g_eventStarted = true;
    switchu::FileLog::log("[event] thread started");
    return 0;
}

static void stopEventManager() {
    if (!g_eventStarted) return;
    g_eventRunning.store(false, std::memory_order_release);
    ueventSignal(&g_eventStopEvent);
    threadWaitForExit(&g_eventThread);
    threadClose(&g_eventThread);
    g_eventStarted = false;
    switchu::FileLog::log("[event] thread stopped");
}

static Thread g_controlCacheThread = {};
static std::atomic<bool> g_controlCacheRunning{false};
static bool g_controlCacheStarted = false;

static void controlCacheThreadFunc(void* arg) {
    (void)arg;
    switchu::FileLog::log("[control-cache] thread alive");
    switchu::control_cache::ensureDirectory();

    while (g_controlCacheRunning.load(std::memory_order_acquire)) {
        // Check queue emptiness and published deferral flag BEFORE waking —
        // park at 0 Hz when idle, while a game has foreground, or if SD was ejected.
        if (!hasPendingControlCacheTitles() ||
            g_deferBackgroundWork.load(std::memory_order_acquire) ||
            g_sdCardRemoved.load(std::memory_order_acquire)) {
            waitSingle(waiterForUEvent(&g_controlCacheWakeEvent), UINT64_MAX);
            continue;
        }

        uint64_t titleId = 0;
        if (!popControlCacheTitle(titleId))
            continue;

        if (titleId == 0)
            continue;

        // Load existing SD .meta into RAM cache on this background thread (off main).
        if (lookupControlMeta(titleId).present) {
            if (!g_controlCacheRefreshPending.exchange(true))
                g_controlCacheHoldStartTick.store(armGetSystemTick());
            ueventSignal(&g_mainWakeEvent);
            continue;
        }

        // Allocate the 147 KiB control buffers from newlib's heap via _calloc_r
        // (keeps them off Stratosphere's allocator and prevents GCC null-check elision).
        auto* controlData = static_cast<NsApplicationControlData*>(
            _calloc_r(_REENT, 1, sizeof(NsApplicationControlData)));
        if (!controlData) {
            switchu::FileLog::log("[control-cache] alloc FAIL title=0x%016lX", titleId);
            waitSingle(waiterForUEvent(&g_controlCacheWakeEvent), 250'000'000ULL);
            continue;
        }

        size_t controlSize = 0;
        const uint64_t startTick = armGetSystemTick();
        Result rc = nsGetApplicationControlData(NsApplicationControlSource_Storage,
                                                titleId,
                                                controlData,
                                                sizeof(*controlData),
                                                &controlSize);
        // Switch 2 Edition titles can leave the legacy control slot without a
        // name; theirs sits in ACD slots 1..3, reachable only through
        // ControlData2. Keep the legacy data if no slot has a name either.
        if (R_FAILED(rc) || controlSize < sizeof(NacpStruct)
            || !switchu::control_cache::hasTitleName(*controlData)) {
            auto* alternate = static_cast<NsApplicationControlData*>(
                _calloc_r(_REENT, 1, sizeof(NsApplicationControlData)));
            for (u8 acdIndex = 1; alternate && acdIndex <= 3; ++acdIndex) {
                u64 alternateSize = 0;
                u32 unk = 0;
                Result alternateRc = nsGetApplicationControlData2(NsApplicationControlSource_Storage,
                                                                  titleId,
                                                                  alternate,
                                                                  sizeof(*alternate),
                                                                  0,
                                                                  acdIndex,
                                                                  &alternateSize,
                                                                  &unk);
                if (R_SUCCEEDED(alternateRc) && alternateSize >= sizeof(NacpStruct)
                    && switchu::control_cache::hasTitleName(*alternate)) {
                    std::swap(controlData, alternate);
                    controlSize = alternateSize;
                    rc = alternateRc;
                    switchu::FileLog::log("[control-cache] 0x%016lX name from acd slot %u",
                                          titleId, acdIndex);
                    break;
                }
            }
            if (alternate)
                _free_r(_REENT, alternate);
        }
        const uint64_t elapsedMs = armTicksToNs(armGetSystemTick() - startTick) / 1'000'000ULL;
        if (R_SUCCEEDED(rc) && controlSize >= sizeof(NacpStruct) &&
            !g_sdCardRemoved.load(std::memory_order_acquire)) {
            const bool ok = switchu::control_cache::writeFromControlData(
                titleId,
                *controlData,
                controlSize);
            switchu::FileLog::log("[control-cache] cached 0x%016lX size=%zu elapsed=%lums ok=%d",
                                  titleId,
                                  controlSize,
                                  static_cast<unsigned long>(elapsedMs),
                                  ok ? 1 : 0);
            if (ok) {
                invalidateControlMeta(titleId);
                // Populate RAM meta cache immediately on this background thread so
                // rewriteAppCatalogFromLastSnapshot() on main writes the real name.
                lookupControlMeta(titleId);
                if (!g_controlCacheRefreshPending.exchange(true))
                    g_controlCacheHoldStartTick.store(armGetSystemTick());
                ueventSignal(&g_mainWakeEvent);
            }
        } else {
            switchu::FileLog::log("[control-cache] GetControlData FAIL title=0x%016lX rc=0x%X size=%zu elapsed=%lums",
                                  titleId,
                                  rc,
                                  controlSize,
                                  static_cast<unsigned long>(elapsedMs));
        }

        _free_r(_REENT, controlData);
        svcSleepThread(10'000'000ULL);
    }

    switchu::FileLog::log("[control-cache] thread exiting");
}

static Result startControlCacheWorker() {
    if (g_controlCacheStarted)
        return 0;
    g_controlCacheRunning.store(true, std::memory_order_release);
    Result rc = threadCreate(&g_controlCacheThread, controlCacheThreadFunc, nullptr,
                             nullptr, 0x10000, 0x2D, -2);
    if (R_FAILED(rc)) {
        g_controlCacheRunning.store(false, std::memory_order_release);
        switchu::FileLog::log("[control-cache] threadCreate FAIL: 0x%X", rc);
        return rc;
    }

    rc = threadStart(&g_controlCacheThread);
    if (R_FAILED(rc)) {
        g_controlCacheRunning.store(false, std::memory_order_release);
        switchu::FileLog::log("[control-cache] threadStart FAIL: 0x%X", rc);
        threadClose(&g_controlCacheThread);
        return rc;
    }

    switchu::FileLog::log("[control-cache] thread started");
    g_controlCacheStarted = true;
    return 0;
}

static void stopControlCacheWorker() {
    if (!g_controlCacheStarted)
        return;
    g_controlCacheRunning.store(false, std::memory_order_release);
    ueventSignal(&g_controlCacheWakeEvent);
    threadWaitForExit(&g_controlCacheThread);
    threadClose(&g_controlCacheThread);
    g_controlCacheStarted = false;
    switchu::FileLog::log("[control-cache] thread stopped");
}

static Thread g_catalogViewsThread = {};

// Runs ns list + application-view query + SD .meta pre-warm for a posted rebuild;
// bookkeeping and applist publish stay on the main thread (pure RAM lookup).
static void catalogViewsThreadFunc(void* arg) {
    (void)arg;
    while (g_catalogViewsRunning.load()) {
        if (!g_asyncCatalogInFlight.load() || g_asyncCatalogDone.load()) {
            waitSingle(waiterForUEvent(&g_catalogViewsWakeEvent), UINT64_MAX);
            continue;
        }
        switchu::FileLog::log("[catalog] rebuild start reason=%s tick_ms=%lu",
                              g_asyncCatalog.reason, tickMsNow());
        if (!listApplicationRecords(g_asyncCatalog.records, "catalog")) {
            switchu::FileLog::log(
                "[catalog] rebuild abort reason=%s list_failed duration_ms=%lu",
                g_asyncCatalog.reason, elapsedMsSince(g_asyncCatalog.startedAt));
            g_asyncCatalogFailed.store(true);
            g_asyncCatalogDone.store(true);
            ueventSignal(&g_mainWakeEvent);
            continue;
        }
        g_asyncCatalog.recordsDoneMs = elapsedMsSince(g_asyncCatalog.startedAt);
        if (g_asyncCatalog.reason && std::strcmp(g_asyncCatalog.reason, "boot-deferred") == 0) {
            queryApplicationViewsBootSeeded(g_asyncCatalog.records, g_asyncCatalog.views);
        } else {
            queryApplicationViewsDelta(g_asyncCatalog.records, g_asyncCatalog.views,
                                       g_asyncCatalog.knownViews);
        }
        g_asyncCatalog.viewsDoneMs = elapsedMsSince(g_asyncCatalog.startedAt);
        // Pre-warm RAM meta cache off the main thread so finishCatalogRebuild
        // and enqueueControlCacheRecords never open SD .meta files on main.
        for (const auto& rec : g_asyncCatalog.records) {
            if (!g_catalogViewsRunning.load())
                break;
            if (rec.id != 0)
                lookupControlMeta(rec.id);
        }
        g_asyncCatalogDone.store(true);
        ueventSignal(&g_mainWakeEvent);
    }
}

static void startCatalogViewsWorker() {
    ueventCreate(&g_catalogViewsWakeEvent, true);
    g_catalogViewsRunning.store(true);
    Result rc = threadCreate(&g_catalogViewsThread, catalogViewsThreadFunc, nullptr,
                             nullptr, 0x10000, 0x2D, -2);
    if (R_SUCCEEDED(rc))
        rc = threadStart(&g_catalogViewsThread);
    if (R_FAILED(rc)) {
        g_catalogViewsRunning.store(false);
        switchu::FileLog::log("[catalog] views worker FAIL: 0x%X (rebuilds stay synchronous)", rc);
        return;
    }
    g_catalogViewsStarted = true;
    switchu::FileLog::log("[catalog] views worker started");
}

static void stopCatalogViewsWorker() {
    if (!g_catalogViewsStarted)
        return;
    g_catalogViewsRunning.store(false);
    ueventSignal(&g_catalogViewsWakeEvent);
    threadWaitForExit(&g_catalogViewsThread);
    threadClose(&g_catalogViewsThread);
    g_catalogViewsStarted = false;
}

int main(int argc, char* argv[]) {
    switchu::FileLog::log("[daemon] main() entry");

    ueventCreate(&g_mainWakeEvent, true);
    ueventCreate(&g_controlCacheWakeEvent, true);
    Result generalEventRc = appletGetPopFromGeneralChannelEvent(&g_generalChannelEvent);
    g_generalChannelEventReady = R_SUCCEEDED(generalEventRc);
    if (R_FAILED(generalEventRc))
        switchu::FileLog::log("[daemon] general channel event unavailable: 0x%X", generalEventRc);

    appletLoadAndApplyIdlePolicySettings();

    loadHomeSettleOverride();
    restoreChainloaderState("daemon-boot");
    refreshPctlPlayTimerEnabled();

    // Cold boot used to block here for 3-6s (per-title ns + SD reads) before the
    // menu was even launched. If last session's applist.bin is usable, launch
    // from it and refresh after MenuReady. First install / missing file keeps
    // the blocking build so the menu never starts with an empty catalog.
    if (seedCatalogFromDisk()) {
        g_bootCatalogRebuildPending = true;
        g_bootCatalogScheduledTick = armGetSystemTick();
        switchu::FileLog::log("[catalog] boot rebuild deferred until MenuReady tick_ms=%lu",
                              tickMsNow());
    } else {
        rebuildAppCatalog("boot");
    }

    startCatalogViewsWorker();

    Result rc = startControlCacheWorker();
    if (R_FAILED(rc))
        switchu::FileLog::log("[daemon] control cache worker failed: 0x%X (non-fatal)", rc);

    rc = startEventManager();
    if (R_FAILED(rc))
        switchu::FileLog::log("[daemon] event manager failed: 0x%X (non-fatal)", rc);

    rc = startClockWorker();
    if (R_FAILED(rc))
        switchu::FileLog::log("[daemon] clock worker failed: 0x%X (non-fatal)", rc);

    switchu::daemon::presence::startIfEnabled();

    // Pre-increment boot strikes BEFORE launching menu so even a silent GPU hang/panic
    // that never returns to mainLoop counts toward 3-strike auto-recovery. Cleared on MenuReady!
    if (!recordBootStrikeAndAutoRecover("startup-boot-begin")) {
        switchu::FileLog::log("[daemon] launching Chrysalis menu...");
        g_menuReadyThisSession = false;
        noteMenuLaunch("startup-boot");
        rc = daemon::menu_la::launch(smi::MenuStartMode::StartupBoot, buildSystemStatus());
        if (R_SUCCEEDED(rc)) {
            g_menuGfxAwaitingReady = true;
            g_menuGfxReadyDeadlineTick =
                armGetSystemTick() + armNsToTicks(kBootReadyWatchdogNs);
        } else {
            switchu::FileLog::logCommit("[daemon] menu launch failed: 0x%X", rc);
            recordBootStrikeAndAutoRecover("startup-menu-launch-failed");
        }
    }

    while (g_running.load()) {
        mainLoop();
        waitForMainWork();
    }

    closeMenuAloneApmSession("daemon-shutdown");
    switchu::daemon::presence::stop();
    stopEventManager();
    stopCatalogViewsWorker();
    stopControlCacheWorker();
    stopClockWorker();
    daemon::menu_la::terminate();
    daemon::app::cleanup();
    if (g_generalChannelEventReady) {
        eventClose(&g_generalChannelEvent);
        g_generalChannelEventReady = false;
    }
    switchu::FileLog::log("[daemon] shutdown complete");
    return 0;
}
