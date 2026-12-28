// ChrysalisManager.nro — Emergency & One-Tap HOME Menu Switcher for Chrysalis-NX.
// Uses pure libnx consoleInit (zero GPU/font/RomFS dependencies) so it works reliably
// even from Applet Mode or recovery situations!
#include <switch.h>
#include <switchu/hekate_rtc.hpp>
#include <malloc.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

constexpr const char* kActiveNsp         = "sdmc:/atmosphere/contents/0100000000001000/exefs.nsp";
constexpr const char* kDisabledNsp       = "sdmc:/atmosphere/contents/0100000000001000/exefs.nsp.disabled";
constexpr const char* kChrysalisBackup   = "sdmc:/switch/ChrysalisNX/backups/chrysalis_exefs.nsp";
constexpr const char* kPrevQlaunchBackup = "sdmc:/switch/ChrysalisNX/backups/prev_qlaunch_exefs.nsp";
constexpr const char* kMenuMain          = "sdmc:/switch/ChrysalisNX/bin/menu/main";
constexpr const char* kMenuNpdm          = "sdmc:/switch/ChrysalisNX/bin/menu/main.npdm";
constexpr const char* kRecoveryFlag      = "sdmc:/config/ChrysalisNX/recovery.flag";
constexpr const char* kStrikesFile       = "sdmc:/config/ChrysalisNX/boot_strikes.bin";
constexpr const char* kHbmenu            = "sdmc:/hbmenu.nro";
constexpr const char* kHbmenuOrig        = "sdmc:/hbmenu.nro.chrysalis-original";

bool fileExists(const char* p) {
    std::error_code ec;
    return fs::exists(p, ec) && fs::is_regular_file(p, ec);
}

uint64_t fileSize(const char* p) {
    std::error_code ec;
    auto sz = fs::file_size(p, ec);
    return ec ? 0 : static_cast<uint64_t>(sz);
}

bool fileHashFnv1a(const char* p, uint64_t& outHash, uint64_t& outSize) {
    outHash = 0;
    outSize = 0;
    std::ifstream in(p, std::ios::binary);
    if (!in) return false;
    uint64_t h = 14695981039346656037ULL;
    uint64_t total = 0;
    char buf[65536];
    while (in) {
        in.read(buf, sizeof(buf));
        const std::streamsize n = in.gcount();
        if (n > 0) {
            for (std::streamsize i = 0; i < n; ++i) {
                h ^= static_cast<unsigned char>(buf[i]);
                h *= 1099511628211ULL;
            }
            total += static_cast<uint64_t>(n);
        }
    }
    if (in.bad() || total == 0) return false;
    outHash = h;
    outSize = total;
    return true;
}

bool filesHaveSameContent(const char* a, const char* b) {
    if (!a || !b) return false;
    const uint64_t szA = fileSize(a);
    const uint64_t szB = fileSize(b);
    if (szA == 0 || szA != szB) return false;
    uint64_t hA = 0, sA = 0, hB = 0, sB = 0;
    return fileHashFnv1a(a, hA, sA) && fileHashFnv1a(b, hB, sB)
        && sA == sB && hA == hB;
}

bool copyFileAtomic(const char* src, const char* dst) {
    std::error_code ec;
    fs::create_directories(fs::path(dst).parent_path(), ec);
    const std::string tmp = std::string(dst) + ".tmp";
    const std::string bak = std::string(dst) + ".bak";
    fs::remove(tmp, ec);
    ec.clear();

    uint64_t total = 0;
    {
        std::ifstream in(src, std::ios::binary);
        if (!in) return false;
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        char buf[65536];
        while (in) {
            in.read(buf, sizeof(buf));
            const std::streamsize n = in.gcount();
            if (n > 0) {
                out.write(buf, n);
                if (!out.good()) break;
                total += static_cast<uint64_t>(n);
            }
        }
        const bool readFailed = in.bad();
        out.flush();
        const bool writeOk = out.good();
        out.close();
        const bool closeOk = static_cast<bool>(out);
        if (readFailed || !writeOk || !closeOk || total == 0) {
            fs::remove(tmp, ec);
            return false;
        }
    }

    const bool hadDst = fileExists(dst);
    if (hadDst) {
        fs::remove(bak, ec);
        ec.clear();
        fs::rename(dst, bak, ec);
        if (ec) {
            fs::remove(tmp, ec);
            return false;
        }
    }

    ec.clear();
    fs::rename(tmp, dst, ec);
    if (ec) {
        std::error_code restoreEc;
        if (hadDst)
            fs::rename(bak, dst, restoreEc);
        fs::remove(tmp, restoreEc);
        fsdevCommitDevice("sdmc");
        return false;
    }

    const Result commitRc = fsdevCommitDevice("sdmc");
    if (R_FAILED(commitRc)) {
        std::error_code restoreEc;
        if (hadDst) {
            fs::remove(dst, restoreEc);
            restoreEc.clear();
            fs::rename(bak, dst, restoreEc);
            fsdevCommitDevice("sdmc");
        }
        return false;
    }

    if (hadDst) {
        ec.clear();
        fs::remove(bak, ec);
        fsdevCommitDevice("sdmc");
    }
    return true;
}

const char* resolveChrysalisBackup() {
    if (fileExists(kChrysalisBackup)) return kChrysalisBackup;
    return nullptr;
}

const char* resolvePrevQlaunchBackup() {
    if (fileExists(kPrevQlaunchBackup)) return kPrevQlaunchBackup;
    return nullptr;
}

bool hasMenuExefsInstalled() {
    return fileExists(kMenuMain) && fileExists(kMenuNpdm);
}

std::string detectActiveHome() {
    if (!fileExists(kActiveNsp)) return "Stock Horizon OS (Custom HOME Disabled)";
    const char* chBak = resolveChrysalisBackup();
    const char* pvBak = resolvePrevQlaunchBackup();
    if (chBak && filesHaveSameContent(kActiveNsp, chBak)) return "Chrysalis-NX (Active)";
    if (pvBak && filesHaveSameContent(kActiveNsp, pvBak)) return "Previous QLaunch Backup (Active)";
    const uint64_t curSz = fileSize(kActiveNsp);
    return "Custom QLaunch (" + std::to_string(curSz / 1024) + " KiB)";
}

int readStrikes() {
    std::ifstream f(kStrikesFile, std::ios::binary);
    if (!f) return 0;
    uint32_t v = 0;
    f.read(reinterpret_cast<char*>(&v), sizeof(v));
    return f ? static_cast<int>(v) : 0;
}

bool spsmRebootNow() {
    if (R_FAILED(spsmInitialize()))
        return false;
    const Result rc = spsmShutdown(true);
    spsmExit();
    return R_SUCCEEDED(rc);
}

bool rebootToHekateNow() {
    if (R_FAILED(fsdevCommitDevice("sdmc")))
        return false;

    SetSysProductModel model = SetSysProductModel_Invalid;
    if (R_SUCCEEDED(setsysInitialize())) {
        if (R_FAILED(setsysGetProductModel(&model)))
            model = SetSysProductModel_Invalid;
        setsysExit();
    }
    if (model == SetSysProductModel_Invalid)
        return false;

    if (model != SetSysProductModel_Nx) {
        if (!switchu::hekate_rtc::requestMenuOnNextBoot()) return false;
        return spsmRebootNow();
    }
    // Erista: send payload via bpc:ams
    const char* payloadPath = nullptr;
    for (const char* cand : {"sdmc:/bootloader/update.bin", "sdmc:/atmosphere/reboot_payload.bin"}) {
        const uint64_t sz = fileSize(cand);
        if (fileExists(cand) && sz > 0 && sz <= 0x24000) {
            payloadPath = cand;
            break;
        }
    }
    if (!payloadPath) return false;
    constexpr size_t kPayloadSize = 0x24000;
    u8* payload = static_cast<u8*>(memalign(0x1000, kPayloadSize));
    if (!payload) return false;
    std::memset(payload, 0, kPayloadSize);
    FILE* f = std::fopen(payloadPath, "rb");
    if (!f) {
        std::free(payload);
        return false;
    }
    const size_t got = std::fread(payload, 1, kPayloadSize, f);
    const bool readErr = std::ferror(f) != 0;
    std::fclose(f);
    if (readErr || got == 0) {
        std::free(payload);
        return false;
    }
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
    std::free(payload);
    if (R_FAILED(rc)) return false;
    return spsmRebootNow();
}

} // namespace

int main(int argc, char** argv) {
    (void)argc; (void)argv;
    consoleInit(NULL);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);

    int cursor = 0;
    std::string statusMsg = "Ready. Use D-Pad Up/Down and press A to apply an action.";

    const char* labels[] = {
        "1. Enable Chrysalis as Default HOME Menu",
        "2. Restore Previous QLaunch Backup",
        "3. Disable Custom HOME (Revert to Stock Horizon OS)",
        "4. Toggle Safe Mode (recovery.flag)",
        "5. Clear Boot Strikes, Chainloader Flags & Restore hbmenu.nro",
        "6. Reboot Console Now",
        "7. Reboot to Hekate Menu",
        "8. Exit Chrysalis Manager",
    };
    constexpr int kCount = 8;

    bool dirty = true;
    while (appletMainLoop()) {
        padUpdate(&pad);
        u64 kDown = padGetButtonsDown(&pad);

        if (kDown & (HidNpadButton_Plus | HidNpadButton_B)) break;
        if (kDown & HidNpadButton_AnyUp)   { cursor = (cursor + kCount - 1) % kCount; dirty = true; }
        if (kDown & HidNpadButton_AnyDown) { cursor = (cursor + 1) % kCount;          dirty = true; }

        if (kDown & HidNpadButton_A) {
            std::error_code ec;
            switch (cursor) {
                case 0: { // Enable Chrysalis-NX
                    const char* bak = resolveChrysalisBackup();
                    if (!bak) {
                        statusMsg = "ERROR: Daemon backup missing (" + std::string(kChrysalisBackup) + ")";
                    } else if (!hasMenuExefsInstalled()) {
                        statusMsg = "ERROR: Menu ExeFS missing (/switch/ChrysalisNX/bin/menu/main + main.npdm)!";
                    } else {
                        // Auto-backup any pre-existing custom QLaunch (e.g. SwitchU/CardsNX/uLaunch) before replacing!
                        bool backedUpPrev = false;
                        bool backupAborted = false;
                        if (fileExists(kActiveNsp) && !fileExists(kPrevQlaunchBackup) &&
                            !filesHaveSameContent(kActiveNsp, bak)) {
                            backedUpPrev = copyFileAtomic(kActiveNsp, kPrevQlaunchBackup);
                            if (!backedUpPrev) {
                                backupAborted = true;
                                statusMsg = "ERROR: Failed to back up previous QLaunch — aborting Enable!";
                            }
                        }
                        if (!backupAborted) {
                            if (copyFileAtomic(bak, kActiveNsp)) {
                                fs::remove(kStrikesFile, ec);
                                fsdevCommitDevice("sdmc");
                                statusMsg = backedUpPrev
                                    ? "SUCCESS: Previous QLaunch backed up & Chrysalis activated! Choose Option 6 to Reboot."
                                    : "SUCCESS: Chrysalis activated! Choose Option 6 to Reboot.";
                            } else {
                                statusMsg = "ERROR: Failed to copy Chrysalis exefs.nsp!";
                            }
                        }
                    }
                    break;
                }
                case 1: { // Restore Previous QLaunch Backup
                    const char* prev = resolvePrevQlaunchBackup();
                    if (!prev) {
                        statusMsg = "ERROR: No previous QLaunch backup found.";
                    } else if (copyFileAtomic(prev, kActiveNsp)) {
                        fsdevCommitDevice("sdmc");
                        statusMsg = "SUCCESS: Previous QLaunch restored! Choose Option 6 to Reboot.";
                    } else {
                        statusMsg = "ERROR: Failed to restore previous QLaunch exefs.nsp!";
                    }
                    break;
                }
                case 2: // Disable Custom HOME -> Stock Horizon
                    if (fileExists(kActiveNsp)) {
                        fs::remove(kDisabledNsp, ec);
                        ec.clear();
                        fs::rename(kActiveNsp, kDisabledNsp, ec);
                        fsdevCommitDevice("sdmc");
                        statusMsg = !ec ? "SUCCESS: Custom HOME disabled! Reboot for Stock Horizon OS."
                                        : "ERROR: Could not rename exefs.nsp!";
                    } else {
                        statusMsg = "Already using Stock Horizon OS (exefs.nsp not active).";
                    }
                    break;
                case 3: // Toggle recovery.flag
                    fs::create_directories("sdmc:/config/ChrysalisNX", ec);
                    if (fileExists(kRecoveryFlag)) {
                        fs::remove(kRecoveryFlag, ec);
                        fsdevCommitDevice("sdmc");
                        statusMsg = "Safe Mode DISABLED (recovery.flag removed).";
                    } else {
                        std::ofstream f(kRecoveryFlag, std::ios::binary | std::ios::trunc);
                        f.close();
                        fsdevCommitDevice("sdmc");
                        statusMsg = "Safe Mode ENABLED (Discord/SGDB/BGM paused on next boot).";
                    }
                    break;
                case 4: // Clear strikes + chainloader flags + restore hbmenu
                    fs::remove(kStrikesFile, ec);
                    for (const char* p : {
                             "sdmc:/config/ChrysalisNX/hbl_next.txt",
                             "sdmc:/config/ChrysalisNX/hbl_chained.txt",
                             "sdmc:/config/ChrysalisNX/hbl_now.txt"}) {
                        ec.clear();
                        fs::remove(p, ec);
                    }
                    if (fileExists(kHbmenuOrig)) {
                        const std::string hbBak = std::string(kHbmenu) + ".bak";
                        const bool hadHb = fileExists(kHbmenu);
                        ec.clear();
                        if (hadHb) {
                            fs::remove(hbBak, ec);
                            ec.clear();
                            fs::rename(kHbmenu, hbBak, ec);
                        }
                        if (!ec) {
                            fs::rename(kHbmenuOrig, kHbmenu, ec);
                            if (ec && hadHb) {
                                std::error_code restoreEc;
                                fs::rename(hbBak, kHbmenu, restoreEc);
                            } else if (!ec && hadHb) {
                                std::error_code rmEc;
                                fs::remove(hbBak, rmEc);
                            }
                        }
                    }
                    fsdevCommitDevice("sdmc");
                    statusMsg = "Cleared strikes, chainloader flags & restored original hbmenu.nro (if swapped).";
                    break;
                case 5: // Reboot Console
                    fsdevCommitDevice("sdmc");
                    statusMsg = spsmRebootNow()
                        ? "Reboot requested..."
                        : "ERROR: spsmShutdown(true) failed!";
                    break;
                case 6: // Reboot to Hekate
                    if (!rebootToHekateNow()) {
                        statusMsg = "ERROR: Hekate payload/RTC request failed (check bootloader/update.bin).";
                    }
                    break;
                case 7:
                    goto done;
            }
            dirty = true;
        }

        if (dirty) {
            dirty = false;
            consoleClear();
            std::printf("\x1b[1;36m============================================================\x1b[0m\n");
            std::printf("\x1b[1;32m              CHRYSALIS-NX HOME MENU MANAGER\x1b[0m\n");
            std::printf("\x1b[1;36m============================================================\x1b[0m\n\n");

            std::printf("  Active HOME Menu : \x1b[1;33m%s\x1b[0m\n", detectActiveHome().c_str());
            std::printf("  Chrysalis Backup : %s   (Menu ExeFS: %s)\n",
                        resolveChrysalisBackup() ? "\x1b[32mPresent\x1b[0m" : "\x1b[31mMissing\x1b[0m",
                        hasMenuExefsInstalled() ? "\x1b[32mOK\x1b[0m" : "\x1b[31mMissing\x1b[0m");
            std::printf("  Previous Backup  : %s\n", resolvePrevQlaunchBackup() ? "\x1b[32mPresent\x1b[0m" : "\x1b[33mNot Found\x1b[0m");
            std::printf("  Safe Mode Flag   : %s\n", fileExists(kRecoveryFlag) ? "\x1b[33mENABLED (recovery.flag)\x1b[0m" : "Off");
            std::printf("  Boot Strikes     : %d / 3\n\n", readStrikes());

            for (int i = 0; i < kCount; ++i) {
                if (i == cursor) {
                    std::printf("  \x1b[1;32m> %s\x1b[0m\n", labels[i]);
                } else {
                    std::printf("    %s\n", labels[i]);
                }
            }

            std::printf("\n\x1b[36m------------------------------------------------------------\x1b[0m\n");
            std::printf("  Status: \x1b[1;37m%s\x1b[0m\n", statusMsg.c_str());
            std::printf("\x1b[36m------------------------------------------------------------\x1b[0m\n");
            std::printf("  [Up/Down] Select   [A] Confirm   [B / +] Exit\n");
            consoleUpdate(NULL);
        }
    }

done:
    consoleExit(NULL);
    return 0;
}
