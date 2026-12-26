#include "core/AssetPath.hpp"
#include "core/DisplayFit.hpp"
#include "ui/CocoonApp.hpp"
#include <nxui/Application.hpp>
#include <nxui/core/Renderer.hpp>
#include <SDL2/SDL.h>
#include <SDL2/SDL_ttf.h>
#include <curl/curl.h>
#include <switch.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <memory>

namespace {
std::atomic<bool> g_lingeringNet{false};
#ifdef COCOON_QLAUNCH
u64 g_managedLayerId = 0;
int g_lastOpMode = -1;
#endif
} // namespace

namespace cocoon::display {

void setLingeringNetworkThreads(bool lingering) {
    if (lingering) g_lingeringNet.store(true);
}
bool hasLingeringNetworkThreads() {
    return g_lingeringNet.load();
}

bool notifyOmmTvSettingsChanged() {
    Service omm{};
    if (R_FAILED(smGetService(&omm, "omm"))) return false;
    Result rc = serviceDispatch(&omm, 13); // UpdateDefaultDisplayResolution
    serviceClose(&omm);
    return R_SUCCEEDED(rc);
}

bool readTvUnderscan(uint32_t& outUnderscan) {
    SetSysTvSettings tv{};
    if (R_FAILED(setsysGetTvSettings(&tv))) return false;
    outUnderscan = std::clamp<uint32_t>(tv.underscan, 0u, 20u);
    return true;
}

bool setTvUnderscanAndApply(uint32_t underscan) {
    SetSysTvSettings tv{};
    if (R_FAILED(setsysGetTvSettings(&tv))) return false;
    tv.underscan = std::clamp<uint32_t>(underscan, 0u, 20u);
    if (R_FAILED(setsysSetTvSettings(&tv))) return false;
    notifyOmmTvSettingsChanged(); // Best-effort live display refresh
    return true;
}

bool applyScreenFit(int operationMode) {
#ifdef COCOON_QLAUNCH
    if (g_managedLayerId == 0) return false;
    ViLayer layer{};
    layer.initialized = true;
    layer.layer_id = g_managedLayerId;

    int resolved = operationMode;
    if (resolved >= 0) g_lastOpMode = resolved;
    else if (g_lastOpMode >= 0) resolved = g_lastOpMode;
    else resolved = static_cast<int>(appletGetOperationMode());

    if (resolved != static_cast<int>(AppletOperationMode_Console)) {
        Result rc = viSetLayerSize(&layer, 1280, 720);
        if (R_SUCCEEDED(rc)) viSetLayerPosition(&layer, 0.f, 0.f);
        return R_SUCCEEDED(rc);
    }

    Result rc = viSetLayerSize(&layer, 1920, 1080);
    if (R_SUCCEEDED(rc)) viSetLayerPosition(&layer, 0.f, 0.f);
    notifyOmmTvSettingsChanged();
    return R_SUCCEEDED(rc);
#else
    (void)operationMode;
    return true;
#endif
}

} // namespace cocoon::display

extern "C" {
#ifdef COCOON_QLAUNCH
    u32 __nx_applet_type = AppletType_LibraryApplet;
    u32 __nx_fs_num_sessions = 3;
    TimeServiceType __nx_time_service_type = TimeServiceType_Menu;

    void __libnx_init_time(void);
    void __nx_win_init(void);
    void __nx_win_exit(void);
    extern u64 __nx_vi_layer_id;
    extern char* fake_heap_start;
    extern char* fake_heap_end;

    static size_t g_cocoonHeapSize = 0;

    void __libnx_initheap(void) {
        static constexpr size_t kHeadroom = 64u * 1024u * 1024u;
        static constexpr size_t kLadder[] = {
            288u * 1024u * 1024u,
            256u * 1024u * 1024u,
            224u * 1024u * 1024u,
            192u * 1024u * 1024u,
            160u * 1024u * 1024u,
            128u * 1024u * 1024u,
            96u  * 1024u * 1024u,
        };
        size_t ceiling = 0;
        u64 total = 0, used = 0;
        if (R_SUCCEEDED(svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0)) &&
            R_SUCCEEDED(svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0)) &&
            total > used) {
            const size_t avail = static_cast<size_t>(total - used);
            ceiling = (avail > kHeadroom) ? (avail - kHeadroom) : 0;
        }
        const size_t minRung = kLadder[std::size(kLadder) - 1];
        void* addr = nullptr;
        size_t granted = 0;
        for (size_t req : kLadder) {
            if (ceiling != 0 && req > ceiling && req > minRung) continue;
            if (R_SUCCEEDED(svcSetHeapSize(&addr, req)) && addr) {
                granted = req;
                break;
            }
        }
        g_cocoonHeapSize = granted;
        fake_heap_start = static_cast<char*>(addr);
        fake_heap_end   = static_cast<char*>(addr) + granted;
    }
} // extern "C"

namespace cocoon {
size_t cocoonHeapSizeBytes() { return g_cocoonHeapSize; }
} // namespace cocoon

extern "C" {

    static bool g_okNs = false, g_okAcc = false, g_okPdm = false, g_okPsm = false;
    static bool g_okNifm = false, g_okTime = false, g_okLbl = false, g_okPl = false;
    static bool g_okCapsa = false, g_okSetsys = false, g_okSet = false, g_okHidsys = false;
    static bool g_okSpsm = false, g_okSock = false;

    void __appInit(void) {
        if (R_FAILED(smInitialize())) diagAbortWithResult(MAKERESULT(Module_Libnx, 500));
        if (R_FAILED(fsInitialize())) diagAbortWithResult(MAKERESULT(Module_Libnx, 501));
        if (R_FAILED(appletInitialize())) diagAbortWithResult(MAKERESULT(Module_Libnx, 502));
        hidInitialize();

        Result timeRc = timeInitialize();
        for (int a = 0; a < 3 && R_FAILED(timeRc); ++a) {
            svcSleepThread(50'000'000ULL);
            timeExit();
            timeRc = timeInitialize();
        }
        g_okTime = R_SUCCEEDED(timeRc);
        if (g_okTime) __libnx_init_time();

        g_okSetsys = R_SUCCEEDED(setsysInitialize());
        g_okSet    = R_SUCCEEDED(setInitialize());
        g_okHidsys = R_SUCCEEDED(hidsysInitialize());
        g_okPl     = R_SUCCEEDED(plInitialize(PlServiceType_User));
        g_okPsm    = R_SUCCEEDED(psmInitialize());
        g_okLbl    = R_SUCCEEDED(lblInitialize());
        g_okAcc    = R_SUCCEEDED(accountInitialize(AccountServiceType_System));
        g_okPdm    = R_SUCCEEDED(pdmqryInitialize());
        g_okNifm   = R_SUCCEEDED(nifmInitialize(NifmServiceType_User));
        g_okCapsa  = R_SUCCEEDED(capsaInitialize());
        g_okSpsm   = R_SUCCEEDED(spsmInitialize());

        // Mandatory in custom __appInit: populate hosversionGet() so ns/hid/vi/haze work!
        if (g_okSetsys) {
            SetSysFirmwareVersion fw{};
            if (R_SUCCEEDED(setsysGetFirmwareVersion(&fw))) {
                hosversionSet(MAKEHOSVERSION(fw.major, fw.minor, fw.micro) | BIT(31));
            }
        }

        if (R_FAILED(fsdevMountSdmc())) {
            svcSleepThread(100'000'000ULL);
            fsdevMountSdmc();
        }

        g_okNs = R_SUCCEEDED(nsInitialize());

        // Single VI/layer probe before __nx_win_init to avoid LibnxError_BadGfxInit panic!
        {
            auto failProbe = [](const char* step, Result rc) {
                std::error_code ec;
                std::filesystem::create_directories("sdmc:/config/ChrysalisNX", ec);
                if (FILE* f = std::fopen("sdmc:/config/ChrysalisNX/last_gfx_fail.txt", "w")) {
                    std::fprintf(f, "step=%s rc=0x%X\n", step, rc);
                    std::fflush(f);
                    std::fclose(f);
                    fsdevCommitDevice("sdmc");
                }
                svcExitProcess();
            };
            Result vrc = viInitialize(ViServiceType_Default);
            if (R_FAILED(vrc)) failProbe("viInitialize", vrc);
            ViDisplay disp{};
            ViLayer lyr{};
            vrc = viOpenDefaultDisplay(&disp);
            if (R_FAILED(vrc)) { viExit(); failProbe("viOpenDefaultDisplay", vrc); }
            vrc = viCreateLayer(&disp, &lyr);
            if (R_SUCCEEDED(vrc)) viCloseLayer(&lyr);
            viCloseDisplay(&disp);
            viExit();
            if (R_FAILED(vrc)) failProbe("viCreateLayer", vrc);
        }

        u64 managedId = 0;
        if (R_SUCCEEDED(appletCreateManagedDisplayLayer(&managedId))) {
            g_managedLayerId = managedId;
            __nx_vi_layer_id = managedId;
        }
        __nx_win_init();
        if (g_managedLayerId) {
            cocoon::display::applyScreenFit(-1);
        }
        g_okSock = R_SUCCEEDED(socketInitializeDefault());
    }

    void __appExit(void) {
        const bool lingering = cocoon::display::hasLingeringNetworkThreads();
        __nx_win_exit();
        if (g_okSock && !lingering) socketExit();
        if (g_okNs)     nsExit();
        if (g_okSpsm)   spsmExit();
        if (g_okCapsa)  capsaExit();
        if (g_okNifm && !lingering) nifmExit();
        if (g_okPdm)    pdmqryExit();
        if (g_okAcc)    accountExit();
        if (g_okLbl)    lblExit();
        if (g_okPsm)    psmExit();
        if (g_okPl)     plExit();
        if (g_okHidsys) hidsysExit();
        if (g_okSet)    setExit();
        if (g_okSetsys) setsysExit();
        if (g_okTime)   timeExit();
        hidExit();
        appletExit();
        if (!lingering) {
            fsdevUnmountAll();
            fsExit();
            smExit();
        }
    }
#else
    u32 __nx_applet_type = AppletType_Application;
    size_t __nx_heap_size = 0xD000000; // 208 MiB — safe in both Applet Mode and Title Takeover
#endif
}

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;

#ifndef COCOON_QLAUNCH
    const bool okRomfs  = R_SUCCEEDED(romfsInit());
    const bool okSock   = R_SUCCEEDED(socketInitializeDefault());
    const bool okNs     = R_SUCCEEDED(nsInitialize());
    const bool okAcc    = R_SUCCEEDED(accountInitialize(AccountServiceType_Application));
    const bool okPdm    = R_SUCCEEDED(pdmqryInitialize());
    const bool okPsm    = R_SUCCEEDED(psmInitialize());
    const bool okNifm   = R_SUCCEEDED(nifmInitialize(NifmServiceType_User));
    const bool okTime   = R_SUCCEEDED(timeInitialize());
    const bool okLbl    = R_SUCCEEDED(lblInitialize());
    const bool okPl     = R_SUCCEEDED(plInitialize(PlServiceType_User));
    const bool okCapsa  = R_SUCCEEDED(capsaInitialize());
    const bool okSetsys = R_SUCCEEDED(setsysInitialize());
    const bool okHidsys = R_SUCCEEDED(hidsysInitialize());
    const bool okSpsm   = R_SUCCEEDED(spsmInitialize());
#endif

    curl_global_init(CURL_GLOBAL_DEFAULT);
    TTF_Init();

    nxui::Renderer::setShaderBasePath(cocoon::assetPath("shaders/"));

    {
        nxui::Application app;
        app.setActivity(std::make_unique<cocoon::CocoonApp>());
        if (app.initialize()) {
            app.run();
        }
        app.shutdown();
    }

    TTF_Quit();
    const bool lingering = cocoon::display::hasLingeringNetworkThreads();
    if (!lingering) {
        curl_global_cleanup();
    }

#ifndef COCOON_QLAUNCH
    if (okSpsm)   spsmExit();
    if (okHidsys) hidsysExit();
    if (okSetsys) setsysExit();
    if (okCapsa)  capsaExit();
    if (okPl)     plExit();
    if (okLbl)    lblExit();
    if (okTime)   timeExit();
    if (okNifm && !lingering) nifmExit();
    if (okPsm)    psmExit();
    if (okPdm)    pdmqryExit();
    if (okAcc)    accountExit();
    if (okNs)     nsExit();
    if (okSock && !lingering) socketExit();
    if (okRomfs && !lingering) romfsExit();

    // Safe in-app self-updater for standalone NRO preview mode
    if (!lingering) {
        namespace fs = std::filesystem;
        std::error_code ec;
        const fs::path staged = "sdmc:/switch/ChrysalisNX/ChrysalisNX_update.nro";
        const fs::path target = "sdmc:/switch/ChrysalisNX/ChrysalisNX.nro";
        if (fs::is_regular_file(staged, ec) && fs::file_size(staged, ec) > 1024u * 1024u) {
            fs::remove(target, ec);
            ec.clear();
            fs::rename(staged, target, ec);
            fsdevCommitDevice("sdmc");
        }
    }
#endif
    return 0;
}
