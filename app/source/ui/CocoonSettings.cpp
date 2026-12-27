#include "ui/CocoonApp.hpp"
#include "core/DisplayFit.hpp"
#include <nxui/Application.hpp>
#include <nxui/core/Input.hpp>
#include <switch.h>
#include <switchu/find_controllers.hpp>
#include <switchu/hekate_rtc.hpp>
#include <switchu/sd_commit.hpp>
#include <sys/statvfs.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <vector>

namespace cocoon {

namespace {
constexpr float kScreenW = 1280.f;
constexpr float kScreenH = 720.f;
constexpr int   kTabCount = 7;

struct TabMeta {
    const char* name;
    const char* subtitle;
    uint32_t glyph;
};

constexpr TabMeta kTabs[kTabCount] = {
    {"Chrysalis & Home",   "Launcher, Updates, Themes, MTP, SteamGridDB & Keys",  draw::icon::kSparkle},
    {"Controllers",        "Grip/Order, Remapping, Find Controllers & Tester",    draw::icon::kGamepad},
    {"Internet & BT",      "Wi-Fi Setup, Bluetooth Audio, IP & Ping Check",       draw::icon::kWifi},
    {"Display & Audio",    "Brightness, TV Size, System Theme, Audio & BGM",      draw::icon::kTv},
    {"Sleep Mode",         "Auto-Sleep Timers, Wake Lock Screen & AC Options",    draw::icon::kBedtime},
    {"Data & Storage",     "microSD & NAND Space, Speed Test & Art Cache",        draw::icon::kStorage},
    {"System & Power",     "Updates, Horizon OS, Atmosphère, Clock & Power",      draw::icon::kPower},
};

enum class SetId : int {
    // Tab 0: Chrysalis & Home
    MtpToggle = 100,
    CheckUpdate,
    AutoCheckUpdates,
    FetchAllSgdb,
    VisualMode,
    AutoDayNight,
    ThemePack,
    HomeLayout,
    ShelfRows,
    SortMode,
    ResetCustomOrder,
    WebBrowserApp,
    PortsRetroHome,
    HomebrewFolder,
    ViewHidden,
    HeroQuality,
    GiftWrap,
    LockScreen,
    SocTempPill,
    DiscordRpc,
    DefaultUser,
    AutoFetchSgdb,
    SetSgdbKey,
    SetRaUser,
    SetRaKey,
    SyncRa,
    RescanAll,

    // Tab 1: Controllers
    CtrlTester = 200,
    FindControllers,
    GripOrder,
    KeyRemap,
    Vibration,
    ProWired,
    NfcToggle,
    TouchMode,

    // Tab 2: Internet & BT
    NetStatus = 300,
    NetConnect,
    WifiToggle,
    BtToggle,
    BtAudioScan,
    AirplaneToggle,
    PingTest,
    RefreshNet,

    // Tab 3: Display & Audio
    Brightness = 400,
    AutoBright,
    BurnIn,
    SystemTheme,
    TvRes,
    TvUnderscan,
    RgbRange,
    TvPower,
    AudioOut,
    HeadphoneMute,
    UiSfx,
    HomeBgm,

    // Tab 4: Sleep Mode
    HandheldSleep = 500,
    ConsoleSleep,
    MediaSleep,
    WakeAc,
    SleepLockToggle,
    SleepNow,

    // Tab 5: Data & Storage
    AlbumStorage = 600,
    LibSummary,
    SdBench,
    ClearArt,
    RescanStorage,

    // Tab 6: System & Power
    SysCheckUpdate = 700,
    ClockFormat,
    SyncClockHttps,
    SetManualClock,
    NativeAlbum,
    MiiEditor,
    SysSleepNow,
    RebootHekate,
    RestartConsole,
    PowerOffConsole,
    DisableCocoon,
    ExitToHbMenu,
};

struct SettingRow {
    SetId id;
    std::string label;
    std::string value;
    uint32_t glyph = draw::icon::kSettings;
    bool highlight = false;
    bool destructive = false;
    bool adjustable = false;
    bool readOnly = false;
};

const char* handheldSleepLabel(int plan) {
    switch (plan) {
        case 0: return "1 min";
        case 1: return "3 min";
        case 2: return "5 min";
        case 3: return "10 min";
        case 4: return "30 min";
        default: return "Never";
    }
}

const char* consoleSleepLabel(int plan) {
    switch (plan) {
        case 0: return "1 hour";
        case 1: return "2 hours";
        case 2: return "3 hours";
        case 3: return "6 hours";
        case 4: return "12 hours";
        default: return "Never";
    }
}

const char* tvResLabel(int r) {
    switch (r) {
        case 0: return "Automatic";
        case 1: return "1080p";
        case 2: return "720p";
        case 3: return "480p";
        default: return "Automatic";
    }
}

const char* rgbRangeLabel(int r) {
    switch (r) {
        case 0: return "Automatic";
        case 1: return "Full Range";
        case 2: return "Limited Range";
        default: return "Automatic";
    }
}

const char* audioOutLabel(int m) {
    switch (m) {
        case 0: return "Mono";
        case 1: return "Stereo";
        case 2: return "Surround";
        default: return "Stereo";
    }
}

const char* sortModeLabel(SortMode m) {
    switch (m) {
        case SortMode::LastPlayed:     return "Last Played";
        case SortMode::Alphabetical:   return "A – Z";
        case SortMode::MostPlayed:     return "Most Played";
        case SortMode::FavoritesFirst: return "Favorites First";
        case SortMode::Custom:         return "Custom Order";
        default:                       return "Last Played";
    }
}

const char* browserChoiceLabel(BrowserChoice b) {
    switch (b) {
        case BrowserChoice::Auto:          return "Auto (Best)";
        case BrowserChoice::ChromiumNX:    return "Chromium NX";
        case BrowserChoice::BrowseNX:      return "BrowseNX";
        case BrowserChoice::NetSurf:       return "NetSurf";
        case BrowserChoice::Brewser:       return "Brewser";
        case BrowserChoice::BuiltinApplet: return "Built-in Applet";
        default:                           return "Auto (Best)";
    }
}

const char* modelLabel(SetSysProductModel m) {
    switch (m) {
        case SetSysProductModel_Nx:     return "Nintendo Switch (Erista)";
        case SetSysProductModel_Iowa:   return "Nintendo Switch (Mariko)";
        case SetSysProductModel_Hoag:   return "Nintendo Switch Lite";
        case SetSysProductModel_Aula:   return "Nintendo Switch (OLED)";
        default:                        return "Nintendo Switch";
    }
}

uint64_t directorySizeBytes(const std::string& path, const std::atomic<bool>& stop) {
    uint64_t total = 0;
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return 0;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(
             path, std::filesystem::directory_options::skip_permission_denied, ec)) {
        if (stop.load() || ec) break;
        if (entry.is_regular_file(ec)) {
            total += static_cast<uint64_t>(entry.file_size(ec));
        }
    }
    return total;
}

std::string battBarsText(int lvl, bool chg) {
    if (lvl < 0) return "--";
    int pct = std::clamp(lvl, 0, 4) * 25;
    return std::to_string(pct) + "%" + (chg ? " (Chg)" : "");
}

void sendVibPulse(int side, float amp) {
    HidVibrationDeviceHandle handles[2]{};
    HidNpadIdType npadId = HidNpadIdType_Handheld;
    HidNpadStyleTag style = HidNpadStyleTag_NpadHandheld;

    if (hidGetNpadStyleSet(HidNpadIdType_Handheld) != 0) {
        npadId = HidNpadIdType_Handheld;
        style = HidNpadStyleTag_NpadHandheld;
    } else if (u32 s = hidGetNpadStyleSet(HidNpadIdType_No1); s != 0) {
        npadId = HidNpadIdType_No1;
        if (s & HidNpadStyleTag_NpadJoyDual)       style = HidNpadStyleTag_NpadJoyDual;
        else if (s & HidNpadStyleTag_NpadFullKey)  style = HidNpadStyleTag_NpadFullKey;
        else if (s & HidNpadStyleTag_NpadJoyLeft)  style = HidNpadStyleTag_NpadJoyLeft;
        else if (s & HidNpadStyleTag_NpadJoyRight) style = HidNpadStyleTag_NpadJoyRight;
    }

    const s32 count = (style == HidNpadStyleTag_NpadHandheld || style == HidNpadStyleTag_NpadJoyDual) ? 2 : 1;
    if (R_FAILED(hidInitializeVibrationDevices(handles, count, npadId, style))) return;

    HidVibrationValue vals[2]{};
    for (int i = 0; i < count; ++i) {
        bool active = (amp > 0.001f) && (side == 0 || (side == 1 && i == 0) || (side == 2 && (i == 1 || count == 1)));
        vals[i].amp_low   = active ? amp : 0.f;
        vals[i].freq_low  = 160.f;
        vals[i].amp_high  = active ? (amp * 0.7f) : 0.f;
        vals[i].freq_high = 320.f;
    }
    hidSendVibrationValues(handles, vals, count);
}

bool hasInstalledExefsNsp() {
    std::error_code ec;
    return std::filesystem::exists("sdmc:/atmosphere/contents/0100000000001000/exefs.nsp", ec);
}

std::string formatUpdaterValue(const UpdateSnapshot& up) {
    switch (up.state) {
        case UpdateState::Checking:
            return "Checking GitHub...";
        case UpdateState::UpToDate:
            return "Up to Date (v" + up.currentVersion + ")";
        case UpdateState::UpdateAvailable:
            return "v" + up.latestVersion + " Available — Install!";
        case UpdateState::Downloading: {
            if (up.totalBytes > 0) {
                const int pct = std::clamp(static_cast<int>((up.downloadedBytes * 100ULL) / up.totalBytes), 0, 100);
                char buf[64]{};
                std::snprintf(buf, sizeof(buf), "Downloading %d%% (%.1f/%.1f MB)",
                              pct,
                              static_cast<double>(up.downloadedBytes) / 1048576.0,
                              static_cast<double>(up.totalBytes) / 1048576.0);
                return buf;
            }
            return "Downloading...";
        }
        case UpdateState::Installing: {
            if (up.extractTotal > 0) {
                return "Installing " + std::to_string(up.extractDone) + "/" +
                       std::to_string(up.extractTotal) + " files...";
            }
            return "Installing update...";
        }
        case UpdateState::ReadyToReboot:
            return "v" + up.latestVersion + " Ready — Reboot!";
        case UpdateState::Error:
            return up.errorText.empty() ? "Update Failed (Retry)" : (up.errorText + " (Retry)");
        case UpdateState::Idle:
        default:
            return "v" + up.currentVersion + "  •  Check GitHub";
    }
}

uint32_t updaterIcon(const UpdateSnapshot& up) {
    if (up.state == UpdateState::ReadyToReboot) return draw::icon::kRestart;
    if (up.state == UpdateState::UpdateAvailable || up.state == UpdateState::Downloading ||
        up.state == UpdateState::Installing) return draw::icon::kDownload;
    if (up.state == UpdateState::UpToDate) return draw::icon::kCheckCircle;
    if (up.state == UpdateState::Error) return draw::icon::kWarning;
    return draw::icon::kRefresh;
}

} // namespace

// ═════════════════════════════════════════════════════════════════════════════
// ASYNC SYSTEM UTILITIES & SAFE POWER SHUTDOWN (FIXES M5 + TIER A/B)
// ═════════════════════════════════════════════════════════════════════════════

bool CocoonApp::syncExternalConfigAfterMtp(bool restartServices) {
    if (!m_cfg.reloadIfChangedOnDisk()) return false;
    if (restartServices) {
        m_sgdb.setOptions(m_cfg.sgdbApiKey, m_cfg.autoFetchSgdb);
        m_ra.shutdown();
        m_ra.initialize(m_cfg.raUsername, m_cfg.raApiKey);
        m_social.updateConfig(m_cfg);
        m_cachedDetailsRaRev = ~0ULL;
        m_cachedGlobalRaRev = ~0ULL;
    }
    return true;
}

void CocoonApp::prepareForSleep() {
    if (m_movingIcon) cancelMoveIcon(true);
    m_holdAActive = false;
    m_touchHoldTileIdx = -1;
    m_mtp.stop();
    syncExternalConfigAfterMtp(false);
    closePicnicVideo();
    enterSleepState();
    m_cfg.save();
    switchu::commitSdCard("chrysalis-sleep");
}

void CocoonApp::rebootToHekateStandalone() {
    SetSysProductModel model = SetSysProductModel_Invalid;
    setsysGetProductModel(&model);
    if (model != SetSysProductModel_Nx) {
        // Mariko / OLED / Lite modchip: Max77620 RTC flag + reboot
        switchu::hekate_rtc::requestMenuOnNextBoot();
        spsmShutdown(true);
        return;
    }
    // Erista: load bootloader/update.bin (or reboot_payload.bin) into Atmosphère bpc:ams
    const char* payloadPath = nullptr;
    std::error_code ec;
    for (const char* cand : {"sdmc:/bootloader/update.bin", "sdmc:/atmosphere/reboot_payload.bin"}) {
        if (std::filesystem::is_regular_file(cand, ec) && std::filesystem::file_size(cand, ec) <= 0x24000) {
            payloadPath = cand;
            break;
        }
    }
    if (payloadPath) {
        alignas(0x1000) static u8 payload[0x24000]{};
        std::memset(payload, 0, sizeof(payload));
        if (FILE* f = std::fopen(payloadPath, "rb")) {
            size_t got = std::fread(payload, 1, sizeof(payload), f);
            std::fclose(f);
            if (got > 0) {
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
                        .buffers = { { payload, sizeof(payload) } });
                    serviceClose(&bpcAms);
                }
                if (R_SUCCEEDED(rc) && R_SUCCEEDED(bpcInitialize())) {
                    bpcRebootSystem();
                    bpcExit();
                    return;
                }
            }
        }
    }
    showToast("Hekate payload missing (check sdmc:/bootloader/update.bin)", 3.0f);
}

void CocoonApp::prepareSafePowerAction() {
    m_mtp.stop();
    syncExternalConfigAfterMtp(false);
    m_updater.cancelDownload();
    m_sgdb.cancelFetchAll();
    m_utilStop.store(true);
    if (m_utilThread.joinable()) m_utilThread.join();
    m_utilStop.store(false);
    m_ytMusic.stop();
    closePicnicVideo();
    triggerTestRumble(-1);
    m_cfg.save();
    switchu::commitSdCard("chrysalis-power-action");
    if (DaemonBridge::isQLaunchBuild()) {
        m_daemon.notifyMenuClosing();
    }
}

void CocoonApp::startAsyncCacheSizeScan() {
    if (m_utilBusy.exchange(true)) return;
    if (m_utilThread.joinable()) m_utilThread.join();
    m_sysSet.sgdbCacheScanning = true;
    m_utilThread = std::thread([this]() {
        uint64_t bytes = directorySizeBytes(Config::kSgdbCacheDir, m_utilStop);
        {
            std::lock_guard<std::mutex> lk(m_utilMutex);
            m_pendingCacheBytes = bytes;
            m_pendingCacheReady = true;
        }
        m_utilBusy.store(false);
    });
}

void CocoonApp::startAsyncPingTest() {
    if (m_utilBusy.exchange(true)) {
        showToast("Another utility check is already running...", 1.8f);
        return;
    }
    if (m_utilThread.joinable()) m_utilThread.join();
    m_sysSet.pingTestResult = "Testing...";
    m_utilThread = std::thread([this]() {
        std::string res = SystemInfo::runPingTest(&m_utilStop);
        {
            std::lock_guard<std::mutex> lk(m_utilMutex);
            m_pendingPingResult = res;
            m_pendingUtilToast = "Internet Ping: " + res;
        }
        m_utilBusy.store(false);
    });
}

void CocoonApp::startAsyncSdBench() {
    if (m_utilBusy.exchange(true)) {
        showToast("Another utility check is already running...", 1.8f);
        return;
    }
    if (m_utilThread.joinable()) m_utilThread.join();
    m_sysSet.sdBenchResult = "Benchmarking 8 MiB...";
    m_utilThread = std::thread([this]() {
        std::string res = SystemInfo::runSdBenchmark(&m_utilStop);
        {
            std::lock_guard<std::mutex> lk(m_utilMutex);
            m_pendingSdBenchResult = res;
            m_pendingUtilToast = "microSD Speed: " + res;
        }
        m_utilBusy.store(false);
    });
}

void CocoonApp::startAsyncClockSync() {
    if (m_utilBusy.exchange(true)) {
        showToast("Another utility check is already running...", 1.8f);
        return;
    }
    if (m_utilThread.joinable()) m_utilThread.join();
    showToast("Syncing clock via HTTPS...", 2.0f);
    m_utilThread = std::thread([this]() {
        std::string msg;
        SystemInfo::syncClockFromHttps(msg, &m_utilStop);
        {
            std::lock_guard<std::mutex> lk(m_utilMutex);
            m_pendingUtilToast = msg;
        }
        m_utilBusy.store(false);
    });
}

// ═════════════════════════════════════════════════════════════════════════════
// SYSTEM SETTINGS INITIALIZATION & HARDWARE POLLING
// ═════════════════════════════════════════════════════════════════════════════

void CocoonApp::openSettings(int tab) {
    m_settingsOpen = true;
    m_settingsTab = std::clamp(tab, 0, kTabCount - 1);
    m_settingsCursor = 0;
    m_settingsScroll = 0;
    m_settingsFocusContent = true;
    refreshSystemSettingsCache();
    m_audio.play(SoundId::OpenModal);
}

void CocoonApp::refreshSystemSettingsCache() {
    auto& s = m_sysSet;

    // 1. Firmware, Model, Nickname, Mode
    SetSysFirmwareVersion fw{};
    if (R_SUCCEEDED(setsysGetFirmwareVersion(&fw)) && fw.display_version[0]) {
        s.firmware = std::string("HOS ") + fw.display_version;
    }
    SetSysProductModel pm = SetSysProductModel_Invalid;
    if (R_SUCCEEDED(setsysGetProductModel(&pm))) {
        s.modelName = modelLabel(pm);
    }
    SetSysDeviceNickName nick{};
    if (R_SUCCEEDED(setsysGetDeviceNickname(&nick)) && nick.nickname[0]) {
        s.nickname = nick.nickname;
    }
    SetSysSerialNumber ser{};
    if (R_SUCCEEDED(setsysGetSerialNumber(&ser)) && ser.number[0]) {
        std::string full(ser.number);
        if (full.size() > 6) s.serialPrefix = full.substr(0, 6) + "••••••";
        else s.serialPrefix = full;
    }
    s.docked = (appletGetOperationMode() == AppletOperationMode_Console);

    // 2. Controllers & Power Info
    s.joyLeftBatt = s.joyRightBatt = s.singleBatt = -1;
    s.joyLeftChg = s.joyRightChg = s.singleChg = false;
    u32 hhStyle = hidGetNpadStyleSet(HidNpadIdType_Handheld);
    u32 p1Style = hidGetNpadStyleSet(HidNpadIdType_No1);
    if (hhStyle != 0) {
        s.controllerSummary = "Handheld (Attached Joy-Con)";
        HidPowerInfo pl{}, pr{};
        hidGetNpadPowerInfoSplit(HidNpadIdType_Handheld, &pl, &pr);
        if (pl.is_powered) { s.joyLeftBatt = static_cast<int>(pl.battery_level); s.joyLeftChg = pl.is_charging; }
        if (pr.is_powered) { s.joyRightBatt = static_cast<int>(pr.battery_level); s.joyRightChg = pr.is_charging; }
    } else if (p1Style != 0) {
        if (p1Style & HidNpadStyleTag_NpadJoyDual) {
            s.controllerSummary = "Wireless Dual Joy-Con (P1)";
            HidPowerInfo pl{}, pr{};
            hidGetNpadPowerInfoSplit(HidNpadIdType_No1, &pl, &pr);
            if (pl.is_powered) { s.joyLeftBatt = static_cast<int>(pl.battery_level); s.joyLeftChg = pl.is_charging; }
            if (pr.is_powered) { s.joyRightBatt = static_cast<int>(pr.battery_level); s.joyRightChg = pr.is_charging; }
        } else if (p1Style & HidNpadStyleTag_NpadFullKey) {
            s.controllerSummary = "Pro Controller (P1)";
            HidPowerInfo pi{};
            hidGetNpadPowerInfoSingle(HidNpadIdType_No1, &pi);
            if (pi.is_powered) { s.singleBatt = static_cast<int>(pi.battery_level); s.singleChg = pi.is_charging; }
        } else {
            s.controllerSummary = "Wireless Controller (P1)";
            HidPowerInfo pi{};
            hidGetNpadPowerInfoSingle(HidNpadIdType_No1, &pi);
            if (pi.is_powered) { s.singleBatt = static_cast<int>(pi.battery_level); s.singleChg = pi.is_charging; }
        }
    } else {
        s.controllerSummary = "No External Controller";
    }

    bool flag = false;
    if (R_SUCCEEDED(setsysGetUsbFullKeyEnableFlag(&flag))) s.usbFullKey = flag;
    float vib = 1.0f;
    if (R_SUCCEEDED(setsysGetVibrationMasterVolume(&vib))) s.vibMasterVol = vib;
    if (R_SUCCEEDED(setsysGetNfcEnableFlag(&flag))) s.nfcEnabled = flag;
    SetSysTouchScreenMode tsm = SetSysTouchScreenMode_Standard;
    if (R_SUCCEEDED(setsysGetTouchScreenMode(&tsm))) s.touchScreenMode = static_cast<int>(tsm);

    // 3. Internet & Bluetooth
    if (R_SUCCEEDED(setsysGetWirelessLanEnableFlag(&flag))) s.wifiEnabled = flag;
    if (R_SUCCEEDED(setsysGetBluetoothEnableFlag(&flag)))   s.btEnabled = flag;
    u32 ip = 0;
    if (R_SUCCEEDED(nifmGetCurrentIpAddress(&ip)) && ip != 0) {
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u",
                      ip & 0xFFu, (ip >> 8) & 0xFFu, (ip >> 16) & 0xFFu, (ip >> 24) & 0xFFu);
        s.ipAddress = buf;
    } else {
        s.ipAddress = "Not Connected";
    }

    // 4. Display & Audio
    if (R_SUCCEEDED(lblInitialize())) {
        if (R_SUCCEEDED(lblIsAutoBrightnessControlEnabled(&flag))) s.autoBrightness = flag;
        lblExit();
    }
    SetSysBacklightSettings bl{};
    if (R_SUCCEEDED(setsysGetBacklightSettings(&bl))) {
        s.burnInReduction = (bl.auto_brightness_flags & 1u) != 0;
    }
    SetSysTvSettings tv{};
    if (R_SUCCEEDED(setsysGetTvSettings(&tv))) {
        s.tvResolution = std::clamp(static_cast<int>(tv.tv_resolution), 0, 3);
        s.rgbRange     = std::clamp(static_cast<int>(tv.rgb_range), 0, 2);
        s.tvMatchPower = (tv.flags & 1u) != 0;
    }
    uint32_t us = 0;
    if (cocoon::display::readTvUnderscan(us)) {
        s.tvUnderscan = std::clamp(static_cast<int>(us), 0, 20);
    }
    ColorSetId csid = ColorSetId_Light;
    if (R_SUCCEEDED(setsysGetColorSetId(&csid))) {
        s.systemDarkTheme = (csid == ColorSetId_Dark);
    }
    SetSysAudioOutputMode aom = SetSysAudioOutputMode_Unknown1;
    if (R_SUCCEEDED(setsysGetAudioOutputMode(SetSysAudioOutputModeTarget_Unknown0, &aom))) {
        s.audioOutputMode = std::clamp(static_cast<int>(aom), 0, 2);
    }
    if (R_SUCCEEDED(setsysGetSpeakerAutoMuteFlag(&flag))) s.speakerAutoMute = flag;

    // 5. Sleep Mode
    SetSysSleepSettings sl{};
    if (R_SUCCEEDED(setsysGetSleepSettings(&sl))) {
        s.handheldSleepPlan = std::clamp(static_cast<int>(sl.handheld_sleep_plan), 0, 5);
        s.consoleSleepPlan  = std::clamp(static_cast<int>(sl.console_sleep_plan), 0, 5);
        s.preventMediaSleep = (sl.flags & 1u) != 0;
        s.wakeOnAcChange    = (sl.flags & 2u) != 0;
    }

    // 6. Data & Storage (async SGDB directory scan — fixes M5 main-thread hitch!)
    struct statvfs st{};
    if (statvfs("sdmc:/", &st) == 0) {
        s.sdTotalBytes = static_cast<uint64_t>(st.f_blocks) * static_cast<uint64_t>(st.f_frsize);
        s.sdFreeBytes  = static_cast<uint64_t>(st.f_bavail) * static_cast<uint64_t>(st.f_frsize);
    }
    s64 nTot = 0, nFree = 0;
    if (R_SUCCEEDED(nsGetStorageSize(NcmStorageId_BuiltInUser, &nTot, &nFree))) {
        s.nandTotalBytes = nTot > 0 ? static_cast<uint64_t>(nTot) : 0;
        s.nandFreeBytes  = nFree > 0 ? static_cast<uint64_t>(nFree) : 0;
    }
    SetSysPrimaryAlbumStorage pas = SetSysPrimaryAlbumStorage_SdCard;
    if (R_SUCCEEDED(setsysGetPrimaryAlbumStorage(&pas))) {
        s.primaryAlbumStorage = static_cast<int>(pas);
    }
    s.hasExefsNsp = hasInstalledExefsNsp();
    startAsyncCacheSizeScan();
}

static std::vector<SettingRow> buildSettingsRows(
    int tab,
    const Config& cfg,
    const CocoonTheme& theme,
    const SystemInfo& sys,
    const MtpService& mtp,
    const SteamGridDbClient& sgdb,
    const LibraryManager& lib,
    const SystemSettingsCache& ss,
    const UpdaterService& updater)
{
    std::vector<SettingRow> rows;
    const auto upSnap = updater.snapshot();
    const bool upHighlight = (upSnap.state == UpdateState::UpdateAvailable ||
                              upSnap.state == UpdateState::Downloading ||
                              upSnap.state == UpdateState::Installing ||
                              upSnap.state == UpdateState::ReadyToReboot);
    if (tab == 0) {
        // ── Tab 0: Cocoon & Home ─────────────────────────────────────────────
        const auto mtpSnap = mtp.snapshot();
        std::string mtpVal = "Off";
        if (mtpSnap.active) {
            if (mtpSnap.op == MtpTransferOp::Receive && mtpSnap.totalBytes > 0) {
                int pct = static_cast<int>((mtpSnap.doneBytes * 100ULL) / mtpSnap.totalBytes);
                mtpVal = "RX " + std::to_string(std::clamp(pct, 0, 100)) + "%";
            } else if (mtpSnap.op == MtpTransferOp::Send && mtpSnap.totalBytes > 0) {
                int pct = static_cast<int>((mtpSnap.doneBytes * 100ULL) / mtpSnap.totalBytes);
                mtpVal = "TX " + std::to_string(std::clamp(pct, 0, 100)) + "%";
            } else if (mtpSnap.usbConnected) {
                mtpVal = "Connected";
            } else {
                mtpVal = "Waiting USB";
            }
        }
        const auto bulk = sgdb.bulkStatus();
        std::string bulkVal = bulk.active
            ? (std::to_string(bulk.done) + "/" + std::to_string(bulk.total) + " (Cancel)")
            : "Download Missing";
        const char* modeName = (cfg.visualMode == VisualMode::Light) ? "Light"
                             : (cfg.visualMode == VisualMode::Dark)  ? "Dark" : "Frosted Glass";
        const std::string packName = theme.activePack() ? theme.activePack()->name : "Default";

        std::string defUserLabel = "Ask on Launch";
        if (!cfg.defaultUserUidHex.empty()) {
            defUserLabel = "Locked Profile";
            for (const auto& u : sys.accounts()) {
                if (u.uidHex == cfg.defaultUserUidHex) {
                    defUserLabel = u.nickname;
                    break;
                }
            }
        }

        rows.push_back({SetId::MtpToggle,        "USB MTP (SD Card)",           mtpVal,                                              draw::icon::kUsb,      mtpSnap.active, false, false, false});
        rows.push_back({SetId::CheckUpdate,      "Chrysalis Update",            formatUpdaterValue(upSnap),                          updaterIcon(upSnap),   upHighlight,    false, false, false});
        rows.push_back({SetId::AutoCheckUpdates, "Auto-Check Updates on Boot",  cfg.autoCheckUpdates ? "On (GitHub)" : "Off",        draw::icon::kRefresh,  cfg.autoCheckUpdates, false, true, false});
        rows.push_back({SetId::FetchAllSgdb,     "Fetch All SGDB Art",          bulkVal,                                             draw::icon::kHeroView, bulk.active,    false, false, false});
        rows.push_back({SetId::VisualMode,     "Visual Mode",                 modeName,                                            draw::icon::kPalette,  false,          false, true,  false});
        rows.push_back({SetId::AutoDayNight,   "Auto Day / Night Theme",      cfg.autoDayNightTheme ? "On (7am–7pm)" : "Off",      draw::icon::kSun,      cfg.autoDayNightTheme, false, true, false});
        rows.push_back({SetId::ThemePack,      "SD Theme Pack",               packName,                                            draw::icon::kSparkle,  false,          false, true,  false});
        rows.push_back({SetId::HomeLayout,     "Home Layout",                 cfg.layoutMode == HomeLayoutMode::HeroShelf ? "Hero + Shelf" : "Full Grid", draw::icon::kGridView, false, false, true, false});
        rows.push_back({SetId::ShelfRows,      "Shelf Rows",                  cfg.shelfRows == 1 ? "1 Row" : "2 Rows",             draw::icon::kApps,     false,          false, true,  false});
        rows.push_back({SetId::SortMode,       "Sort Library",                sortModeLabel(cfg.sortMode),                         draw::icon::kSort,     false,          false, true,  false});
        if (!cfg.customOrder.empty() || !cfg.customFolderOrders.empty()) {
            rows.push_back({SetId::ResetCustomOrder, "Reset Custom Icon Order", "Restore default tile arrangement", draw::icon::kMove, false, false, false, false});
        }
        rows.push_back({SetId::WebBrowserApp,  "Web Browser Button",          browserChoiceLabel(cfg.preferredBrowser),            draw::icon::kBrowser,  false,          false, true,  false});
        rows.push_back({SetId::PortsRetroHome, "Ports & Retro on Home",       cfg.showPortsRetroOnHome ? "Shown in Hero/Home" : "Folders Only", draw::icon::kRetro, cfg.showPortsRetroOnHome, false, true, false});
        rows.push_back({SetId::HomebrewFolder, "Homebrew Folder",             cfg.showHomebrewFolder ? "Shown" : "Hidden",         draw::icon::kCode,     false,          false, true,  false});
        rows.push_back({SetId::ViewHidden,     "Hidden Titles",               cfg.hiddenKeys.empty() ? "None" : (std::to_string(cfg.hiddenKeys.size()) + " Hidden (Open)"), draw::icon::kHide, !cfg.hiddenKeys.empty(), false, false, false});
        rows.push_back({SetId::HeroQuality,    "Hero Decode Quality",         cfg.heroHighQuality ? "High (1280px)" : "Fast (640px)", draw::icon::kHeroView, false,       false, true,  false});
        rows.push_back({SetId::GiftWrap,       "3DS Gift Wrap New Installs",  cfg.giftWrapNewInstalls ? "On" : "Off",              draw::icon::kGift,     cfg.giftWrapNewInstalls, false, true, false});
        rows.push_back({SetId::LockScreen,     "Chrysalis Wake Lock Screen",  cfg.lockScreenEnabled ? "On" : "Off",                draw::icon::kLock,     cfg.lockScreenEnabled,   false, true, false});
        rows.push_back({SetId::SocTempPill,    "SoC Temp & GPU MHz Pill",     cfg.showSocTempPill ? "Shown in Top Bar" : "Off",    draw::icon::kSpeed,    cfg.showSocTempPill,     false, true, false});
        rows.push_back({SetId::DiscordRpc,     "Discord Rich Presence",       cfg.discordRpcEnabled ? "On (In-Game)" : "Off",      draw::icon::kCast,     cfg.discordRpcEnabled,   false, true, false});
        rows.push_back({SetId::DefaultUser,    "Default Launch Profile",      defUserLabel,                                        draw::icon::kPerson,   false,          false, true,  false});
        rows.push_back({SetId::AutoFetchSgdb,  "SGDB Auto-Browse",            cfg.autoFetchSgdb ? "On" : "Off (Cache Only)",       draw::icon::kRefresh,  false,          false, true,  false});
        rows.push_back({SetId::SetSgdbKey,     "SteamGridDB API Key",         cfg.sgdbApiKey.empty() ? "Not Set (Tap to Enter)" : "Configured ••••••", draw::icon::kKey, false, false, false, false});
        rows.push_back({SetId::SetRaUser,      "RetroAchievements User",      cfg.raUsername.empty() ? "Not Set (Tap to Enter)" : cfg.raUsername, draw::icon::kTrophy, false, false, false, false});
        rows.push_back({SetId::SetRaKey,       "RetroAchievements API Key",   cfg.raApiKey.empty() ? "Not Set (Tap to Enter)" : "Configured ••••••", draw::icon::kKey, false, false, false, false});
        rows.push_back({SetId::SyncRa,         "Sync RetroAchievements",      cfg.raUsername.empty() ? "Configure Above" : "Refresh Now", draw::icon::kRefresh, false, false, false, false});
        rows.push_back({SetId::RescanAll,      "Rescan Libraries",            "Switch / Tico / Themes / Album",                    draw::icon::kFolder,   false,          false, false, false});
    } else if (tab == 1) {
        // ── Tab 1: Controllers & Sensors ─────────────────────────────────────
        std::string vibStr = (ss.vibMasterVol < 0.05f) ? "Off"
                           : (ss.vibMasterVol < 0.75f) ? "Medium (50%)" : "Full (100%)";
        rows.push_back({SetId::CtrlTester,      "Test Input, Sticks & Rumble", "Open Live Tester",                               draw::icon::kGamepad,   true,  false, false, false});
        rows.push_back({SetId::FindControllers, "Find Controllers",            "Pulse Rumble 3× on All Pads",                    draw::icon::kVibration, false, false, false, false});
        rows.push_back({SetId::GripOrder,       "Change Grip / Order",         "Horizon Controller Applet",                      draw::icon::kGroup,     false, false, false, false});
        rows.push_back({SetId::KeyRemap,        "Change Button Mapping",       "Horizon Key Remapping",                          draw::icon::kTune,      false, false, false, false});
        rows.push_back({SetId::Vibration,       "Controller Vibration",        vibStr,                                           draw::icon::kVibration, ss.vibMasterVol > 0.05f, false, true, false});
        rows.push_back({SetId::ProWired,        "Pro Controller Wired Comm.",  ss.usbFullKey ? "On" : "Off",                     draw::icon::kUsb,       ss.usbFullKey, false, true, false});
        rows.push_back({SetId::NfcToggle,       "NFC (amiibo)",                ss.nfcEnabled ? "On" : "Off",                     draw::icon::kNfc,       ss.nfcEnabled, false, true, false});
        rows.push_back({SetId::TouchMode,       "Touch-Screen Sensitivity",    ss.touchScreenMode == 0 ? "Stylus" : "Standard",  draw::icon::kTouchApp,  false, false, true, false});
    } else if (tab == 2) {
        // ── Tab 2: Internet & Bluetooth ──────────────────────────────────────
        const auto& st = sys.status();
        std::string netStat = st.wifiConnected
            ? ("Connected  •  " + ss.ipAddress)
            : (ss.wifiEnabled ? "Scanning / Not Connected" : "Wireless Disabled");
        const bool airplane = (!ss.wifiEnabled && !ss.btEnabled);
        rows.push_back({SetId::NetStatus,      "Network Status",          netStat,                          st.wifiConnected ? draw::icon::kWifi : draw::icon::kWifiOff, st.wifiConnected, false, false, true});
        rows.push_back({SetId::NetConnect,     "Wi-Fi Network Setup",     "Open Horizon NetConnect",        draw::icon::kWifi,      false,          false, false, false});
        rows.push_back({SetId::WifiToggle,     "Wi-Fi (Wireless LAN)",    ss.wifiEnabled ? "On" : "Off",    draw::icon::kWifi,      ss.wifiEnabled, false, true,  false});
        rows.push_back({SetId::BtToggle,       "Bluetooth",               ss.btEnabled ? "On" : "Off",      draw::icon::kBluetooth, ss.btEnabled,   false, true,  false});
        rows.push_back({SetId::BtAudioScan,    "Bluetooth Audio Pairing", ss.btAudioDiscovering ? "Scanning (Tap to Stop)" : "Start Pairing Scan", draw::icon::kHeadset, ss.btAudioDiscovering, false, false, false});
        rows.push_back({SetId::AirplaneToggle, "Airplane Mode",           airplane ? "On" : "Off",          draw::icon::kAirplane,  airplane,       false, true,  false});
        rows.push_back({SetId::PingTest,       "Internet Ping Check",     ss.pingTestResult.empty() ? "Run Check" : ss.pingTestResult, draw::icon::kSpeed, false, false, false, false});
        rows.push_back({SetId::RefreshNet,     "Refresh Network Info",    "Re-poll IP & Signal",            draw::icon::kRefresh,   false,          false, false, false});
    } else if (tab == 3) {
        // ── Tab 3: Display & Audio ───────────────────────────────────────────
        char brBuf[16], sfxBuf[24], bgmBuf[24], usBuf[24];
        std::snprintf(brBuf, sizeof(brBuf), "%d%%", static_cast<int>(sys.status().brightness * 100.f + 0.5f));
        std::snprintf(sfxBuf, sizeof(sfxBuf), "%s %d%%", cfg.enableSfx ? "On" : "Off",
                      static_cast<int>(cfg.sfxVolume * 100.f + 0.5f));
        std::snprintf(bgmBuf, sizeof(bgmBuf), "%s %d%%", cfg.enableBgm ? "On" : "Off",
                      static_cast<int>(cfg.bgmVolume * 100.f + 0.5f));
        std::snprintf(usBuf, sizeof(usBuf), "%d%%", std::clamp(100 - ss.tvUnderscan, 80, 100));

        rows.push_back({SetId::Brightness,    "Screen Brightness",           brBuf,                                      draw::icon::kBrightness, false, false, true, false});
        rows.push_back({SetId::AutoBright,    "Auto-Brightness",             ss.autoBrightness ? "On" : "Off",           draw::icon::kSun,        ss.autoBrightness, false, true, false});
        rows.push_back({SetId::BurnIn,        "Screen Burn-In Reduction",    ss.burnInReduction ? "On" : "Off",          draw::icon::kBlur,       ss.burnInReduction, false, true, false});
        rows.push_back({SetId::SystemTheme,   "Horizon OS System Theme",     ss.systemDarkTheme ? "Basic Black" : "Basic White", draw::icon::kPalette, false, false, true, false});
        rows.push_back({SetId::TvRes,         "TV Resolution",               tvResLabel(ss.tvResolution),                draw::icon::kTv,         false, false, true, false});
        rows.push_back({SetId::TvUnderscan,   "Adjust TV Screen Size",       usBuf,                                      draw::icon::kFullscreen, false, false, true, false});
        rows.push_back({SetId::RgbRange,      "HDMI RGB Range",              rgbRangeLabel(ss.rgbRange),                 draw::icon::kPalette,    false, false, true, false});
        rows.push_back({SetId::TvPower,       "Match TV Power State",        ss.tvMatchPower ? "On" : "Off",             draw::icon::kPower,      ss.tvMatchPower, false, true, false});
        rows.push_back({SetId::AudioOut,      "TV Sound Output",             audioOutLabel(ss.audioOutputMode),          draw::icon::kVolume,     false, false, true, false});
        rows.push_back({SetId::HeadphoneMute, "Mute When Headphones Unplug", ss.speakerAutoMute ? "On" : "Off",          draw::icon::kHeadset,    ss.speakerAutoMute, false, true, false});
        rows.push_back({SetId::UiSfx,         "Chrysalis UI Sound Effects",  sfxBuf,                                     draw::icon::kVolume,     cfg.enableSfx, false, true, false});
        rows.push_back({SetId::HomeBgm,       "Chrysalis Home BGM (X: Skip)", bgmBuf,                                    draw::icon::kMusic,      cfg.enableBgm, false, true, false});
    } else if (tab == 4) {
        // ── Tab 4: Sleep Mode ────────────────────────────────────────────────
        rows.push_back({SetId::HandheldSleep,   "Auto-Sleep (Playing on Console)", handheldSleepLabel(ss.handheldSleepPlan), draw::icon::kBedtime,     false, false, true, false});
        rows.push_back({SetId::ConsoleSleep,    "Auto-Sleep (Connected to TV)",    consoleSleepLabel(ss.consoleSleepPlan),   draw::icon::kTv,          false, false, true, false});
        rows.push_back({SetId::MediaSleep,      "Suspend Auto-Sleep for Media",    ss.preventMediaSleep ? "On" : "Off",      draw::icon::kMusic,       ss.preventMediaSleep, false, true, false});
        rows.push_back({SetId::WakeAc,          "Wake When AC Adapter Unplugged",  ss.wakeOnAcChange ? "On" : "Off",         draw::icon::kBatteryChg,  ss.wakeOnAcChange, false, true, false});
        rows.push_back({SetId::SleepLockToggle, "Show Lock Screen on Wake",        cfg.lockScreenEnabled ? "On" : "Off",     draw::icon::kLock,        cfg.lockScreenEnabled, false, true, false});
        rows.push_back({SetId::SleepNow,        "Enter Sleep Mode Now",            "Put Console to Sleep",                   draw::icon::kMoon,        true,  false, false, false});
    } else if (tab == 5) {
        // ── Tab 5: Data & Storage ────────────────────────────────────────────
        std::string libSummary = std::to_string(lib.totalSwitchCount()) + " Switch  •  " +
                                 std::to_string(lib.totalTicoCount()) + " Tico  •  " +
                                 std::to_string(lib.totalHomebrewCount()) + " HB";
        std::string cacheSzStr = ss.sgdbCacheScanning
            ? "Scanning..."
            : LibraryManager::formatBytes(ss.sgdbCacheBytes);
        rows.push_back({SetId::AlbumStorage,  "Primary Album Save Location", ss.primaryAlbumStorage == 1 ? "microSD Card" : "System Memory", draw::icon::kPicnic, false, false, true, false});
        rows.push_back({SetId::LibSummary,    "Installed Library Summary",   libSummary,                                  draw::icon::kApps,     false, false, false, true});
        rows.push_back({SetId::SdBench,       "microSD Speed Benchmark",     ss.sdBenchResult.empty() ? "Run 8 MiB Test" : ss.sdBenchResult, draw::icon::kSpeed, false, false, false, false});
        rows.push_back({SetId::ClearArt,      "Clear Chrysalis SGDB Art Cache", cacheSzStr,                              draw::icon::kDelete,   false, true,  false, false});
        rows.push_back({SetId::RescanStorage, "Rescan Storage & Libraries",  "Refresh Free Space & Games",                draw::icon::kRefresh,  false, false, false, false});
    } else if (tab == 6) {
        // ── Tab 6: System & Power ────────────────────────────────────────────
        rows.push_back({SetId::SysCheckUpdate,  "Chrysalis Update (GitHub)",     formatUpdaterValue(upSnap),                updaterIcon(upSnap), upHighlight, false, false, false});
        rows.push_back({SetId::ClockFormat,     "Clock Format",                  cfg.use24HourClock ? "24-Hour" : "12-Hour", draw::icon::kClock,    false, false, true,  false});
        rows.push_back({SetId::SyncClockHttps,  "Sync Clock via Internet",       "Public HTTPS Time Sync",                   draw::icon::kRefresh,  false, false, false, false});
        rows.push_back({SetId::SetManualClock,  "Set Date & Time Manually",      "YYYY-MM-DD HH:MM",                         draw::icon::kEdit,     false, false, false, false});
        if (DaemonBridge::isQLaunchBuild()) {
            rows.push_back({SetId::NativeAlbum, "Horizon Native Album",          "Open System Album Applet",                 draw::icon::kPicnic,   false, false, false, false});
            rows.push_back({SetId::MiiEditor,   "Mii Editor",                    "Open System Mii Maker",                    draw::icon::kPerson,   false, false, false, false});
        }
        rows.push_back({SetId::SysSleepNow,     "Sleep Mode",                    "Put Switch to Sleep",                      draw::icon::kBedtime,  false, false, false, false});
        rows.push_back({SetId::RebootHekate,    "Reboot to Hekate",              "Erista Payload / Mariko RTC Menu",         draw::icon::kRestart,  true,  false, false, false});
        rows.push_back({SetId::RestartConsole,  "Restart Console",               "Reboot Horizon OS (AutoRCM-safe)",         draw::icon::kRefresh,  false, true,  false, false});
        rows.push_back({SetId::PowerOffConsole, "Power Off Console",             "Full Shutdown",                            draw::icon::kPower,    false, true,  false, false});
        if (DaemonBridge::isQLaunchBuild() || ss.hasExefsNsp) {
            rows.push_back({SetId::DisableCocoon, "Disable Custom HOME (Stock)", "Revert 0100000000001000 & Reboot",         draw::icon::kWarning,  false, true,  false, false});
        }
        if (!DaemonBridge::isQLaunchBuild()) {
            rows.push_back({SetId::ExitToHbMenu, "Exit Chrysalis",               "Return to Homebrew Menu",                  draw::icon::kBack,     false, false, false, false});
        }
    }
    return rows;
}

// ═════════════════════════════════════════════════════════════════════════════
// SYSTEM SETTINGS INPUT
// ═════════════════════════════════════════════════════════════════════════════

void CocoonApp::triggerChrysalisUpdateAction(bool forceReinstall) {
    const auto up = m_updater.snapshot();
    if (up.state == UpdateState::Checking) {
        showToast("Already checking GitHub for updates...", 2.0f);
        m_audio.play(SoundId::Back);
        return;
    }
    if (up.state == UpdateState::Installing) {
        showToast("Installing update — please do not power off!", 2.5f);
        m_audio.play(SoundId::Back);
        return;
    }
    if (up.state == UpdateState::Downloading) {
        m_updater.cancelDownload();
        showToast("Cancelling update download...", 2.0f);
        m_audio.play(SoundId::Back);
        return;
    }
    if (up.state == UpdateState::ReadyToReboot) {
        openConfirmModal(
            "Restart to Apply v" + up.latestVersion + "?",
            "Chrysalis v" + up.latestVersion + " is installed on your microSD card.\n\nReboot now to launch the updated HOME menu?",
            "Restart Now", false,
            [this]() {
                prepareSafePowerAction();
                if (DaemonBridge::isQLaunchBuild()) m_daemon.rebootConsole();
                else spsmShutdown(true);
            });
        return;
    }
    if (up.state == UpdateState::UpdateAvailable ||
        (forceReinstall && up.hasCheckedOnce && (!up.assetApiUrl.empty() || !up.assetBrowserUrl.empty()))) {
        if (m_lib.moveStatus().active) {
            showToast("Wait for software transfer to finish first!", 2.5f);
            m_audio.play(SoundId::Back);
            return;
        }
        std::string sizeStr;
        if (up.assetSize > 0) {
            char b[32]{};
            std::snprintf(b, sizeof(b), "%.1f MB", static_cast<double>(up.assetSize) / 1048576.0);
            sizeStr = b;
        }
        std::string title = forceReinstall
            ? ("Reinstall Chrysalis v" + up.latestVersion + "?")
            : ("Update to Chrysalis v" + up.latestVersion + "?");
        std::string body = "Current: v" + up.currentVersion + "  ->  Latest: v" + up.latestVersion;
        if (!sizeStr.empty()) body += "  (" + sizeStr + ")";
        body += "\n\nYour settings, accounts, music, themes & caches are preserved.";
        if (!up.releaseNotes.empty()) {
            body += "\n\n" + up.releaseNotes;
        }
        openConfirmModal(
            title, body,
            forceReinstall ? "Download & Reinstall" : "Download & Install",
            false,
            [this]() {
                if (m_mtp.snapshot().active) {
                    m_mtp.stop();
                    syncExternalConfigAfterMtp(false);
                }
                m_updateRebootPrompted = false;
                m_updater.startInstall();
                showToast("Downloading Chrysalis update from GitHub...", 2.6f);
            });
        return;
    }
    m_updateAvailNotified = false;
    m_updater.checkNow(true);
    showToast("Checking GitHub for Chrysalis updates...", 2.2f);
    m_audio.play(SoundId::Select);
}

void CocoonApp::handleSettingsInput(const NavDirs& nav, float dt) {
    auto& in = app().input();

    if (m_ctrlRumbleTimer > 0.f) {
        m_ctrlRumbleTimer -= dt;
        if (m_ctrlRumbleTimer <= 0.f) {
            m_ctrlRumbleTimer = 0.f;
            sendVibPulse(0, 0.f);
        }
    }

    if (in.isDown(nxui::Button::B) || in.isDown(nxui::Button::Plus)) {
        if (m_ctrlRumbleTimer > 0.f) {
            m_ctrlRumbleTimer = 0.f;
            sendVibPulse(0, 0.f);
        }
        m_settingsOpen = false;
        m_cfg.save();
        m_audio.play(SoundId::Back);
        return;
    }

    // L / R (and ZL / ZR) switch between the 7 System Settings tabs smoothly
    if (in.isDown(nxui::Button::L) || in.isDown(nxui::Button::ZL)) {
        m_settingsTab = (m_settingsTab + kTabCount - 1) % kTabCount;
        m_settingsCursor = 0;
        m_settingsScroll = 0;
        m_audio.play(SoundId::Tab);
        return;
    }
    if (in.isDown(nxui::Button::R) || in.isDown(nxui::Button::ZR)) {
        m_settingsTab = (m_settingsTab + 1) % kTabCount;
        m_settingsCursor = 0;
        m_settingsScroll = 0;
        m_audio.play(SoundId::Tab);
        return;
    }

    auto rows = buildSettingsRows(m_settingsTab, m_cfg, m_theme, m_sys, m_mtp, m_sgdb, m_lib, m_sysSet, m_updater);
    const int n = static_cast<int>(rows.size());
    if (n > 0) m_settingsCursor = std::clamp(m_settingsCursor, 0, n - 1);

    // Touch handling (tabs on left + rows on right)
    bool touchActivate = false;
    if (in.touchUp() && in.touchDuration() < 0.35f) {
        const float tx = in.touchX(), ty = in.touchY();
        for (int t = 0; t < kTabCount; ++t) {
            if (m_settingsTabRects[t].contains(tx, ty)) {
                m_settingsTab = t;
                m_settingsCursor = 0;
                m_settingsScroll = 0;
                m_audio.play(SoundId::Tab);
                return;
            }
        }
        for (size_t i = 0; i < m_settingsRowRects.size() && i < rows.size(); ++i) {
            if (m_settingsRowRects[i].width > 0.f && m_settingsRowRects[i].contains(tx, ty)) {
                m_settingsCursor = static_cast<int>(i);
                touchActivate = true;
                break;
            }
        }
    }

    if (n > 0) {
        if (nav.up) {
            m_settingsCursor = (m_settingsCursor + n - 1) % n;
            m_audio.play(SoundId::Move);
            return;
        }
        if (nav.down) {
            m_settingsCursor = (m_settingsCursor + 1) % n;
            m_audio.play(SoundId::Move);
            return;
        }
    }
    if (n == 0) return;

    const SetId act = rows[m_settingsCursor].id;

    // [X] on Home BGM row skips BGM track; [X] on Update row force-reinstalls latest GitHub release
    if (in.isDown(nxui::Button::X) && act == SetId::HomeBgm) {
        std::string track = m_audio.nextTrack();
        if (!track.empty()) showToast("Now Playing: " + track, 2.0f);
        return;
    }
    if (in.isDown(nxui::Button::X) && (act == SetId::CheckUpdate || act == SetId::SysCheckUpdate)) {
        triggerChrysalisUpdateAction(true);
        return;
    }

    const int delta = nav.right ? 1 : (nav.left ? -1 : 0);
    const bool pressA = in.isDown(nxui::Button::A) || touchActivate;
    if (!pressA && delta == 0) return;

    const int step = delta != 0 ? delta : 1;

    switch (act) {
        // ── Tab 0: Cocoon & Home ─────────────────────────────────────────────
        case SetId::MtpToggle: {
            if (!pressA) return;
            if (m_updater.isInstalling()) {
                showToast("Wait for Chrysalis update to finish installing!", 2.5f);
                m_audio.play(SoundId::Back);
                return;
            }
            bool on = m_mtp.toggle();
            m_audio.play(on ? SoundId::ToggleOn : SoundId::ToggleOff);
            if (on) showToast("USB MTP Active — plug Switch into PC!", 2.4f);
            else {
                const bool reloaded = syncExternalConfigAfterMtp(true);
                auto snap = m_mtp.snapshot();
                if (!snap.errorText.empty()) {
                    showToast(snap.errorText, 2.2f);
                } else if (reloaded) {
                    showToast("USB MTP Stopped — Config reloaded from SD!", 2.4f);
                } else {
                    showToast("USB MTP Stopped", 2.2f);
                }
            }
            return;
        }
        case SetId::CheckUpdate:
        case SetId::SysCheckUpdate: {
            if (!pressA) return;
            triggerChrysalisUpdateAction(false);
            return;
        }
        case SetId::AutoCheckUpdates: {
            m_cfg.autoCheckUpdates = !m_cfg.autoCheckUpdates;
            m_audio.play(m_cfg.autoCheckUpdates ? SoundId::ToggleOn : SoundId::ToggleOff);
            m_cfg.save();
            showToast(m_cfg.autoCheckUpdates ? "Auto-check updates on launch enabled" : "Auto-check updates disabled", 2.0f);
            return;
        }
        case SetId::FetchAllSgdb: {
            if (!pressA) return;
            auto st = m_sgdb.bulkStatus();
            if (st.active) {
                m_sgdb.cancelFetchAll();
                showToast("Cancelled SteamGridDB bulk download", 2.0f);
            } else {
                auto targets = m_lib.allArtTargets();
                m_sgdb.startFetchAll(std::move(targets));
                showToast("Downloading missing SteamGridDB Heroes & Logos...", 2.5f);
            }
            m_audio.play(SoundId::Select);
            return;
        }
        case SetId::VisualMode: {
            int m = (static_cast<int>(m_cfg.visualMode) + step + 3) % 3;
            m_cfg.visualMode = static_cast<VisualMode>(m);
            m_cfg.autoDayNightTheme = false; // Manual pick overrides auto schedule
            m_theme.apply(m_cfg.visualMode, m_cfg.activeThemePack, app().gpu(), app().renderer());
            m_audio.play(SoundId::Select);
            m_cfg.save();
            return;
        }
        case SetId::AutoDayNight:
            m_cfg.autoDayNightTheme = !m_cfg.autoDayNightTheme;
            m_lastAutoThemeHour = -1;
            if (m_cfg.autoDayNightTheme) updateAutoDayNightTheme();
            m_audio.play(m_cfg.autoDayNightTheme ? SoundId::ToggleOn : SoundId::ToggleOff);
            m_cfg.save();
            return;
        case SetId::ThemePack:
            cycleThemePack(step);
            m_audio.play(SoundId::Select);
            return;
        case SetId::HomeLayout:
            m_cfg.layoutMode = (m_cfg.layoutMode == HomeLayoutMode::HeroShelf)
                                   ? HomeLayoutMode::FullGrid : HomeLayoutMode::HeroShelf;
            m_audio.play(SoundId::Select);
            m_cfg.save();
            return;
        case SetId::ShelfRows:
            m_cfg.shelfRows = (m_cfg.shelfRows == 1) ? 2 : 1;
            m_audio.play(SoundId::Select);
            m_cfg.save();
            return;
        case SetId::SortMode: {
            int sm = (static_cast<int>(m_cfg.sortMode) + step + 5) % 5;
            m_cfg.sortMode = static_cast<SortMode>(sm);
            rebuildVisibleList(true);
            m_audio.play(SoundId::Select);
            m_cfg.save();
            return;
        }
        case SetId::ResetCustomOrder:
            if (!pressA) return;
            openConfirmModal(
                "Reset Custom Icon Order?",
                "Clear your saved manual icon positions on Home and inside folders?\n\nYou can reorder icons anytime by holding A (or long-pressing) on any tile.",
                "Reset Order", true,
                [this]() {
                    m_cfg.customOrder.clear();
                    m_cfg.customFolderOrders.clear();
                    if (m_cfg.sortMode == SortMode::Custom) {
                        m_cfg.sortMode = SortMode::LastPlayed;
                    }
                    m_cfg.save();
                    rebuildVisibleList(true);
                    showToast("Custom icon order reset", 2.0f);
                    m_audio.play(SoundId::Select);
                });
            return;
        case SetId::WebBrowserApp: {
            int bc = (static_cast<int>(m_cfg.preferredBrowser) + step + 6) % 6;
            m_cfg.preferredBrowser = static_cast<BrowserChoice>(bc);
            showToast(std::string("Web Browser button: ") + browserChoiceLabel(m_cfg.preferredBrowser), 2.0f);
            m_audio.play(SoundId::Select);
            m_cfg.save();
            return;
        }
        case SetId::PortsRetroHome:
            m_cfg.showPortsRetroOnHome = !m_cfg.showPortsRetroOnHome;
            rebuildVisibleList(true);
            showToast(m_cfg.showPortsRetroOnHome
                          ? "Ports & Retro games now appear on Home / Hero View"
                          : "Ports & Retro games kept inside Folders only", 2.2f);
            m_audio.play(m_cfg.showPortsRetroOnHome ? SoundId::ToggleOn : SoundId::ToggleOff);
            m_cfg.save();
            return;
        case SetId::HomebrewFolder:
            m_cfg.showHomebrewFolder = !m_cfg.showHomebrewFolder;
            if (m_cfg.showHomebrewFolder) m_lib.startScan(m_cfg);
            rebuildVisibleList(true);
            m_audio.play(m_cfg.showHomebrewFolder ? SoundId::ToggleOn : SoundId::ToggleOff);
            m_cfg.save();
            return;
        case SetId::ViewHidden:
            if (!pressA) return;
            if (m_cfg.hiddenKeys.empty()) {
                showToast("No hidden titles", 1.8f);
                m_audio.play(SoundId::Back);
                return;
            }
            m_activeFolder = "hidden";
            m_searchQuery.clear();
            m_settingsOpen = false;
            m_screen = ActiveScreen::Home;
            m_dockFocused = false;
            rebuildVisibleList(false);
            m_audio.play(SoundId::Select);
            return;
        case SetId::HeroQuality:
            m_cfg.heroHighQuality = !m_cfg.heroHighQuality;
            m_sgdb.setHighQuality(m_cfg.heroHighQuality);
            m_lastArtKey.clear();
            m_audio.play(SoundId::Select);
            m_cfg.save();
            return;
        case SetId::GiftWrap:
            m_cfg.giftWrapNewInstalls = !m_cfg.giftWrapNewInstalls;
            m_audio.play(m_cfg.giftWrapNewInstalls ? SoundId::ToggleOn : SoundId::ToggleOff);
            m_cfg.save();
            return;
        case SetId::LockScreen:
        case SetId::SleepLockToggle:
            m_cfg.lockScreenEnabled = !m_cfg.lockScreenEnabled;
            m_daemon.setLockScreenConfig(m_cfg.lockScreenEnabled);
            m_audio.play(m_cfg.lockScreenEnabled ? SoundId::ToggleOn : SoundId::ToggleOff);
            m_cfg.save();
            return;
        case SetId::SocTempPill:
            m_cfg.showSocTempPill = !m_cfg.showSocTempPill;
            m_audio.play(m_cfg.showSocTempPill ? SoundId::ToggleOn : SoundId::ToggleOff);
            m_cfg.save();
            return;
        case SetId::DiscordRpc:
            m_cfg.discordRpcEnabled = !m_cfg.discordRpcEnabled;
            m_cfg.save();
            m_social.updateConfig(m_cfg);
            showToast(m_cfg.discordRpcEnabled
                          ? "Discord Rich Presence Enabled (shows Playing status in-game)"
                          : "Discord Rich Presence Disabled", 2.4f);
            m_audio.play(m_cfg.discordRpcEnabled ? SoundId::ToggleOn : SoundId::ToggleOff);
            return;
        case SetId::DefaultUser: {
            const auto& accs = m_sys.accounts();
            if (accs.empty()) return;
            // Index 0 = Ask Every Time, 1..N = accounts[i-1]
            int cur = 0;
            if (!m_cfg.defaultUserUidHex.empty()) {
                for (size_t i = 0; i < accs.size(); ++i) {
                    if (accs[i].uidHex == m_cfg.defaultUserUidHex) {
                        cur = static_cast<int>(i) + 1;
                        break;
                    }
                }
            }
            const int total = static_cast<int>(accs.size()) + 1;
            int next = (cur + step + total) % total;
            if (next == 0) {
                m_cfg.defaultUserUidHex.clear();
            } else {
                m_cfg.defaultUserUidHex = accs[next - 1].uidHex;
                m_sys.setActiveAccount(next - 1);
            }
            m_audio.play(SoundId::Select);
            m_cfg.save();
            return;
        }
        case SetId::AutoFetchSgdb:
            m_cfg.autoFetchSgdb = !m_cfg.autoFetchSgdb;
            m_sgdb.setOptions(m_cfg.sgdbApiKey, m_cfg.autoFetchSgdb);
            m_audio.play(m_cfg.autoFetchSgdb ? SoundId::ToggleOn : SoundId::ToggleOff);
            m_cfg.save();
            return;
        case SetId::SetSgdbKey:
            if (pressA) {
                openKeyboard("SteamGridDB API Key", [this](const std::string& v) {
                    m_cfg.sgdbApiKey = v;
                    m_cfg.save();
                    m_sgdb.setOptions(m_cfg.sgdbApiKey, m_cfg.autoFetchSgdb);
                    showToast(v.empty() ? "SteamGridDB API key cleared" : "SteamGridDB API key saved!", 2.2f);
                }, true);
                m_kbdText = m_cfg.sgdbApiKey;
            }
            return;
        case SetId::SetRaUser:
            if (pressA) {
                openKeyboard("RetroAchievements Username", [this](const std::string& v) {
                    m_cfg.raUsername = v;
                    m_cfg.save();
                    m_ra.shutdown();
                    m_ra.initialize(m_cfg.raUsername, m_cfg.raApiKey);
                    m_social.updateConfig(m_cfg);
                    showToast(v.empty() ? "RetroAchievements username cleared" : "RetroAchievements username updated", 2.0f);
                }, true);
                m_kbdText = m_cfg.raUsername;
            }
            return;
        case SetId::SetRaKey:
            if (pressA) {
                openKeyboard("RetroAchievements Web API Key", [this](const std::string& v) {
                    m_cfg.raApiKey = v;
                    m_cfg.save();
                    m_ra.shutdown();
                    m_ra.initialize(m_cfg.raUsername, m_cfg.raApiKey);
                    m_social.updateConfig(m_cfg);
                    showToast(v.empty() ? "RA API key cleared" : "RetroAchievements API key saved!", 2.2f);
                }, true);
                m_kbdText = m_cfg.raApiKey;
            }
            return;
        case SetId::SyncRa:
            if (pressA) {
                m_ra.refreshUserSummary();
                showToast("Refreshing RetroAchievements...", 2.0f);
                m_audio.play(SoundId::Select);
            }
            return;
        case SetId::RescanAll:
            if (pressA) {
                m_theme.scanPacks();
                m_theme.apply(m_cfg.visualMode, m_cfg.activeThemePack, app().gpu(), app().renderer());
                m_lib.startScan(m_cfg);
                m_album.startScan();
                showToast("Rescanning Switch, Tico, Themes & Album...", 2.2f);
                m_audio.play(SoundId::Select);
            }
            return;

        // ── Tab 1: Controllers & Sensors ─────────────────────────────────────
        case SetId::CtrlTester:
            if (pressA) openControllerTester();
            return;
        case SetId::FindControllers:
            if (pressA) {
                if (!m_utilBusy.exchange(true)) {
                    if (m_utilThread.joinable()) m_utilThread.join();
                    showToast("Pulsing HD Rumble on all paired controllers...", 1.8f);
                    m_audio.play(SoundId::Select);
                    m_utilThread = std::thread([this]() {
                        switchu::findControllers();
                        m_utilBusy.store(false);
                    });
                }
            }
            return;
        case SetId::GripOrder: {
            if (!pressA) return;
            if (DaemonBridge::isQLaunchBuild()) {
                m_audio.play(SoundId::Select);
                if (m_daemon.launchControllers()) {
                    app().requestExit();
                } else {
                    showToast("Failed to launch Controllers applet", 2.4f);
                }
                return;
            }
            AppletType at = appletGetAppletType();
            if (at != AppletType_Application && at != AppletType_SystemApplication) {
                showToast("Launch via Title Takeover or QLaunch for Grip Applet", 3.0f);
                m_audio.play(SoundId::Back);
                return;
            }
            HidLaControllerSupportArg arg{};
            hidLaCreateControllerSupportArg(&arg);
            arg.hdr.player_count_max = 4;
            arg.hdr.enable_take_over_connection = 1;
            HidLaControllerSupportResultInfo res{};
            Result rc = hidLaShowControllerSupport(&res, &arg);
            refreshSystemSettingsCache();
            showToast(R_SUCCEEDED(rc) ? "Controller Grip / Order Updated" : "Controller Support closed", 2.0f);
            m_audio.play(SoundId::Select);
            return;
        }
        case SetId::KeyRemap: {
            if (!pressA) return;
            if (DaemonBridge::isQLaunchBuild()) {
                m_audio.play(SoundId::Select);
                if (m_daemon.launchControllerRemapping()) {
                    app().requestExit();
                } else {
                    showToast("Failed to launch Key Remapping applet", 2.4f);
                }
                return;
            }
            AppletType at = appletGetAppletType();
            if (at != AppletType_Application && at != AppletType_SystemApplication) {
                showToast("Launch via Title Takeover or QLaunch for Key Remapping", 3.0f);
                m_audio.play(SoundId::Back);
                return;
            }
            HidLaControllerKeyRemappingArg arg{};
            hidLaCreateControllerKeyRemappingArg(&arg);
            Result rc = hidLaShowControllerKeyRemappingForSystem(&arg, HidLaControllerSupportCaller_System);
            showToast(R_SUCCEEDED(rc) ? "Button Remapping Updated" : "Key Remapping requires QLaunch privilege", 2.4f);
            m_audio.play(SoundId::Select);
            return;
        }
        case SetId::Vibration: {
            int lvl = (m_sysSet.vibMasterVol < 0.05f) ? 0 : (m_sysSet.vibMasterVol < 0.75f ? 1 : 2);
            lvl = (lvl + step + 3) % 3;
            float nv = (lvl == 0) ? 0.0f : (lvl == 1 ? 0.5f : 1.0f);
            if (R_SUCCEEDED(setsysSetVibrationMasterVolume(nv))) {
                m_sysSet.vibMasterVol = nv;
                if (nv > 0.f) {
                    sendVibPulse(0, 0.35f * nv);
                    m_ctrlRumbleTimer = 0.14f;
                }
                m_audio.play(nv > 0.f ? SoundId::ToggleOn : SoundId::ToggleOff);
            } else {
                showToast("Unable to update vibration setting", 2.0f);
            }
            return;
        }
        case SetId::ProWired: {
            bool nv = !m_sysSet.usbFullKey;
            Result rc1 = setsysSetUsbFullKeyEnableFlag(nv);
            Result rc2 = MAKERESULT(Module_Libnx, 1);
            if (R_SUCCEEDED(hidsysInitialize())) {
                rc2 = hidsysEnableUsbFullKeyController(nv);
                hidsysExit();
            }
            if (R_SUCCEEDED(rc1) || R_SUCCEEDED(rc2)) {
                m_sysSet.usbFullKey = nv;
                m_audio.play(nv ? SoundId::ToggleOn : SoundId::ToggleOff);
            } else {
                showToast("Failed to update Pro Controller Wired setting", 2.0f);
            }
            return;
        }
        case SetId::NfcToggle: {
            bool nv = !m_sysSet.nfcEnabled;
            if (R_SUCCEEDED(setsysSetNfcEnableFlag(nv))) {
                m_sysSet.nfcEnabled = nv;
                m_audio.play(nv ? SoundId::ToggleOn : SoundId::ToggleOff);
            }
            return;
        }
        case SetId::TouchMode: {
            SetSysTouchScreenMode nm = (m_sysSet.touchScreenMode == 0)
                ? SetSysTouchScreenMode_Standard : SetSysTouchScreenMode_Stylus;
            if (R_SUCCEEDED(setsysSetTouchScreenMode(nm))) {
                m_sysSet.touchScreenMode = static_cast<int>(nm);
                m_audio.play(SoundId::Select);
            }
            return;
        }

        // ── Tab 2: Internet & Bluetooth ──────────────────────────────────────
        case SetId::NetConnect:
            if (!pressA) return;
            if (DaemonBridge::isQLaunchBuild()) {
                m_audio.play(SoundId::Select);
                if (m_daemon.launchNetConnect()) {
                    app().requestExit();
                } else {
                    showToast("Failed to launch NetConnect applet", 2.4f);
                }
            } else {
                showToast("Wi-Fi NetConnect Applet opens automatically when running as QLaunch HOME", 2.8f);
                m_audio.play(SoundId::Back);
            }
            return;
        case SetId::WifiToggle: {
            bool nv = !m_sysSet.wifiEnabled;
            if (R_SUCCEEDED(setsysSetWirelessLanEnableFlag(nv))) {
                m_sysSet.wifiEnabled = nv;
                showToast(nv ? "Wi-Fi Enabled" : "Wi-Fi Disabled", 1.8f);
                m_audio.play(nv ? SoundId::ToggleOn : SoundId::ToggleOff);
            }
            return;
        }
        case SetId::BtToggle: {
            bool nv = !m_sysSet.btEnabled;
            if (R_SUCCEEDED(setsysSetBluetoothEnableFlag(nv))) {
                m_sysSet.btEnabled = nv;
                showToast(nv ? "Bluetooth Enabled" : "Bluetooth Disabled", 1.8f);
                m_audio.play(nv ? SoundId::ToggleOn : SoundId::ToggleOff);
            }
            return;
        }
        case SetId::BtAudioScan:
            if (!pressA) return;
            if (DaemonBridge::isQLaunchBuild()) {
                m_sysSet.btAudioDiscovering = !m_sysSet.btAudioDiscovering;
                m_daemon.setBluetoothAudioDiscovering(m_sysSet.btAudioDiscovering);
                showToast(m_sysSet.btAudioDiscovering
                              ? "Bluetooth Audio discovery active — put headphones in pairing mode"
                              : "Bluetooth Audio discovery stopped", 2.6f);
                m_audio.play(m_sysSet.btAudioDiscovering ? SoundId::ToggleOn : SoundId::ToggleOff);
            } else {
                showToast("Bluetooth Audio pairing requires QLaunch daemon mode", 2.6f);
                m_audio.play(SoundId::Back);
            }
            return;
        case SetId::AirplaneToggle: {
            bool airplaneOn = (!m_sysSet.wifiEnabled && !m_sysSet.btEnabled);
            bool enableRadios = airplaneOn;
            setsysSetWirelessLanEnableFlag(enableRadios);
            setsysSetBluetoothEnableFlag(enableRadios);
            m_sysSet.wifiEnabled = enableRadios;
            m_sysSet.btEnabled = enableRadios;
            showToast(enableRadios ? "Airplane Mode Off" : "Airplane Mode On", 1.8f);
            m_audio.play(enableRadios ? SoundId::ToggleOff : SoundId::ToggleOn);
            return;
        }
        case SetId::PingTest:
            if (pressA) {
                startAsyncPingTest();
                m_audio.play(SoundId::Select);
            }
            return;
        case SetId::RefreshNet:
            if (pressA) {
                refreshSystemSettingsCache();
                showToast("Network status refreshed", 1.6f);
                m_audio.play(SoundId::Select);
            }
            return;

        // ── Tab 3: Display & Audio ───────────────────────────────────────────
        case SetId::Brightness: {
            float nb = std::clamp(m_sys.status().brightness + step * 0.1f, 0.05f, 1.0f);
            if (DaemonBridge::isQLaunchBuild()) m_daemon.setBrightness(nb);
            m_sys.setBrightness(nb);
            m_audio.play(step > 0 ? SoundId::SliderUp : SoundId::SliderDown);
            return;
        }
        case SetId::AutoBright: {
            bool nv = !m_sysSet.autoBrightness;
            Result rc = MAKERESULT(Module_Libnx, 1);
            if (R_SUCCEEDED(lblInitialize())) {
                rc = nv ? lblEnableAutoBrightnessControl() : lblDisableAutoBrightnessControl();
                lblExit();
            }
            if (R_SUCCEEDED(rc)) {
                m_sysSet.autoBrightness = nv;
                m_audio.play(nv ? SoundId::ToggleOn : SoundId::ToggleOff);
            }
            return;
        }
        case SetId::BurnIn: {
            SetSysBacklightSettings bl{};
            if (R_SUCCEEDED(setsysGetBacklightSettings(&bl))) {
                bl.auto_brightness_flags ^= 1u;
                if (R_SUCCEEDED(setsysSetBacklightSettings(&bl))) {
                    m_sysSet.burnInReduction = (bl.auto_brightness_flags & 1u) != 0;
                    m_audio.play(m_sysSet.burnInReduction ? SoundId::ToggleOn : SoundId::ToggleOff);
                }
            }
            return;
        }
        case SetId::SystemTheme: {
            bool dark = !m_sysSet.systemDarkTheme;
            if (R_SUCCEEDED(setsysSetColorSetId(dark ? ColorSetId_Dark : ColorSetId_Light))) {
                m_sysSet.systemDarkTheme = dark;
                m_audio.play(SoundId::Select);
                showToast(dark ? "Horizon System Theme: Basic Black" : "Horizon System Theme: Basic White", 2.0f);
            }
            return;
        }
        case SetId::TvRes: {
            SetSysTvSettings tv{};
            if (R_SUCCEEDED(setsysGetTvSettings(&tv))) {
                tv.tv_resolution = (m_sysSet.tvResolution + step + 4) % 4;
                if (R_SUCCEEDED(setsysSetTvSettings(&tv))) {
                    m_sysSet.tvResolution = tv.tv_resolution;
                    cocoon::display::notifyOmmTvSettingsChanged();
                    m_audio.play(SoundId::Select);
                }
            }
            return;
        }
        case SetId::TvUnderscan: {
            // Left reduces size (increases underscan), Right increases size (decreases underscan)
            int nu = std::clamp(m_sysSet.tvUnderscan - step, 0, 20);
            if (cocoon::display::setTvUnderscanAndApply(static_cast<uint32_t>(nu))) {
                m_sysSet.tvUnderscan = nu;
                m_audio.play(step > 0 ? SoundId::SliderUp : SoundId::SliderDown);
            }
            return;
        }
        case SetId::RgbRange: {
            SetSysTvSettings tv{};
            if (R_SUCCEEDED(setsysGetTvSettings(&tv))) {
                tv.rgb_range = (m_sysSet.rgbRange + step + 3) % 3;
                if (R_SUCCEEDED(setsysSetTvSettings(&tv))) {
                    m_sysSet.rgbRange = tv.rgb_range;
                    cocoon::display::notifyOmmTvSettingsChanged();
                    m_audio.play(SoundId::Select);
                }
            }
            return;
        }
        case SetId::TvPower: {
            SetSysTvSettings tv{};
            if (R_SUCCEEDED(setsysGetTvSettings(&tv))) {
                tv.flags ^= 1u;
                if (R_SUCCEEDED(setsysSetTvSettings(&tv))) {
                    m_sysSet.tvMatchPower = (tv.flags & 1u) != 0;
                    m_audio.play(m_sysSet.tvMatchPower ? SoundId::ToggleOn : SoundId::ToggleOff);
                }
            }
            return;
        }
        case SetId::AudioOut: {
            int nm = (m_sysSet.audioOutputMode + step + 3) % 3;
            if (R_SUCCEEDED(setsysSetAudioOutputMode(
                    SetSysAudioOutputModeTarget_Unknown0, static_cast<SetSysAudioOutputMode>(nm)))) {
                m_sysSet.audioOutputMode = nm;
                m_audio.play(SoundId::Select);
            }
            return;
        }
        case SetId::HeadphoneMute: {
            bool nv = !m_sysSet.speakerAutoMute;
            if (R_SUCCEEDED(setsysSetSpeakerAutoMuteFlag(nv))) {
                m_sysSet.speakerAutoMute = nv;
                m_audio.play(nv ? SoundId::ToggleOn : SoundId::ToggleOff);
            }
            return;
        }
        case SetId::UiSfx:
            if (pressA && delta == 0) {
                m_cfg.enableSfx = !m_cfg.enableSfx;
                m_audio.setVolumes(m_cfg.enableSfx, m_cfg.sfxVolume, m_cfg.enableBgm, m_cfg.bgmVolume);
                m_audio.play(m_cfg.enableSfx ? SoundId::ToggleOn : SoundId::ToggleOff);
            } else {
                m_cfg.sfxVolume = std::clamp(m_cfg.sfxVolume + step * 0.1f, 0.f, 1.f);
                m_audio.setVolumes(m_cfg.enableSfx, m_cfg.sfxVolume, m_cfg.enableBgm, m_cfg.bgmVolume);
                m_audio.play(step > 0 ? SoundId::SliderUp : SoundId::SliderDown);
            }
            m_cfg.save();
            return;
        case SetId::HomeBgm:
            if (pressA && delta == 0) {
                m_cfg.enableBgm = !m_cfg.enableBgm;
                m_audio.setVolumes(m_cfg.enableSfx, m_cfg.sfxVolume, m_cfg.enableBgm, m_cfg.bgmVolume);
                m_audio.play(m_cfg.enableBgm ? SoundId::ToggleOn : SoundId::ToggleOff);
            } else {
                m_cfg.bgmVolume = std::clamp(m_cfg.bgmVolume + step * 0.1f, 0.f, 1.f);
                m_audio.setVolumes(m_cfg.enableSfx, m_cfg.sfxVolume, m_cfg.enableBgm, m_cfg.bgmVolume);
                m_audio.play(step > 0 ? SoundId::SliderUp : SoundId::SliderDown);
            }
            m_cfg.save();
            return;

        // ── Tab 4: Sleep Mode ────────────────────────────────────────────────
        case SetId::HandheldSleep: {
            SetSysSleepSettings sl{};
            if (R_SUCCEEDED(setsysGetSleepSettings(&sl))) {
                sl.handheld_sleep_plan = (m_sysSet.handheldSleepPlan + step + 6) % 6;
                if (R_SUCCEEDED(setsysSetSleepSettings(&sl))) {
                    m_sysSet.handheldSleepPlan = sl.handheld_sleep_plan;
                    m_audio.play(SoundId::Select);
                }
            }
            return;
        }
        case SetId::ConsoleSleep: {
            SetSysSleepSettings sl{};
            if (R_SUCCEEDED(setsysGetSleepSettings(&sl))) {
                sl.console_sleep_plan = (m_sysSet.consoleSleepPlan + step + 6) % 6;
                if (R_SUCCEEDED(setsysSetSleepSettings(&sl))) {
                    m_sysSet.consoleSleepPlan = sl.console_sleep_plan;
                    m_audio.play(SoundId::Select);
                }
            }
            return;
        }
        case SetId::MediaSleep: {
            SetSysSleepSettings sl{};
            if (R_SUCCEEDED(setsysGetSleepSettings(&sl))) {
                sl.flags ^= 1u;
                if (R_SUCCEEDED(setsysSetSleepSettings(&sl))) {
                    m_sysSet.preventMediaSleep = (sl.flags & 1u) != 0;
                    m_audio.play(m_sysSet.preventMediaSleep ? SoundId::ToggleOn : SoundId::ToggleOff);
                }
            }
            return;
        }
        case SetId::WakeAc: {
            SetSysSleepSettings sl{};
            if (R_SUCCEEDED(setsysGetSleepSettings(&sl))) {
                sl.flags ^= 2u;
                if (R_SUCCEEDED(setsysSetSleepSettings(&sl))) {
                    m_sysSet.wakeOnAcChange = (sl.flags & 2u) != 0;
                    m_audio.play(m_sysSet.wakeOnAcChange ? SoundId::ToggleOn : SoundId::ToggleOff);
                }
            }
            return;
        }
        case SetId::SleepNow:
        case SetId::SysSleepNow:
            if (pressA) {
                m_audio.play(SoundId::Select);
                prepareForSleep();
                if (DaemonBridge::isQLaunchBuild()) m_daemon.enterSleep();
                else appletRequestToSleep();
            }
            return;

        // ── Tab 5: Data & Storage ────────────────────────────────────────────
        case SetId::AlbumStorage: {
            SetSysPrimaryAlbumStorage np = (m_sysSet.primaryAlbumStorage == 1)
                ? SetSysPrimaryAlbumStorage_Nand : SetSysPrimaryAlbumStorage_SdCard;
            if (R_SUCCEEDED(setsysSetPrimaryAlbumStorage(np))) {
                m_sysSet.primaryAlbumStorage = static_cast<int>(np);
                m_audio.play(SoundId::Select);
            }
            return;
        }
        case SetId::SdBench:
            if (pressA) {
                startAsyncSdBench();
                m_audio.play(SoundId::Select);
            }
            return;
        case SetId::ClearArt:
            if (pressA) {
                openConfirmModal(
                    "Clear Chrysalis Art Cache?",
                    "This removes Chrysalis's cached Hero & Logo files (" +
                        LibraryManager::formatBytes(m_sysSet.sgdbCacheBytes) +
                        ") from sdmc:/switch/ChrysalisNX/cache/sgdb.\n\nYour original SwitchU artwork folder will NOT be touched.",
                    "Clear Cache", true,
                    [this]() {
                        m_sgdb.clearAllLocalCache();
                        m_lastArtKey.clear();
                        refreshSystemSettingsCache();
                        showToast("Chrysalis SGDB art cache cleared", 2.2f);
                    });
            }
            return;
        case SetId::RescanStorage:
            if (pressA) {
                m_lib.startScan(m_cfg);
                m_album.startScan();
                refreshSystemSettingsCache();
                showToast("Rescanning Storage, Games & Album...", 2.2f);
                m_audio.play(SoundId::Select);
            }
            return;

        // ── Tab 6: System & Power ────────────────────────────────────────────
        case SetId::ClockFormat:
            m_cfg.use24HourClock = !m_cfg.use24HourClock;
            m_cfg.save();
            m_audio.play(SoundId::Select);
            return;
        case SetId::SyncClockHttps:
            if (pressA) {
                startAsyncClockSync();
                m_audio.play(SoundId::Select);
            }
            return;
        case SetId::SetManualClock:
            if (pressA) {
                const auto& st = m_sys.status();
                char curBuf[32]{};
                std::snprintf(curBuf, sizeof(curBuf), "%04d-%02d-%02d %02d:%02d",
                              st.localYear, st.localMonth, st.localDay, st.localHour, st.localMinute);
                openKeyboard("Date & Time (YYYY-MM-DD HH:MM)", [this](const std::string& v) {
                    int yr = 0, mo = 0, dy = 0, hr = 0, mn = 0;
                    if (std::sscanf(v.c_str(), "%d-%d-%d %d:%d", &yr, &mo, &dy, &hr, &mn) == 5) {
                        if (DaemonBridge::isQLaunchBuild()) {
                            m_daemon.setManualDateTime(static_cast<uint32_t>(yr), static_cast<uint32_t>(mo),
                                                       static_cast<uint32_t>(dy), static_cast<uint32_t>(hr),
                                                       static_cast<uint32_t>(mn));
                            showToast("System clock updated via daemon", 2.2f);
                        } else {
                            std::string msg;
                            SystemInfo::setManualClock(yr, mo, dy, hr, mn, msg);
                            showToast(msg, 2.4f);
                        }
                    } else {
                        showToast("Format must be YYYY-MM-DD HH:MM", 2.4f);
                    }
                });
                m_kbdText = curBuf;
            }
            return;
        case SetId::NativeAlbum:
            if (pressA) {
                if (DaemonBridge::isQLaunchBuild()) {
                    m_audio.play(SoundId::Select);
                    if (m_daemon.launchNativeAlbum()) {
                        app().requestExit();
                    } else {
                        showToast("Failed to launch Native Album", 2.4f);
                    }
                } else {
                    showToast("Native Album opens when running as QLaunch HOME", 2.6f);
                    m_audio.play(SoundId::Back);
                }
            }
            return;
        case SetId::MiiEditor:
            if (pressA) {
                if (DaemonBridge::isQLaunchBuild()) {
                    m_audio.play(SoundId::Select);
                    if (m_daemon.launchMiiEditor()) {
                        app().requestExit();
                    } else {
                        showToast("Failed to launch Mii Editor", 2.4f);
                    }
                } else {
                    showToast("Mii Editor opens when running as QLaunch HOME", 2.6f);
                    m_audio.play(SoundId::Back);
                }
            }
            return;
        case SetId::RebootHekate:
            if (pressA) {
                if (m_lib.moveStatus().active || m_updater.isInstalling()) {
                    showToast("Wait for active transfer/update to finish first!", 2.5f);
                    m_audio.play(SoundId::Back);
                    return;
                }
                openConfirmModal(
                    "Reboot to Hekate?",
                    "This safely commits your microSD card and boots directly into Hekate's menu (works on both Erista and Mariko/OLED modchips).",
                    "Reboot to Hekate", false,
                    [this]() {
                        prepareSafePowerAction();
                        if (DaemonBridge::isQLaunchBuild()) {
                            m_daemon.rebootToHekate();
                        } else {
                            rebootToHekateStandalone();
                        }
                    });
            }
            return;
        case SetId::RestartConsole:
            if (pressA) {
                if (m_lib.moveStatus().active || m_updater.isInstalling()) {
                    showToast("Wait for active transfer/update to finish first!", 2.5f);
                    m_audio.play(SoundId::Back);
                    return;
                }
                openConfirmModal(
                    "Restart Nintendo Switch?",
                    "This will safely stop USB MTP, flush microSD writes, and reboot your Nintendo Switch (AutoRCM-safe).",
                    "Restart Now", true,
                    [this]() {
                        prepareSafePowerAction();
                        if (DaemonBridge::isQLaunchBuild()) m_daemon.rebootConsole();
                        else spsmShutdown(true);
                    });
            }
            return;
        case SetId::PowerOffConsole:
            if (pressA) {
                if (m_lib.moveStatus().active || m_updater.isInstalling()) {
                    showToast("Wait for active transfer/update to finish first!", 2.5f);
                    m_audio.play(SoundId::Back);
                    return;
                }
                openConfirmModal(
                    "Power Off Nintendo Switch?",
                    "This will safely flush microSD writes and shut down your console completely.",
                    "Power Off", true,
                    [this]() {
                        prepareSafePowerAction();
                        if (DaemonBridge::isQLaunchBuild()) m_daemon.shutdownConsole();
                        else spsmShutdown(false);
                    });
            }
            return;
        case SetId::DisableCocoon:
            if (pressA) {
                if (m_lib.moveStatus().active || m_updater.isInstalling()) {
                    showToast("Wait for active transfer/update to finish first!", 2.5f);
                    m_audio.play(SoundId::Back);
                    return;
                }
                openConfirmModal(
                    "Return to Stock HOME Menu?",
                    "This disables sdmc:/atmosphere/contents/0100000000001000/exefs.nsp and reboots into stock Horizon OS.\n\nYou can re-enable Chrysalis anytime using Chrysalis Manager.",
                    "Disable & Reboot", true,
                    [this]() {
                        std::error_code ec;
                        const std::string active = "sdmc:/atmosphere/contents/0100000000001000/exefs.nsp";
                        const std::string disabled = "sdmc:/atmosphere/contents/0100000000001000/exefs.nsp.disabled";
                        std::filesystem::remove(disabled, ec);
                        ec.clear();
                        std::filesystem::rename(active, disabled, ec);
                        if (ec) {
                            m_sysSet.hasExefsNsp = hasInstalledExefsNsp();
                            showToast("Failed to disable exefs.nsp: " + ec.message(), 3.2f);
                            return;
                        }
                        m_sysSet.hasExefsNsp = false;
                        prepareSafePowerAction();
                        switchu::commitSdCard("disable-chrysalis-qlaunch");
                        if (DaemonBridge::isQLaunchBuild()) m_daemon.rebootConsole();
                        else spsmShutdown(true);
                    });
            }
            return;
        case SetId::ExitToHbMenu:
            if (pressA) {
                prepareSafePowerAction();
                app().requestExit();
            }
            return;
        default:
            break;
    }
}

// ═════════════════════════════════════════════════════════════════════════════
// SYSTEM SETTINGS RENDERER (7-TAB FULL-SCREEN COCOON SYSTEM SETTINGS)
// ═════════════════════════════════════════════════════════════════════════════

void CocoonApp::renderSettingsDrawer(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();

    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.54f * m_settingsSlide));

    const float slideY = (1.f - m_settingsSlide) * 70.f;
    const nxui::Rect frame{24.f, 20.f + slideY, kScreenW - 48.f, kScreenH - 40.f};
    draw::drawShadow(ren, frame, 28.f, 0.34f * m_settingsSlide);
    ren.drawRoundedRect(frame, pal.cardBg, 28.f);
    ren.drawRoundedRectOutline(frame, pal.surfacePillBorder, 28.f, 1.5f);

    // ── Left Sidebar Rail ────────────────────────────────────────────────────
    const nxui::Rect rail{frame.x, frame.y, 294.f, frame.height};
    ren.drawRoundedRect({rail.x, rail.y, rail.width, rail.height},
                        pal.isDark ? nxui::Color(0x181B22FFu) : nxui::Color(0xF1F4F9FFu), 28.f);
    ren.drawRect({rail.right() - 24.f, rail.y + 1.f, 24.f, rail.height - 2.f},
                 pal.isDark ? nxui::Color(0x181B22FFu) : nxui::Color(0xF1F4F9FFu));
    ren.drawRect({rail.right() - 1.f, rail.y + 12.f, 1.5f, rail.height - 24.f}, pal.cardDivider);

    // Sidebar Header
    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kSettings,
                            {rail.x + 34.f, rail.y + 38.f}, pal.accentMint, 26.f);
    ren.drawText("System Settings", {rail.x + 56.f, rail.y + 24.f}, &m_fonts.heading, pal.textPrimary);
    std::string subHdr = m_sysSet.firmware + (m_sysSet.docked ? "  •  Docked" : "  •  Handheld");
    ren.drawText(draw::ellipsize(subHdr, m_fonts.small, rail.width - 42.f),
                 {rail.x + 22.f, rail.y + 55.f}, &m_fonts.small, pal.textMuted);
    ren.drawRect({rail.x + 18.f, rail.y + 84.f, rail.width - 36.f, 1.f}, pal.cardDivider);

    // 7 Tab Pills
    float ty = rail.y + 98.f;
    constexpr float tabH = 66.f;
    for (int t = 0; t < kTabCount; ++t) {
        const nxui::Rect tr{rail.x + 14.f, ty, rail.width - 28.f, tabH - 8.f};
        m_settingsTabRects[t] = tr;
        const bool active = (t == m_settingsTab);

        if (active) {
            ren.drawRoundedRect(tr, pal.accentMint.withAlpha(0.20f), 16.f);
            ren.drawRoundedRectOutline(tr, pal.accentMint, 16.f, 2.0f);
            ren.drawRoundedRect({tr.x + 4.f, tr.y + 12.f, 5.f, tr.height - 24.f}, pal.accentMint, 2.5f);
        }
        draw::drawGlyphCentered(ren, m_fonts.icons, kTabs[t].glyph,
                                {tr.x + 32.f, tr.center().y},
                                active ? pal.accentMint : pal.textSecondary, 22.f);
        ren.drawText(kTabs[t].name, {tr.x + 56.f, tr.center().y - 10.f},
                     &m_fonts.body, active ? pal.textPrimary : pal.textSecondary);
        ty += tabH;
    }

    // Sidebar Footer Hint
    ren.drawText("L / R : Switch Tab   •   B : Close",
                 {rail.x + 24.f, rail.bottom() - 32.f}, &m_fonts.micro, pal.textMuted);

    // ── Right Content Pane ───────────────────────────────────────────────────
    const nxui::Rect pane{rail.right() + 18.f, frame.y + 18.f, frame.width - rail.width - 36.f, frame.height - 36.f};

    ren.drawText(kTabs[m_settingsTab].name, {pane.x + 12.f, pane.y + 4.f}, &m_fonts.title, pal.accentMint);
    ren.drawText(kTabs[m_settingsTab].subtitle, {pane.x + 12.f, pane.y + 42.f}, &m_fonts.small, pal.textSecondary);
    ren.drawRect({pane.x + 8.f, pane.y + 68.f, pane.width - 16.f, 1.f}, pal.cardDivider);

    float listTopY = pane.y + 80.f;

    if (m_settingsTab == 1) {
        const nxui::Rect card{pane.x + 8.f, listTopY, pane.width - 16.f, 74.f};
        ren.drawRoundedRect(card, pal.cardSubtle, 18.f);
        ren.drawRoundedRectOutline(card, pal.cardDivider, 18.f, 1.f);
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kGamepad,
                                {card.x + 34.f, card.center().y}, pal.accentMint, 28.f);
        ren.drawText(m_sysSet.controllerSummary, {card.x + 62.f, card.y + 14.f}, &m_fonts.heading, pal.textPrimary);
        std::string battLine;
        if (m_sysSet.joyLeftBatt >= 0 || m_sysSet.joyRightBatt >= 0) {
            battLine = "Joy-Con (L): " + battBarsText(m_sysSet.joyLeftBatt, m_sysSet.joyLeftChg) +
                       "    •    Joy-Con (R): " + battBarsText(m_sysSet.joyRightBatt, m_sysSet.joyRightChg);
        } else if (m_sysSet.singleBatt >= 0) {
            battLine = "Controller Battery: " + battBarsText(m_sysSet.singleBatt, m_sysSet.singleChg);
        } else {
            battLine = "Console Battery: " + std::to_string(m_sys.status().batteryPercent) + "%" +
                       (m_sys.status().charging ? " (Charging)" : "");
        }
        ren.drawText(battLine, {card.x + 62.f, card.y + 44.f}, &m_fonts.small, pal.textSecondary);
        listTopY += 86.f;
    } else if (m_settingsTab == 5) {
        const nxui::Rect card{pane.x + 8.f, listTopY, pane.width - 16.f, 134.f};
        ren.drawRoundedRect(card, pal.cardSubtle, 18.f);
        ren.drawRoundedRectOutline(card, pal.cardDivider, 18.f, 1.f);

        auto drawStorageBar = [&](float y, const char* title, uint32_t glyph,
                                  uint64_t total, uint64_t freeB, const nxui::Color& barCol) {
            uint64_t used = (total > freeB) ? (total - freeB) : 0;
            float frac = (total > 0) ? std::clamp(static_cast<float>(used) / static_cast<float>(total), 0.f, 1.f) : 0.f;
            draw::drawGlyphCentered(ren, m_fonts.icons, glyph, {card.x + 28.f, y + 12.f}, barCol, 20.f);
            ren.drawText(title, {card.x + 48.f, y + 2.f}, &m_fonts.body, pal.textPrimary);
            std::string rightTxt = LibraryManager::formatBytes(freeB) + " free  /  " + LibraryManager::formatBytes(total);
            nxui::Vec2 rsz = m_fonts.small.measure(rightTxt);
            ren.drawText(rightTxt, {card.right() - rsz.x - 20.f, y + 4.f}, &m_fonts.small, pal.textSecondary);

            const nxui::Rect bg{card.x + 48.f, y + 28.f, card.width - 68.f, 12.f};
            ren.drawRoundedRect(bg, pal.cardDivider, 6.f);
            if (frac > 0.005f) {
                ren.drawRoundedRect({bg.x, bg.y, std::max(12.f, bg.width * frac), bg.height}, barCol, 6.f);
            }
        };

        drawStorageBar(card.y + 14.f, "microSD Card", draw::icon::kSdStorage,
                       m_sysSet.sdTotalBytes, m_sysSet.sdFreeBytes, pal.accentMint);
        drawStorageBar(card.y + 74.f, "System Memory (NAND)", draw::icon::kStorage,
                       m_sysSet.nandTotalBytes, m_sysSet.nandFreeBytes, pal.badgeTime);
        listTopY += 146.f;
    } else if (m_settingsTab == 6) {
        // Console Identity, Atmosphère, EmuNAND & Live Thermal Card
        const auto& st = m_sys.status();
        const nxui::Rect card{pane.x + 8.f, listTopY, pane.width - 16.f, 94.f};
        ren.drawRoundedRect(card, pal.cardSubtle, 18.f);
        ren.drawRoundedRectOutline(card, pal.cardDivider, 18.f, 1.f);
        ren.drawText(m_sysSet.nickname + "   •   " + m_sysSet.modelName,
                     {card.x + 22.f, card.y + 12.f}, &m_fonts.heading, pal.textPrimary);

        std::string info2 = m_sysSet.firmware;
        if (!st.atmosphereVersion.empty()) {
            info2 += "   •   " + st.atmosphereVersion + (st.isEmuNand ? " (EmuMMC)" : " (SysMMC)");
        }
        info2 += DaemonBridge::isQLaunchBuild() ? "   •   QLaunch HOME" : "   •   NRO Mode";
        ren.drawText(draw::ellipsize(info2, m_fonts.body, card.width - 44.f),
                     {card.x + 22.f, card.y + 42.f}, &m_fonts.body, pal.textSecondary);

        std::string info3 = std::string(m_sysSet.docked ? "TV / Docked" : "Handheld") +
                            "   •   Battery: " + std::to_string(st.batteryPercent) + "%";
        if (st.socTempC > 0) info3 += "   •   SoC: " + std::to_string(st.socTempC) + "°C";
        if (st.gpuMhz > 0) info3 += "   •   GPU: " + std::to_string(st.gpuMhz) + " MHz";
        if (!m_sysSet.serialPrefix.empty()) info3 += "   •   SN: " + m_sysSet.serialPrefix;
        ren.drawText(draw::ellipsize(info3, m_fonts.small, card.width - 44.f),
                     {card.x + 22.f, card.y + 68.f}, &m_fonts.small, pal.textMuted);
        listTopY += 106.f;
    }

    auto rows = buildSettingsRows(m_settingsTab, m_cfg, m_theme, m_sys, m_mtp, m_sgdb, m_lib, m_sysSet, m_updater);
    const int n = static_cast<int>(rows.size());
    m_settingsRowRects.assign(rows.size(), nxui::Rect{});

    const float listBotY = pane.bottom() - 34.f;
    const float availH = std::max(60.f, listBotY - listTopY);
    constexpr float rowH = 52.f;
    const int maxVis = std::max(1, static_cast<int>(availH / rowH));

    if (m_settingsCursor < m_settingsScroll) m_settingsScroll = m_settingsCursor;
    if (m_settingsCursor >= m_settingsScroll + maxVis) m_settingsScroll = m_settingsCursor - maxVis + 1;
    m_settingsScroll = std::clamp(m_settingsScroll, 0, std::max(0, n - maxVis));

    for (int vis = 0; vis < maxVis; ++vis) {
        int i = m_settingsScroll + vis;
        if (i >= n) break;
        const auto& r = rows[i];
        const nxui::Rect rr{pane.x + 8.f, listTopY + vis * rowH, pane.width - 16.f, rowH - 6.f};
        m_settingsRowRects[i] = rr;

        const bool sel = (i == m_settingsCursor);
        const nxui::Color dangerCol(0xF25C68FFu);
        if (sel) {
            const nxui::Color hi = r.destructive ? dangerCol : pal.accentMint;
            ren.drawRoundedRect(rr, hi.withAlpha(0.18f), 14.f);
            ren.drawRoundedRectOutline(rr, hi, 14.f, 2.0f);
        } else if (r.highlight) {
            ren.drawRoundedRect(rr, pal.accentMint.withAlpha(0.09f), 14.f);
            ren.drawRoundedRectOutline(rr, pal.accentMint.withAlpha(0.35f), 14.f, 1.0f);
        } else {
            ren.drawRoundedRect(rr, pal.isDark ? nxui::Color(0x222630AAu) : nxui::Color(0xF7F9FCFFu), 14.f);
        }

        const nxui::Color icCol = r.destructive
            ? dangerCol
            : ((sel || r.highlight) ? pal.accentMint : pal.textSecondary);
        draw::drawGlyphCentered(ren, m_fonts.icons, r.glyph, {rr.x + 26.f, rr.center().y}, icCol, 21.f);
        ren.drawText(r.label, {rr.x + 52.f, rr.center().y - 9.5f}, &m_fonts.body,
                     r.destructive ? dangerCol : pal.textPrimary);

        std::string valStr = r.value;
        if (sel && r.adjustable) valStr = "<  " + valStr + "  >";
        valStr = draw::ellipsize(valStr, m_fonts.small, 310.f);
        nxui::Vec2 vsz = m_fonts.small.measure(valStr);
        const nxui::Color valCol = r.destructive
            ? dangerCol
            : ((sel || r.highlight) ? pal.accentMint : pal.textSecondary);
        ren.drawText(valStr, {rr.right() - vsz.x - 18.f, rr.center().y - vsz.y * 0.5f - 1.f},
                     &m_fonts.small, valCol);
    }

    if (n > maxVis) {
        std::string sc = std::to_string(m_settingsCursor + 1) + " / " + std::to_string(n);
        nxui::Vec2 scsz = m_fonts.micro.measure(sc);
        ren.drawText(sc, {pane.right() - scsz.x - 12.f, pane.bottom() - 22.f}, &m_fonts.micro, pal.textMuted);
    }

    std::string hint = (m_settingsTab == 5)
        ? "Tip: Press Y on any game -> Manage tab (L / R) to Move, Rename, Crop Art, or Delete"
        : "A / Left / Right / Tap: Adjust   •   L / R: Switch Category   •   B: Close";
    ren.drawText(hint, {pane.x + 12.f, pane.bottom() - 22.f}, &m_fonts.micro, pal.textMuted);
}

// ═════════════════════════════════════════════════════════════════════════════
// BUILT-IN LIVE CONTROLLER, STICK & HD RUMBLE TESTER MODAL
// ═════════════════════════════════════════════════════════════════════════════

void CocoonApp::openControllerTester() {
    m_ctrlTestOpen = true;
    m_ctrlExitHoldSec = 0.f;
    m_ctrlRumbleTimer = 0.f;
    m_audio.play(SoundId::OpenModal);
}

void CocoonApp::triggerTestRumble(int side) {
    if (side < 0) {
        m_ctrlRumbleTimer = 0.f;
        sendVibPulse(0, 0.f);
        return;
    }
    sendVibPulse(side, 0.45f);
    m_ctrlRumbleTimer = 0.22f;
}

void CocoonApp::handleControllerTesterInput(float dt) {
    auto& in = app().input();

    if (m_ctrlRumbleTimer > 0.f) {
        m_ctrlRumbleTimer -= dt;
        if (m_ctrlRumbleTimer <= 0.f) {
            m_ctrlRumbleTimer = 0.f;
            sendVibPulse(0, 0.f);
        }
    }

    if (in.isHeld(nxui::Button::B)) {
        m_ctrlExitHoldSec += dt;
        if (m_ctrlExitHoldSec >= 0.80f) {
            sendVibPulse(0, 0.f);
            m_ctrlTestOpen = false;
            m_ctrlExitHoldSec = 0.f;
            m_audio.play(SoundId::Back);
            return;
        }
    } else {
        m_ctrlExitHoldSec = 0.f;
    }

    if ((in.isHeld(nxui::Button::L) && in.isDown(nxui::Button::ZL)) ||
        (in.isHeld(nxui::Button::ZL) && in.isDown(nxui::Button::L))) {
        triggerTestRumble(1);
    }
    if ((in.isHeld(nxui::Button::R) && in.isDown(nxui::Button::ZR)) ||
        (in.isHeld(nxui::Button::ZR) && in.isDown(nxui::Button::R))) {
        triggerTestRumble(2);
    }

    if (in.touchUp() && in.touchDuration() < 0.35f) {
        const float tx = in.touchX(), ty = in.touchY();
        if (m_ctrlTestExitRect.contains(tx, ty)) {
            sendVibPulse(0, 0.f);
            m_ctrlTestOpen = false;
            m_audio.play(SoundId::Back);
            return;
        }
        if (m_ctrlTestRumbleLRect.contains(tx, ty)) {
            triggerTestRumble(1);
            return;
        }
        if (m_ctrlTestRumbleRRect.contains(tx, ty)) {
            triggerTestRumble(2);
            return;
        }
    }
}

void CocoonApp::renderControllerTester(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    auto& in = app().input();

    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.68f));

    const nxui::Rect card{110.f, 52.f, kScreenW - 220.f, kScreenH - 104.f};
    draw::drawShadow(ren, card, 28.f, 0.38f);
    ren.drawRoundedRect(card, pal.cardBg, 28.f);
    ren.drawRoundedRectOutline(card, pal.accentMint, 28.f, 2.0f);

    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kGamepad,
                            {card.x + 40.f, card.y + 42.f}, pal.accentMint, 28.f);
    ren.drawText("Controller, Stick & HD Rumble Tester", {card.x + 64.f, card.y + 26.f},
                 &m_fonts.heading, pal.textPrimary);
    ren.drawText(m_sysSet.controllerSummary + "   •   Press any button or move sticks to verify live",
                 {card.x + 64.f, card.y + 54.f}, &m_fonts.small, pal.textSecondary);

    m_ctrlTestExitRect = {card.right() - 188.f, card.y + 24.f, 162.f, 42.f};
    ren.drawRoundedRect(m_ctrlTestExitRect, pal.cardSubtle, 21.f);
    ren.drawRoundedRectOutline(m_ctrlTestExitRect, pal.cardDivider, 21.f, 1.2f);
    if (m_ctrlExitHoldSec > 0.01f) {
        float pf = std::clamp(m_ctrlExitHoldSec / 0.80f, 0.f, 1.f);
        ren.drawRoundedRect({m_ctrlTestExitRect.x, m_ctrlTestExitRect.y,
                             std::max(14.f, m_ctrlTestExitRect.width * pf), m_ctrlTestExitRect.height},
                            pal.accentMint.withAlpha(0.38f), 21.f);
    }
    const std::string exLbl = "Hold B / Tap Exit";
    nxui::Vec2 exsz = m_fonts.small.measure(exLbl);
    ren.drawText(exLbl, {m_ctrlTestExitRect.center().x - exsz.x * 0.5f,
                         m_ctrlTestExitRect.center().y - exsz.y * 0.5f - 0.5f},
                 &m_fonts.small, pal.textPrimary);

    ren.drawRect({card.x + 24.f, card.y + 84.f, card.width - 48.f, 1.f}, pal.cardDivider);

    auto drawKey = [&](float x, float y, float w, float h, const char* lbl, nxui::Button btn) {
        const bool held = in.isHeld(btn);
        const nxui::Rect r{x, y, w, h};
        ren.drawRoundedRect(r, held ? pal.accentMint : pal.cardSubtle, h * 0.45f);
        ren.drawRoundedRectOutline(r, held ? pal.accentMint : pal.cardDivider, h * 0.45f, held ? 2.f : 1.2f);
        nxui::Vec2 lsz = m_fonts.small.measure(lbl);
        ren.drawText(lbl, {r.center().x - lsz.x * 0.5f, r.center().y - lsz.y * 0.5f - 0.5f},
                     &m_fonts.small, held ? nxui::Color::white() : pal.textPrimary);
    };

    const float topRowY = card.y + 104.f;
    drawKey(card.x + 44.f,  topRowY, 108.f, 40.f, "ZL", nxui::Button::ZL);
    drawKey(card.x + 164.f, topRowY, 108.f, 40.f, "L",  nxui::Button::L);
    drawKey(card.center().x - 104.f, topRowY, 92.f, 40.f, "-", nxui::Button::Minus);
    drawKey(card.center().x + 12.f,  topRowY, 92.f, 40.f, "+", nxui::Button::Plus);
    drawKey(card.right() - 272.f, topRowY, 108.f, 40.f, "R",  nxui::Button::R);
    drawKey(card.right() - 152.f, topRowY, 108.f, 40.f, "ZR", nxui::Button::ZR);

    auto drawStickPad = [&](float cx, float cy, const char* title, float sx, float sy, nxui::Button clickBtn) {
        constexpr float rad = 74.f;
        const nxui::Rect outer{cx - rad, cy - rad, rad * 2.f, rad * 2.f};
        ren.drawRoundedRect(outer, pal.cardSubtle, rad);
        ren.drawRoundedRectOutline(outer, in.isHeld(clickBtn) ? pal.accentMint : pal.cardDivider, rad,
                                   in.isHeld(clickBtn) ? 3.f : 1.5f);
        ren.drawRect({cx - rad + 10.f, cy - 0.5f, rad * 2.f - 20.f, 1.f}, pal.cardDivider);
        ren.drawRect({cx - 0.5f, cy - rad + 10.f, 1.f, rad * 2.f - 20.f}, pal.cardDivider);

        const float dx = std::clamp(sx, -1.f, 1.f) * (rad - 16.f);
        const float dy = -std::clamp(sy, -1.f, 1.f) * (rad - 16.f);
        const bool moved = (std::abs(sx) > 0.08f || std::abs(sy) > 0.08f || in.isHeld(clickBtn));
        ren.drawRoundedRect({cx + dx - 14.f, cy + dy - 14.f, 28.f, 28.f},
                            moved ? pal.accentMint : pal.textSecondary, 14.f);

        char buf[64]{};
        std::snprintf(buf, sizeof(buf), "%s  (%+.2f, %+.2f)%s", title, sx, sy,
                      in.isHeld(clickBtn) ? " [CLICK]" : "");
        nxui::Vec2 sz = m_fonts.small.measure(buf);
        ren.drawText(buf, {cx - sz.x * 0.5f, cy + rad + 14.f}, &m_fonts.small,
                     moved ? pal.accentMint : pal.textSecondary);
    };

    const float stickY = card.y + 256.f;
    drawStickPad(card.x + 170.f, stickY, "Left Stick", in.leftStickX(), in.leftStickY(), nxui::Button::LStick);
    drawStickPad(card.right() - 170.f, stickY, "Right Stick", in.rightStickX(), in.rightStickY(), nxui::Button::RStick);

    const float dpX = card.center().x - 134.f;
    const float dpY = stickY - 22.f;
    drawKey(dpX - 24.f, dpY - 52.f, 48.f, 44.f, "U", nxui::Button::DUp);
    drawKey(dpX - 24.f, dpY + 52.f, 48.f, 44.f, "D", nxui::Button::DDown);
    drawKey(dpX - 78.f, dpY,        48.f, 44.f, "L", nxui::Button::DLeft);
    drawKey(dpX + 30.f, dpY,        48.f, 44.f, "R", nxui::Button::DRight);

    const float abX = card.center().x + 134.f;
    const float abY = stickY - 22.f;
    drawKey(abX - 24.f, abY - 52.f, 48.f, 44.f, "X", nxui::Button::X);
    drawKey(abX - 24.f, abY + 52.f, 48.f, 44.f, "B", nxui::Button::B);
    drawKey(abX - 78.f, abY,        48.f, 44.f, "Y", nxui::Button::Y);
    drawKey(abX + 30.f, abY,        48.f, 44.f, "A", nxui::Button::A);

    const float botY = card.bottom() - 104.f;
    m_ctrlTestRumbleLRect = {card.x + 44.f, botY, 276.f, 48.f};
    m_ctrlTestRumbleRRect = {card.x + 340.f, botY, 276.f, 48.f};

    auto drawRumbleBtn = [&](const nxui::Rect& r, const char* lbl) {
        ren.drawRoundedRect(r, pal.accentMint.withAlpha(0.18f), 24.f);
        ren.drawRoundedRectOutline(r, pal.accentMint, 24.f, 1.6f);
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kVibration,
                                {r.x + 26.f, r.center().y}, pal.accentMint, 20.f);
        ren.drawText(lbl, {r.x + 48.f, r.center().y - 8.f}, &m_fonts.small, pal.textPrimary);
    };
    drawRumbleBtn(m_ctrlTestRumbleLRect, "L+ZL / Tap: Left HD Rumble");
    drawRumbleBtn(m_ctrlTestRumbleRRect, "R+ZR / Tap: Right HD Rumble");

    const nxui::Rect tpRect{card.x + 638.f, botY, card.right() - 44.f - (card.x + 638.f), 48.f};
    ren.drawRoundedRect(tpRect, pal.cardSubtle, 24.f);
    char tpBuf[64]{};
    if (in.isTouching()) {
        std::snprintf(tpBuf, sizeof(tpBuf), "Touch Active: (%.0f, %.0f)", in.touchX(), in.touchY());
    } else {
        std::snprintf(tpBuf, sizeof(tpBuf), "Touch Screen: Ready");
    }
    nxui::Vec2 tpsz = m_fonts.small.measure(tpBuf);
    ren.drawText(tpBuf, {tpRect.center().x - tpsz.x * 0.5f, tpRect.center().y - tpsz.y * 0.5f - 0.5f},
                 &m_fonts.small, in.isTouching() ? pal.accentMint : pal.textSecondary);

    ren.drawText("Move sticks slowly to check for stick drift   •   Hold B (0.8s) or tap Exit to return",
                 {card.x + 44.f, card.bottom() - 32.f}, &m_fonts.micro, pal.textMuted);
}

// ═════════════════════════════════════════════════════════════════════════════
// GAME DETAILS TAB 4: SWITCH-STYLE MANAGE SOFTWARE TAB (SCROLLABLE + TIER A/B)
// ═════════════════════════════════════════════════════════════════════════════

namespace {
enum class ManageAct {
    Launch,
    Resume,
    CloseApp,
    MoveIcon,
    Favorite,
    MoveStorage,
    PickHero,
    PickLogo,
    CropHero,
    RenameTitle,
    AssignFolder,
    ToggleHide,
    RefreshArt,
    ClearArt,
    DeleteSave,
    DeleteSoft,
};

struct ManageRow {
    ManageAct act;
    std::string lbl;
    std::string sub;
    uint32_t glyph;
    bool danger = false;
};

std::vector<ManageRow> buildManageRows(
    const LibraryEntry& ent,
    const SoftwareStorageInfo& info,
    const SoftwareMoveStatus& mv,
    const Config& cfg,
    bool isSuspended)
{
    std::vector<ManageRow> opts;
    const std::string dispTitle = LibraryManager::displayTitle(ent, cfg);

    if (isSuspended) {
        opts.push_back({ManageAct::Resume,   "Resume Software", "Return immediately to " + dispTitle, draw::icon::kPlay, false});
        opts.push_back({ManageAct::CloseApp, "Close Software",  "Terminate suspended session safely", draw::icon::kClose, true});
    } else {
        opts.push_back({ManageAct::Launch, "Launch Software", "Start " + dispTitle + " now", draw::icon::kGamepad, false});
    }

    opts.push_back({ManageAct::MoveIcon, "Move Icon Position",
                    "Pick up and reposition this tile on Home (or hold A on any tile)",
                    draw::icon::kMove, false});

    if (ent.titleId != 0) {
        const bool fav = cfg.isFavorite(ent.titleId);
        opts.push_back({ManageAct::Favorite,
                        fav ? "Remove from Favorites" : "Add to Favorites",
                        fav ? "Pinned in Favorites folder" : "Pin to Favorites folder",
                        draw::icon::kFavorite, false});
    }

    if (ent.kind == EntryKind::SwitchTitle && ent.titleId != 0 && !info.isGameCard) {
        if (mv.active && mv.titleId == ent.titleId) {
            opts.push_back({ManageAct::MoveStorage, "Moving Software...", mv.message, draw::icon::kStorage, false});
        } else {
            const bool toSd = !info.isOnSd;
            opts.push_back({ManageAct::MoveStorage,
                            toSd ? "Move Data to microSD Card" : "Move Data to System Memory",
                            "Transfer game data between System NAND and microSD",
                            draw::icon::kSdStorage, false});
        }
    }

    opts.push_back({ManageAct::PickHero, "Pick Alternate Hero (SGDB)", "Browse & apply custom Hero backdrops", draw::icon::kHeroView, false});
    opts.push_back({ManageAct::PickLogo, "Pick Alternate Logo (SGDB)", "Browse & apply custom transparent Logos", draw::icon::kSparkle, false});
    opts.push_back({ManageAct::CropHero, "Customize Hero Crop / Zoom / Dim", "Adjust Pan, Zoom & Background Dimness live", draw::icon::kCrop, false});
    opts.push_back({ManageAct::RenameTitle, "Rename Title",
                    cfg.customNames.count(ent.key) ? ("Custom: " + dispTitle) : "Set custom display title",
                    draw::icon::kEdit, false});
    opts.push_back({ManageAct::AssignFolder, "Assign to Custom Folder", "Organize into your custom Chrysalis folders", draw::icon::kMoveFolder, false});

    const bool hidden = cfg.isHidden(ent.key);
    opts.push_back({ManageAct::ToggleHide,
                    hidden ? "Unhide Title" : "Hide Title from Home",
                    hidden ? "Restore back onto Home shelf" : "Hide from main shelf (still in Settings/Search)",
                    draw::icon::kHide, false});

    opts.push_back({ManageAct::RefreshArt, "Refresh SteamGridDB Artwork", "Re-download default Hero & Logo", draw::icon::kRefresh, false});
    opts.push_back({ManageAct::ClearArt, "Clear Local Art Cache", "Remove cached Hero/Logo for this game", draw::icon::kSparkle, false});

    if (ent.kind == EntryKind::SwitchTitle && ent.titleId != 0) {
        opts.push_back({ManageAct::DeleteSave, "Delete Save Data",
                        "Erase active user's save data for this title (keeps game)",
                        draw::icon::kSave, true});
    }
    if (!info.isGameCard) {
        opts.push_back({ManageAct::DeleteSoft, "Delete Software",
                        ent.kind == EntryKind::SwitchTitle
                            ? ("Uninstall software from " + info.location + " (keeps save data)")
                            : "Remove file from microSD card",
                        draw::icon::kDelete, true});
    }
    return opts;
}
} // namespace

void CocoonApp::handleDetailsManageInput(const NavDirs& nav, const LibraryEntry* sel) {
    auto& in = app().input();
    if (!sel || sel->kind == EntryKind::Folder) return;

    if (m_cachedSoftInfoKey != sel->key) {
        m_cachedSoftInfo = LibraryManager::querySoftwareInfo(*sel);
        m_cachedSoftInfoKey = sel->key;
    }

    auto rows = buildManageRows(*sel, m_cachedSoftInfo, m_lib.moveStatus(), m_cfg, isEntrySuspended(*sel));
    const int n = static_cast<int>(rows.size());
    if (n == 0) return;
    m_gameManageCursor = std::clamp(m_gameManageCursor, 0, n - 1);

    constexpr int kMaxVis = 5;
    bool touchActivate = false;
    if (in.touchUp() && in.touchDuration() < 0.35f) {
        const float tx = in.touchX(), ty = in.touchY();
        for (int vis = 0; vis < kMaxVis && (m_gameManageScroll + vis) < n; ++vis) {
            if (m_gameManageRowRects[vis].width > 0.f && m_gameManageRowRects[vis].contains(tx, ty)) {
                m_gameManageCursor = m_gameManageScroll + vis;
                touchActivate = true;
                break;
            }
        }
    }

    if (nav.up) {
        m_gameManageCursor = (m_gameManageCursor + n - 1) % n;
        m_audio.play(SoundId::Move);
        return;
    }
    if (nav.down) {
        m_gameManageCursor = (m_gameManageCursor + 1) % n;
        m_audio.play(SoundId::Move);
        return;
    }

    if (!in.isDown(nxui::Button::A) && !touchActivate) return;

    const ManageAct chosen = rows[m_gameManageCursor].act;
    auto snap = std::make_shared<LibraryEntry>();
    snap->kind       = sel->kind;
    snap->key        = sel->key;
    snap->title      = sel->title;
    snap->titleId    = sel->titleId;
    snap->nroPath    = sel->nroPath;
    snap->romPath    = sel->romPath;
    snap->ticoSystem = sel->ticoSystem;
    const std::string dispTitle = LibraryManager::displayTitle(*sel, m_cfg);

    switch (chosen) {
        case ManageAct::Launch:
            launchSelectedEntry(*snap);
            break;
        case ManageAct::Resume:
            m_audio.play(SoundId::Launch);
            if (m_daemon.resumeApplication()) {
                app().requestExit();
            } else {
                showToast("Failed to resume suspended software", 2.4f);
            }
            break;
        case ManageAct::CloseApp:
            openConfirmModal(
                "Close Suspended Software?",
                "Any unsaved progress in " + dispTitle + " will be lost.",
                "Close Software", true,
                [this]() {
                    if (m_daemon.terminateApplication(false)) {
                        showToast("Closing software...", 2.0f);
                        app().requestExit();
                    } else {
                        showToast("Failed to close suspended software", 2.4f);
                    }
                });
            break;
        case ManageAct::MoveIcon:
            m_screen = ActiveScreen::Home;
            m_dockFocused = false;
            if (!m_searchQuery.empty()) {
                const std::string targetKey = snap->key;
                m_searchQuery.clear();
                rebuildVisibleList(true, targetKey);
            }
            beginMoveSelectedIcon();
            break;
        case ManageAct::Favorite:
            m_cfg.toggleFavorite(snap->titleId);
            showToast(m_cfg.isFavorite(snap->titleId) ? "Added to Favorites" : "Removed from Favorites", 1.8f);
            m_audio.play(SoundId::Select);
            break;
        case ManageAct::MoveStorage: {
            auto mv = m_lib.moveStatus();
            if (mv.active) {
                showToast("Software transfer already in progress...", 2.0f);
                break;
            }
            const bool toSd = !m_cachedSoftInfo.isOnSd;
            openConfirmModal(
                toSd ? "Move to microSD Card?" : "Move to System Memory?",
                "Transfer " + dispTitle + " (" + LibraryManager::formatBytes(m_cachedSoftInfo.sizeBytes) + ") to " +
                    (toSd ? "microSD Card" : "System Memory") + "?\n\nDo not power off while moving.",
                "Move Now", false,
                [this, snap, toSd]() {
                    m_lib.startMoveSoftware(snap->titleId, toSd);
                    showToast("Moving " + snap->title + " in background...", 2.6f);
                });
            break;
        }
        case ManageAct::PickHero:
            openArtPickerModal(snap->key, snap->titleId, snap->title, false);
            break;
        case ManageAct::PickLogo:
            openArtPickerModal(snap->key, snap->titleId, snap->title, true);
            break;
        case ManageAct::CropHero:
            openHeroCropEditor(snap->key, dispTitle);
            break;
        case ManageAct::RenameTitle:
            openKeyboard("Rename Title (empty to reset)", [this, snap](const std::string& v) {
                if (v.empty()) m_cfg.customNames.erase(snap->key);
                else m_cfg.customNames[snap->key] = v;
                m_cfg.save();
                rebuildVisibleList(true);
                showToast(v.empty() ? "Reset title to default" : ("Renamed to " + v), 2.0f);
            }, true);
            m_kbdText = dispTitle;
            break;
        case ManageAct::AssignFolder:
            openFolderPickerForEntry(snap->key, dispTitle);
            break;
        case ManageAct::ToggleHide:
            m_cfg.toggleHidden(snap->key);
            m_screen = ActiveScreen::Home;
            m_cachedSoftInfoKey.clear();
            rebuildVisibleList(false);
            showToast(m_cfg.isHidden(snap->key) ? ("Hidden " + dispTitle) : ("Restored " + dispTitle), 2.0f);
            m_audio.play(SoundId::Select);
            break;
        case ManageAct::RefreshArt:
            m_sgdb.forceRefresh(snap->key, snap->titleId, snap->title);
            showToast("Refreshing SteamGridDB Hero & Logo...", 2.2f);
            m_audio.play(SoundId::Select);
            break;
        case ManageAct::ClearArt:
            m_sgdb.clearLocalCacheForKey(snap->key);
            m_lastArtKey.clear();
            showToast("Cleared local Chrysalis art cache for " + dispTitle, 2.0f);
            m_audio.play(SoundId::Select);
            break;
        case ManageAct::DeleteSave:
            openConfirmModal(
                "Delete Save Data?",
                "Permanently delete save data for:\n" + dispTitle +
                    "\n(User: " + m_sys.profileName() + ")\n\nThe game itself will stay installed, but your save cannot be recovered!",
                "Delete Save Data", true,
                [this, snap]() {
                    AccountUid uid = m_sys.activeAccountUid();
                    std::string err = LibraryManager::deleteSaveData(
                        snap->titleId, accountUidIsValid(&uid) ? &uid : nullptr);
                    if (err.empty()) {
                        m_cachedSoftInfo = LibraryManager::querySoftwareInfo(*snap);
                        showToast("Save data deleted for " + snap->title, 2.5f);
                    } else {
                        showToast(err, 3.0f);
                    }
                });
            break;
        case ManageAct::DeleteSoft: {
            std::string kindDesc = (snap->kind == EntryKind::SwitchTitle)
                ? "Uninstall this Nintendo Switch title (" + LibraryManager::formatBytes(m_cachedSoftInfo.sizeBytes) + ") from " + m_cachedSoftInfo.location + "? Save data will NOT be deleted."
                : (snap->kind == EntryKind::TicoRom)
                    ? "Delete this Tico ROM file from your microSD card?\n" + snap->romPath
                    : "Delete this homebrew .nro file from your microSD card?\n" + snap->nroPath;
            openConfirmModal(
                "Delete Software?",
                dispTitle + "\n\n" + kindDesc,
                "Delete Software", true,
                [this, snap]() {
                    std::string err = m_lib.deleteSoftware(*snap);
                    if (err.empty()) {
                        m_cachedSoftInfoKey.clear();
                        m_screen = ActiveScreen::Home;
                        rebuildVisibleList(false);
                        showToast("Deleted " + snap->title, 2.5f);
                    } else {
                        showToast(err, 3.2f);
                    }
                });
            break;
        }
    }
}

void CocoonApp::renderDetailsManageTab(nxui::Renderer& ren, const nxui::Rect& area, const LibraryEntry& ent) {
    const auto& pal = m_theme.palette();

    draw::drawShadow(ren, area, pal.cardRadius, 0.22f);
    ren.drawRoundedRect(area, pal.cardBg, pal.cardRadius);
    ren.drawRoundedRectOutline(area, pal.surfacePillBorder, pal.cardRadius, 1.f);

    ren.drawText("Manage Software", {area.x + 28.f, area.y + 22.f}, &m_fonts.title, pal.accentMint);

    {
        char tagBuf[64]{};
        if (ent.titleId != 0) {
            std::snprintf(tagBuf, sizeof(tagBuf), "v%s  •  %016lX",
                          ent.version.empty() ? "1.0" : ent.version.c_str(),
                          static_cast<unsigned long>(ent.titleId));
        } else {
            std::snprintf(tagBuf, sizeof(tagBuf), "%s", ent.platform.c_str());
        }
        nxui::Vec2 tsz = m_fonts.small.measure(tagBuf);
        nxui::Rect tr{area.right() - tsz.x - 52.f, area.y + 25.f, tsz.x + 26.f, 32.f};
        ren.drawRoundedRect(tr, pal.cardSubtle, 16.f);
        ren.drawText(tagBuf, {tr.x + 13.f, tr.y + 7.f}, &m_fonts.small, pal.textSecondary);
    }

    if (ent.kind == EntryKind::Folder) {
        for (auto& r : m_gameManageRowRects) r = {};
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kFolder,
                                {area.center().x, area.center().y - 36.f}, pal.textMuted, 50.f);
        const std::string msg = "Open a game or app to view software options & data management";
        nxui::Vec2 msz = m_fonts.body.measure(msg);
        ren.drawText(msg, {area.center().x - msz.x * 0.5f, area.center().y + 18.f},
                     &m_fonts.body, pal.textSecondary);
        return;
    }

    if (m_cachedSoftInfoKey != ent.key) {
        m_cachedSoftInfo = LibraryManager::querySoftwareInfo(ent);
        m_cachedSoftInfoKey = ent.key;
    }

    const nxui::Rect infoStrip{area.x + 26.f, area.y + 72.f, area.width - 52.f, 58.f};
    ren.drawRoundedRect(infoStrip, pal.cardSubtle, 16.f);
    ren.drawRoundedRectOutline(infoStrip, pal.cardDivider, 16.f, 1.f);
    const float colW = infoStrip.width / 3.f;
    auto drawInfoCol = [&](int c, const char* hdr, const std::string& val, const nxui::Color& col) {
        float x = infoStrip.x + 18.f + c * colW;
        ren.drawText(hdr, {x, infoStrip.y + 10.f}, &m_fonts.micro, pal.textMuted);
        ren.drawText(draw::ellipsize(val, m_fonts.body, colW - 26.f),
                     {x, infoStrip.y + 28.f}, &m_fonts.body, col);
    };
    drawInfoCol(0, "SOFTWARE SIZE",
                m_cachedSoftInfo.valid ? LibraryManager::formatBytes(m_cachedSoftInfo.sizeBytes) : "Unknown",
                pal.textPrimary);
    drawInfoCol(1, "STORAGE LOCATION", m_cachedSoftInfo.location, pal.accentMint);
    drawInfoCol(2, "SAVE DATA",
                ent.kind == EntryKind::SwitchTitle
                    ? (m_cachedSoftInfo.hasSaveData ? "Present on Console" : "None")
                    : "Managed by Core",
                m_cachedSoftInfo.hasSaveData ? pal.badgeTime : pal.textSecondary);

    auto opts = buildManageRows(ent, m_cachedSoftInfo, m_lib.moveStatus(), m_cfg, isEntrySuspended(ent));
    for (auto& r : m_gameManageRowRects) r = {};

    const int n = static_cast<int>(opts.size());
    constexpr int kMaxVis = 5;
    m_gameManageCursor = std::clamp(m_gameManageCursor, 0, std::max(0, n - 1));
    if (m_gameManageCursor < m_gameManageScroll) m_gameManageScroll = m_gameManageCursor;
    if (m_gameManageCursor >= m_gameManageScroll + kMaxVis) m_gameManageScroll = m_gameManageCursor - kMaxVis + 1;
    m_gameManageScroll = std::clamp(m_gameManageScroll, 0, std::max(0, n - kMaxVis));

    float y = infoStrip.bottom() + 14.f;
    constexpr float rowH = 56.f;
    const nxui::Color dangerCol(0xF25C68FFu);

    for (int vis = 0; vis < kMaxVis; ++vis) {
        int i = m_gameManageScroll + vis;
        if (i >= n) break;
        const nxui::Rect rr{area.x + 26.f, y, area.width - 52.f, rowH - 6.f};
        m_gameManageRowRects[vis] = rr;
        const bool foc = (i == m_gameManageCursor);
        const nxui::Color hi = opts[i].danger ? dangerCol : pal.accentMint;

        if (foc) {
            ren.drawRoundedRect(rr, hi.withAlpha(0.18f), 14.f);
            ren.drawRoundedRectOutline(rr, hi, 14.f, 2.0f);
        } else {
            ren.drawRoundedRect(rr, pal.isDark ? nxui::Color(0x222630AAu) : nxui::Color(0xF7F9FCFFu), 14.f);
        }

        draw::drawGlyphCentered(ren, m_fonts.icons, opts[i].glyph, {rr.x + 26.f, rr.center().y},
                                opts[i].danger ? dangerCol : (foc ? pal.accentMint : pal.textSecondary), 21.f);
        ren.drawText(opts[i].lbl, {rr.x + 52.f, rr.y + 6.f}, &m_fonts.body,
                     opts[i].danger ? dangerCol : pal.textPrimary);
        ren.drawText(draw::ellipsize(opts[i].sub, m_fonts.micro, rr.width - 74.f),
                     {rr.x + 52.f, rr.y + 28.f}, &m_fonts.micro, pal.textMuted);
        y += rowH;
    }

    if (n > kMaxVis) {
        std::string sc = std::to_string(m_gameManageCursor + 1) + " / " + std::to_string(n);
        nxui::Vec2 scsz = m_fonts.micro.measure(sc);
        ren.drawText(sc, {area.right() - scsz.x - 28.f, area.bottom() - 24.f}, &m_fonts.micro, pal.textMuted);
    }

    ren.drawText("Up / Down: Scroll Options   •   A / Tap: Select   •   L / R: Switch Tab   •   B: Back",
                 {area.x + 28.f, area.bottom() - 24.f}, &m_fonts.micro, pal.textMuted);
}

// ═════════════════════════════════════════════════════════════════════════════
// REUSABLE 2-STEP SAFETY CONFIRMATION MODAL
// ═════════════════════════════════════════════════════════════════════════════

void CocoonApp::openConfirmModal(const std::string& title, const std::string& body,
                                 const std::string& yesLabel, bool destructive,
                                 std::function<void()> onConfirm) {
    m_confirmOpen = true;
    m_confirmTitle = title;
    m_confirmBody = body;
    m_confirmBtnLabel = yesLabel;
    m_confirmDestructive = destructive;
    m_confirmFocusYes = false;
    m_confirmAction = std::move(onConfirm);
    m_audio.play(SoundId::OpenModal);
}

void CocoonApp::handleConfirmInput(const NavDirs& nav, float dt) {
    (void)dt;
    auto& in = app().input();

    if (in.isDown(nxui::Button::B)) {
        m_confirmOpen = false;
        m_confirmAction = nullptr;
        m_audio.play(SoundId::Back);
        return;
    }

    if (nav.left || nav.right) {
        m_confirmFocusYes = !m_confirmFocusYes;
        m_audio.play(SoundId::Move);
        return;
    }

    if (in.touchUp() && in.touchDuration() < 0.35f) {
        const float tx = in.touchX(), ty = in.touchY();
        if (m_confirmCancelRect.contains(tx, ty)) {
            m_confirmOpen = false;
            m_confirmAction = nullptr;
            m_audio.play(SoundId::Back);
            return;
        }
        if (m_confirmYesRect.contains(tx, ty)) {
            auto fn = std::move(m_confirmAction);
            m_confirmOpen = false;
            m_confirmAction = nullptr;
            m_audio.play(SoundId::Select);
            if (fn) fn();
            return;
        }
    }

    if (in.isDown(nxui::Button::A)) {
        if (m_confirmFocusYes) {
            auto fn = std::move(m_confirmAction);
            m_confirmOpen = false;
            m_confirmAction = nullptr;
            m_audio.play(SoundId::Select);
            if (fn) fn();
        } else {
            m_confirmOpen = false;
            m_confirmAction = nullptr;
            m_audio.play(SoundId::Back);
        }
    }
}

void CocoonApp::renderConfirmModal(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    const nxui::Color dangerCol(0xF25C68FFu);
    const nxui::Color accent = m_confirmDestructive ? dangerCol : pal.accentMint;

    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.72f));

    const nxui::Rect card{340.f, 186.f, 600.f, 348.f};
    draw::drawShadow(ren, card, 26.f, 0.40f);
    ren.drawRoundedRect(card, pal.cardBg, 26.f);
    ren.drawRoundedRectOutline(card, accent, 26.f, 2.2f);

    draw::drawGlyphCentered(ren, m_fonts.icons,
                            m_confirmDestructive ? draw::icon::kWarning : draw::icon::kInfo,
                            {card.center().x, card.y + 46.f}, accent, 38.f);

    nxui::Vec2 tsz = m_fonts.heading.measure(m_confirmTitle);
    ren.drawText(m_confirmTitle, {card.center().x - tsz.x * 0.5f, card.y + 78.f},
                 &m_fonts.heading, pal.textPrimary);

    auto lines = draw::wrapLines(m_confirmBody, m_fonts.body, card.width - 72.f, 5);
    float ly = card.y + 122.f;
    for (const auto& ln : lines) {
        nxui::Vec2 lsz = m_fonts.body.measure(ln);
        ren.drawText(ln, {card.center().x - lsz.x * 0.5f, ly}, &m_fonts.body, pal.textSecondary);
        ly += 24.f;
    }

    const float btnW = 248.f;
    const float btnY = card.bottom() - 78.f;
    m_confirmCancelRect = {card.x + 36.f, btnY, btnW, 48.f};
    m_confirmYesRect    = {card.right() - 36.f - btnW, btnY, btnW, 48.f};

    ren.drawRoundedRect(m_confirmCancelRect,
                        !m_confirmFocusYes ? pal.accentMint.withAlpha(0.22f) : pal.cardSubtle, 24.f);
    ren.drawRoundedRectOutline(m_confirmCancelRect,
                               !m_confirmFocusYes ? pal.accentMint : pal.cardDivider,
                               24.f, !m_confirmFocusYes ? 2.2f : 1.0f);
    nxui::Vec2 csz = m_fonts.body.measure("Cancel");
    ren.drawText("Cancel", {m_confirmCancelRect.center().x - csz.x * 0.5f,
                            m_confirmCancelRect.center().y - csz.y * 0.5f - 0.5f},
                 &m_fonts.body, pal.textPrimary);

    ren.drawRoundedRect(m_confirmYesRect,
                        m_confirmFocusYes ? accent : accent.withAlpha(0.18f), 24.f);
    ren.drawRoundedRectOutline(m_confirmYesRect, accent, 24.f, m_confirmFocusYes ? 2.2f : 1.2f);
    nxui::Vec2 ysz = m_fonts.body.measure(m_confirmBtnLabel);
    ren.drawText(m_confirmBtnLabel, {m_confirmYesRect.center().x - ysz.x * 0.5f,
                                     m_confirmYesRect.center().y - ysz.y * 0.5f - 0.5f},
                 &m_fonts.body, m_confirmFocusYes ? nxui::Color::white() : accent);
}

} // namespace cocoon
