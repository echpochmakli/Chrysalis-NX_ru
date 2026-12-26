// Chrysalis-NX Full-RAM Chainloader (adapted from CardsNX / HomeNX Loader, GPL-3.0).
// Installed temporarily as sdmc:/hbmenu.nro when chrysalis-daemon launches a homebrew .nro
// or Tico retro ROM in Full-RAM mode via nx-hbloader on a donor title.
// Reads sdmc:/config/ChrysalisNX/hbl_next.txt (fallback: sdmc:/config/CocoonNX/hbl_next.txt):
//   Line 1: target .nro path (e.g. sdmc:/switch/sphaira/sphaira.nro or Tico core)
//   Line 2 (optional): full argv string (e.g. "\"core.nro\" \"rom.nds\" \"nds\"")
// When the launched .nro exits, nx-hbloader restarts us in the same PID; we restore
// the user's original sdmc:/hbmenu.nro and exit cleanly back to Chrysalis HOME!
#include <switch.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <sys/stat.h>

namespace {

constexpr const char* kNext        = "sdmc:/config/ChrysalisNX/hbl_next.txt";
constexpr const char* kLegacyNext  = "sdmc:/config/CocoonNX/hbl_next.txt";
constexpr const char* kChained     = "sdmc:/config/ChrysalisNX/hbl_chained.txt";
constexpr const char* kRunning     = "sdmc:/config/ChrysalisNX/hbl_now.txt";
constexpr const char* kOriginal    = "sdmc:/hbmenu.nro.chrysalis-original";
constexpr const char* kLegacyOrig  = "sdmc:/hbmenu.nro.cocoon-original";
constexpr const char* kHbmenu      = "sdmc:/hbmenu.nro";

bool exists(const std::string& path) {
    struct stat st{};
    return !path.empty() && stat(path.c_str(), &st) == 0;
}

void stripEol(std::string& s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
}

std::string readLine(const char* path) {
    FILE* f = std::fopen(path, "r");
    if (!f) return {};
    char buf[1024]{};
    std::fgets(buf, sizeof(buf), f);
    std::fclose(f);
    std::string line(buf);
    stripEol(line);
    return line;
}

bool readNextRequest(std::string& outPath, std::string& outArgv, const char*& usedPath) {
    usedPath = exists(kNext) ? kNext : (exists(kLegacyNext) ? kLegacyNext : nullptr);
    if (!usedPath) return false;
    FILE* f = std::fopen(usedPath, "r");
    if (!f) return false;
    char l1[1024]{};
    char l2[2048]{};
    bool ok = (std::fgets(l1, sizeof(l1), f) != nullptr);
    if (ok && std::fgets(l2, sizeof(l2), f) != nullptr) {
        outArgv = l2;
        stripEol(outArgv);
    }
    std::fclose(f);
    if (!ok) return false;
    outPath = l1;
    stripEol(outPath);
    return !outPath.empty();
}

std::string processId() {
    u64 pid = 0;
    svcGetProcessId(&pid, CUR_PROCESS_HANDLE);
    return std::to_string(pid);
}

bool chain(const std::string& path, const std::string& customArgv = "") {
    if (!exists(path) || path == kHbmenu) return false; // Never chainload ourselves
    const std::string args = customArgv.empty() ? ("\"" + path + "\"") : customArgv;
    const Result rc = envSetNextLoad(path.c_str(), args.c_str());
    if (R_FAILED(rc)) return false;
    if (FILE* f = std::fopen(kChained, "w")) {
        std::fputs(processId().c_str(), f);
        std::fclose(f);
    }
    if (FILE* f = std::fopen(kRunning, "w")) {
        std::fputs(path.c_str(), f);
        std::fclose(f);
    }
    fsdevCommitDevice("sdmc");
    return true;
}

void restoreHbmenu() {
    const char* backup = exists(kOriginal) ? kOriginal : (exists(kLegacyOrig) ? kLegacyOrig : nullptr);
    if (!backup) return;
    std::remove(kHbmenu);
    std::rename(backup, kHbmenu);
    fsdevCommitDevice("sdmc");
}

bool chainFallbackHb() {
    for (const char* p : {
             "sdmc:/switch/sphaira/sphaira.nro",
             "sdmc:/switch/sphaira.nro",
             "sdmc:/switch/ChrysalisManager/ChrysalisManager.nro",
             "sdmc:/switch/CocoonManager/CocoonManager.nro"}) {
        if (chain(p)) return true;
    }
    return false;
}

bool inForwarder() {
    u64 program = 0;
    return appletGetAppletType() == AppletType_Application
        && R_SUCCEEDED(svcGetInfo(&program, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0))
        && (program >> 56) == 0x05;
}

} // namespace

// Minimal __appInit skipping time:s and hid so we never hit HOS time session cap (0x64274)
extern "C" void __appInit(void) {
    if (R_FAILED(smInitialize())) diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_InitFail_SM));
    if (hosversionGet() == 0 && R_SUCCEEDED(setsysInitialize())) {
        SetSysFirmwareVersion fw{};
        if (R_SUCCEEDED(setsysGetFirmwareVersion(&fw)))
            hosversionSet(MAKEHOSVERSION(fw.major, fw.minor, fw.micro));
        setsysExit();
    }
    if (R_FAILED(fsInitialize())) diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_InitFail_FS));
    fsdevMountSdmc();
    const Result appletRc = appletInitialize();
    if (R_FAILED(appletRc)) diagAbortWithResult(appletRc);
}

extern "C" void __appExit(void) {
    fsdevUnmountAll();
    fsExit();
    appletExit();
    smExit();
}

int main(int argc, char** argv) {
    // 1. Target .nro already ran in this process and returned -> restore hbmenu & exit to HOME!
    if (readLine(kChained) == processId()) {
        std::remove(kChained);
        std::remove(kRunning);
        restoreHbmenu();
        fsdevCommitDevice("sdmc");
        svcExitProcess();
    }

    // 2. Forwarders passing an explicit .nro argument directly
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg.size() > 4 && arg.compare(arg.size() - 4, 4, ".nro") == 0 && chain(arg))
            return 0;
    }

    // 3. One-shot Chrysalis-NX Full-RAM launch request (supports Tico 3-arg argv!)
    std::string nextPath, nextArgv;
    const char* usedNextPath = nullptr;
    if (readNextRequest(nextPath, nextArgv, usedNextPath)) {
        if (usedNextPath) std::remove(usedNextPath);
        if (nextPath == "hbmenu" || nextPath == kHbmenu) {
            if (exists(kOriginal) || exists(kLegacyOrig)) {
                restoreHbmenu();
                if (R_SUCCEEDED(envSetNextLoad(kHbmenu, "\"sdmc:/hbmenu.nro\""))) return 0;
            }
        } else if (chain(nextPath, nextArgv)) {
            return 0;
        }
        fsdevCommitDevice("sdmc");
    }

    // 3b. In-app appletRestartProgram (e.g. Chromium NX "Back to launcher"):
    // Horizon restarts the donor Application under a fresh PID while hbl_now.txt
    // still holds the active NRO and the daemon has not exited/cleaned up.
    if (appletGetAppletType() == AppletType_Application) {
        const std::string runningPath = readLine(kRunning);
        if (!runningPath.empty() && runningPath.find("chromium-nx") != std::string::npos && exists(runningPath)) {
            if (chain(runningPath)) return 0;
        }
    }

    // 4. Forwarder exited cleanly -> return to HOME
    if (inForwarder()) svcExitProcess();

    // 5. Opened directly via Album with no pending Chrysalis request -> restore user's original hbmenu!
    if (exists(kOriginal) || exists(kLegacyOrig)) {
        restoreHbmenu();
        if (R_SUCCEEDED(envSetNextLoad(kHbmenu, "\"sdmc:/hbmenu.nro\""))) return 0;
    }

    if (chainFallbackHb()) return 0;

    fsdevCommitDevice("sdmc");
    svcExitProcess();
    return 0;
}
