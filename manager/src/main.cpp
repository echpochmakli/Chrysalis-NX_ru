// ChrysalisManager.nro — Emergency & One-Tap HOME Menu Switcher for Chrysalis-NX.
// Uses pure libnx consoleInit (zero GPU/font/RomFS dependencies) so it works reliably
// even from Applet Mode or recovery situations!
#include <switch.h>
#include <switchu/hekate_rtc.hpp>
#include <cstdio>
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
constexpr const char* kLegacyBackup      = "sdmc:/switch/CocoonNX/backups/cocoon_exefs.nsp";
constexpr const char* kPrevQlaunchBackup = "sdmc:/switch/ChrysalisNX/backups/prev_qlaunch_exefs.nsp";
constexpr const char* kSwitchuBackup     = "sdmc:/switch/CocoonNX/backups/switchu_exefs.nsp";
constexpr const char* kMenuMain          = "sdmc:/switch/ChrysalisNX/bin/menu/main";
constexpr const char* kMenuNpdm          = "sdmc:/switch/ChrysalisNX/bin/menu/main.npdm";
constexpr const char* kLegacyMenuMain    = "sdmc:/switch/CocoonNX/bin/menu/main";
constexpr const char* kLegacyMenuNpdm    = "sdmc:/switch/CocoonNX/bin/menu/main.npdm";
constexpr const char* kRecoveryFlag      = "sdmc:/config/ChrysalisNX/recovery.flag";
constexpr const char* kLegacyRecovery    = "sdmc:/config/CocoonNX/recovery.flag";
constexpr const char* kStrikesFile       = "sdmc:/config/ChrysalisNX/boot_strikes.bin";
constexpr const char* kLegacyStrikes     = "sdmc:/config/CocoonNX/boot_strikes.bin";
constexpr const char* kHbmenu            = "sdmc:/hbmenu.nro";
constexpr const char* kHbmenuOrig        = "sdmc:/hbmenu.nro.chrysalis-original";
constexpr const char* kLegacyHbmenuOrig  = "sdmc:/hbmenu.nro.cocoon-original";

bool fileExists(const char* p) {
    std::error_code ec;
    return fs::exists(p, ec) && fs::is_regular_file(p, ec);
}

uint64_t fileSize(const char* p) {
    std::error_code ec;
    auto sz = fs::file_size(p, ec);
    return ec ? 0 : static_cast<uint64_t>(sz);
}

bool copyFileAtomic(const char* src, const char* dst) {
    std::error_code ec;
    fs::create_directories(fs::path(dst).parent_path(), ec);
    std::string tmp = std::string(dst) + ".tmp";
    std::ifstream in(src, std::ios::binary);
    if (!in) return false;
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    char buf[65536];
    while (in) {
        in.read(buf, sizeof(buf));
        std::streamsize n = in.gcount();
        if (n > 0) out.write(buf, n);
    }
    out.flush();
    if (!out.good()) {
        out.close();
        fs::remove(tmp, ec);
        return false;
    }
    out.close();
    fs::remove(dst, ec);
    fs::rename(tmp, dst, ec);
    fsdevCommitDevice("sdmc");
    return !ec;
}

const char* resolveChrysalisBackup() {
    if (fileExists(kChrysalisBackup)) return kChrysalisBackup;
    if (fileExists(kLegacyBackup))    return kLegacyBackup;
    return nullptr;
}

const char* resolvePrevQlaunchBackup() {
    if (fileExists(kPrevQlaunchBackup)) return kPrevQlaunchBackup;
    if (fileExists(kSwitchuBackup))     return kSwitchuBackup;
    return nullptr;
}

bool hasMenuExefsInstalled() {
    return (fileExists(kMenuMain) && fileExists(kMenuNpdm)) ||
           (fileExists(kLegacyMenuMain) && fileExists(kLegacyMenuNpdm));
}

std::string detectActiveHome() {
    if (!fileExists(kActiveNsp)) return "Stock Horizon OS (Custom HOME Disabled)";
    uint64_t curSz = fileSize(kActiveNsp);
    const char* chBak = resolveChrysalisBackup();
    const char* pvBak = resolvePrevQlaunchBackup();
    uint64_t chSz = chBak ? fileSize(chBak) : 0;
    uint64_t pvSz = pvBak ? fileSize(pvBak) : 0;
    if (chSz > 0 && curSz == chSz) return "Chrysalis-NX (Active)";
    if (pvSz > 0 && curSz == pvSz) return "Previous QLaunch Backup (Active)";
    return "Custom QLaunch (" + std::to_string(curSz / 1024) + " KiB)";
}

int readStrikes() {
    for (const char* p : {kStrikesFile, kLegacyStrikes}) {
        std::ifstream f(p, std::ios::binary);
        if (!f) continue;
        uint32_t v = 0;
        f.read(reinterpret_cast<char*>(&v), sizeof(v));
        if (f) return static_cast<int>(v);
    }
    return 0;
}

bool rebootToHekateNow() {
    fsdevCommitDevice("sdmc");
    SetSysProductModel model = SetSysProductModel_Invalid;
    if (R_SUCCEEDED(setsysInitialize())) {
        setsysGetProductModel(&model);
        setsysExit();
    }
    if (model != SetSysProductModel_Nx) {
        if (!switchu::hekate_rtc::requestMenuOnNextBoot()) return false;
        if (R_SUCCEEDED(spsmInitialize())) {
            spsmShutdown(true);
            spsmExit();
        }
        return true;
    }
    // Erista: send payload via bpc:ams
    const char* payloadPath = nullptr;
    for (const char* cand : {"sdmc:/bootloader/update.bin", "sdmc:/atmosphere/reboot_payload.bin"}) {
        if (fileExists(cand) && fileSize(cand) <= 0x24000) {
            payloadPath = cand;
            break;
        }
    }
    if (!payloadPath) return false;
    alignas(0x1000) static u8 payload[0x24000]{};
    std::memset(payload, 0, sizeof(payload));
    FILE* f = std::fopen(payloadPath, "rb");
    if (!f) return false;
    size_t got = std::fread(payload, 1, sizeof(payload), f);
    std::fclose(f);
    if (got == 0) return false;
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
    if (R_FAILED(rc)) return false;
    if (R_SUCCEEDED(bpcInitialize())) {
        bpcRebootSystem();
        bpcExit();
    }
    return true;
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
                        if (fileExists(kActiveNsp) && !fileExists(kPrevQlaunchBackup) &&
                            fileSize(kActiveNsp) != fileSize(bak)) {
                            backedUpPrev = copyFileAtomic(kActiveNsp, kPrevQlaunchBackup);
                        }
                        if (copyFileAtomic(bak, kActiveNsp)) {
                            fs::remove(kStrikesFile, ec);
                            fs::remove(kLegacyStrikes, ec);
                            fsdevCommitDevice("sdmc");
                            statusMsg = backedUpPrev
                                ? "SUCCESS: Previous QLaunch backed up & Chrysalis activated! Choose Option 6 to Reboot."
                                : "SUCCESS: Chrysalis activated! Choose Option 6 to Reboot.";
                        } else {
                            statusMsg = "ERROR: Failed to copy Chrysalis exefs.nsp!";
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
                    if (fileExists(kRecoveryFlag) || fileExists(kLegacyRecovery)) {
                        fs::remove(kRecoveryFlag, ec);
                        fs::remove(kLegacyRecovery, ec);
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
                    fs::remove(kLegacyStrikes, ec);
                    for (const char* p : {
                             "sdmc:/config/ChrysalisNX/hbl_next.txt",
                             "sdmc:/config/ChrysalisNX/hbl_chained.txt",
                             "sdmc:/config/ChrysalisNX/hbl_now.txt",
                             "sdmc:/config/CocoonNX/hbl_next.txt",
                             "sdmc:/config/CocoonNX/hbl_chained.txt",
                             "sdmc:/config/CocoonNX/hbl_now.txt"}) {
                        ec.clear();
                        fs::remove(p, ec);
                    }
                    for (const char* orig : {kHbmenuOrig, kLegacyHbmenuOrig}) {
                        if (fileExists(orig)) {
                            ec.clear();
                            fs::remove(kHbmenu, ec);
                            ec.clear();
                            fs::rename(orig, kHbmenu, ec);
                            break;
                        }
                    }
                    fsdevCommitDevice("sdmc");
                    statusMsg = "Cleared strikes, chainloader flags & restored original hbmenu.nro (if swapped).";
                    break;
                case 5: // Reboot Console
                    fsdevCommitDevice("sdmc");
                    if (R_SUCCEEDED(spsmInitialize())) {
                        spsmShutdown(true);
                        spsmExit();
                    }
                    statusMsg = "Reboot requested...";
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
            std::printf("  Safe Mode Flag   : %s\n", (fileExists(kRecoveryFlag) || fileExists(kLegacyRecovery)) ? "\x1b[33mENABLED (recovery.flag)\x1b[0m" : "Off");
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
