// ChrysalisManager.nro — Emergency & One-Tap HOME Menu Switcher for Chrysalis-NX.
// Uses pure libnx consoleInit (zero GPU/font/RomFS dependencies) so it works reliably
// even from Applet Mode or recovery situations!
#include <switch.h>
#include "ConsoleRu.hpp"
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
    if (!fileExists(kActiveNsp)) return "Штатная Horizon OS (стороннее меню HOME отключено)";
    const char* chBak = resolveChrysalisBackup();
    const char* pvBak = resolvePrevQlaunchBackup();
    if (chBak && filesHaveSameContent(kActiveNsp, chBak)) return "Chrysalis-NX (активно)";
    if (pvBak && filesHaveSameContent(kActiveNsp, pvBak)) return "Предыдущее меню QLaunch (активно)";
    const uint64_t curSz = fileSize(kActiveNsp);
    return "Стороннее меню QLaunch (" + std::to_string(curSz / 1024) + " КиБ)";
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
    PrintConsole* console = consoleInit(NULL);
    auto printLine = [console](const char* format, auto... args) {
        char line[512];
        std::snprintf(line, sizeof(line), format, args...);
        recovery::print(console, line);
    };
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);

    int cursor = 0;
    std::string statusMsg = "Выберите действие кнопками вверх/вниз и нажмите A.";

    const char* labels[] = {
        "1. Сделать Chrysalis основным меню HOME",
        "2. Восстановить предыдущее меню QLaunch из копии",
        "3. Отключить стороннее меню HOME и вернуть штатную Horizon OS",
        "4. Включить или выключить безопасный режим (recovery.flag)",
        "5. Сбросить счётчик сбоев и флаги загрузчика, вернуть hbmenu.nro",
        "6. Перезагрузить консоль сейчас",
        "7. Перезагрузить в меню Hekate",
        "8. Выйти из Chrysalis Manager",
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
                        statusMsg = "Ошибка: нет копии службы (" + std::string(kChrysalisBackup) + ")";
                    } else if (!hasMenuExefsInstalled()) {
                        statusMsg = "Нет ExeFS меню (/switch/ChrysalisNX/bin/menu/main + main.npdm)!";
                    } else {
                        // Auto-backup any pre-existing custom QLaunch (e.g. SwitchU/CardsNX/uLaunch) before replacing!
                        bool backedUpPrev = false;
                        bool backupAborted = false;
                        if (fileExists(kActiveNsp) && !fileExists(kPrevQlaunchBackup) &&
                            !filesHaveSameContent(kActiveNsp, bak)) {
                            backedUpPrev = copyFileAtomic(kActiveNsp, kPrevQlaunchBackup);
                            if (!backedUpPrev) {
                                backupAborted = true;
                                statusMsg = "Сбой копирования прежнего QLaunch. Включение отменено!";
                            }
                        }
                        if (!backupAborted) {
                            if (copyFileAtomic(bak, kActiveNsp)) {
                                fs::remove(kStrikesFile, ec);
                                fsdevCommitDevice("sdmc");
                                statusMsg = backedUpPrev
                                    ? "Копия QLaunch создана, Chrysalis включено. Перезапуск: пункт 6."
                                    : "Chrysalis включено. Для перезагрузки выберите пункт 6.";
                            } else {
                                statusMsg = "Ошибка копирования exefs.nsp Chrysalis!";
                            }
                        }
                    }
                    break;
                }
                case 1: { // Restore Previous QLaunch Backup
                    const char* prev = resolvePrevQlaunchBackup();
                    if (!prev) {
                        statusMsg = "Копия предыдущего QLaunch не найдена.";
                    } else if (copyFileAtomic(prev, kActiveNsp)) {
                        fsdevCommitDevice("sdmc");
                        statusMsg = "QLaunch восстановлено. Для перезагрузки выберите пункт 6.";
                    } else {
                        statusMsg = "Не удалось восстановить exefs.nsp предыдущего QLaunch!";
                    }
                    break;
                }
                case 2: // Disable Custom HOME -> Stock Horizon
                    if (fileExists(kActiveNsp)) {
                        fs::remove(kDisabledNsp, ec);
                        ec.clear();
                        fs::rename(kActiveNsp, kDisabledNsp, ec);
                        fsdevCommitDevice("sdmc");
                        statusMsg = !ec ? "Стороннее меню отключено. Перезапустите для входа в Horizon OS."
                                        : "Не удалось переименовать exefs.nsp!";
                    } else {
                        statusMsg = "Уже используется Horizon OS (exefs.nsp неактивен).";
                    }
                    break;
                case 3: // Toggle recovery.flag
                    fs::create_directories("sdmc:/config/ChrysalisNX", ec);
                    if (fileExists(kRecoveryFlag)) {
                        fs::remove(kRecoveryFlag, ec);
                        fsdevCommitDevice("sdmc");
                        statusMsg = "Безопасный режим отключён (recovery.flag удалён).";
                    } else {
                        std::ofstream f(kRecoveryFlag, std::ios::binary | std::ios::trunc);
                        f.close();
                        fsdevCommitDevice("sdmc");
                        statusMsg = "Безопасный режим включён. При старте без Discord, SGDB и музыки.";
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
                    statusMsg = "Сбои и флаги сброшены. Подмена hbmenu.nro отменена, если была.";
                    break;
                case 5: // Reboot Console
                    fsdevCommitDevice("sdmc");
                    statusMsg = spsmRebootNow()
                        ? "Запрошена перезагрузка..."
                        : "Ошибка вызова spsmShutdown(true)!";
                    break;
                case 6: // Reboot to Hekate
                    if (!rebootToHekateNow()) {
                        statusMsg = "Ошибка запуска Hekate (payload/RTC). Проверьте bootloader/update.bin.";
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
            printLine("\x1b[1;36m============================================================\x1b[0m\n");
            printLine("\x1b[1;32m              CHRYSALIS-NX: УПРАВЛЕНИЕ МЕНЮ HOME\x1b[0m\n");
            printLine("\x1b[1;36m============================================================\x1b[0m\n\n");

            printLine("  Активное меню HOME : \x1b[1;33m%s\x1b[0m\n", detectActiveHome().c_str());
            printLine("  Копия Chrysalis    : %s   (ExeFS меню: %s)\n",
                        resolveChrysalisBackup() ? "\x1b[32mЕсть\x1b[0m" : "\x1b[31mНет\x1b[0m",
                        hasMenuExefsInstalled() ? "\x1b[32mOK\x1b[0m" : "\x1b[31mНет\x1b[0m");
            printLine("  Предыдущая копия   : %s\n", resolvePrevQlaunchBackup() ? "\x1b[32mЕсть\x1b[0m" : "\x1b[33mНе найдена\x1b[0m");
            printLine("  Безопасный режим   : %s\n", fileExists(kRecoveryFlag) ? "\x1b[33mВКЛ (recovery.flag)\x1b[0m" : "Выкл.");
            printLine("  Сбои при запуске   : %d / 3\n\n", readStrikes());

            for (int i = 0; i < kCount; ++i) {
                if (i == cursor) {
                    printLine("  \x1b[1;32m> %s\x1b[0m\n", labels[i]);
                } else {
                    printLine("    %s\n", labels[i]);
                }
            }

            printLine("\n\x1b[36m------------------------------------------------------------\x1b[0m\n");
            printLine("  Статус: \x1b[1;37m%s\x1b[0m\n", statusMsg.c_str());
            printLine("\x1b[36m------------------------------------------------------------\x1b[0m\n");
            printLine("  [Вверх/вниз] Выбор   [A] Подтвердить   [B / +] Выход\n");
            consoleUpdate(NULL);
        }
    }

done:
    consoleExit(NULL);
    return 0;
}
