#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace chrysalis {

struct HbPackageInfo {
    std::string pkgName;          // HB App Store package slug (e.g. "JKSV")
    std::string title;            // Display title
    std::string author;
    std::string category;
    std::string description;
    std::string changelog;
    std::string updated;          // Last updated string from repo.json
    std::string repoBinary;       // Relative binary path from repo.json (e.g. "switch/JKSV/JKSV.nro")
    std::string installedPath;    // Matched local path (e.g. "sdmc:/switch/JKSV/JKSV.nro")
    std::string installedVersion; // Version from .get/packages/<pkg>/info.json or NRO NACP
    std::string remoteVersion;    // Latest version in repo.json
    uint64_t filesizeKb = 0;      // Approximate download size in KiB (from repo.json)
    bool updateAvailable = false;
    bool isProtected = false;     // ChrysalisNX / ChrysalisManager / hbmenu / chainloader
    bool updatedThisSession = false;
    std::string lastError;
};

// 1-Tap HB App Store .nro Updater (inspired by HeliumNX + CardsNX).
// - Async worker pinned to cores 1-2 via moveToWorkerCores()
// - 6-hour disk cache for switch.cdn.fortheusers.org/repo.json
// - Verified TLS via switchu::tls::perform + minizip CRC32 + NRO0 magic validation
// - Atomic .new -> rename + fsdevCommitDevice("sdmc") + .get/packages/<pkg>/info.json sync
class HbUpdaterService {
public:
    static constexpr const char* kRepoUrl =
        "https://switch.cdn.fortheusers.org/repo.json";
    static constexpr const char* kRepoMirrorUrl =
        "https://www.switchbru.com/appstore/repo.json";
    static constexpr const char* kZipBaseUrl =
        "https://switch.cdn.fortheusers.org/zips/";
    static constexpr const char* kZipMirrorBaseUrl =
        "https://www.switchbru.com/appstore/zips/";
    static constexpr const char* kCacheJsonPath =
        "sdmc:/switch/ChrysalisNX/cache/hb_appstore.json";
    static constexpr const char* kCacheMetaPath =
        "sdmc:/switch/ChrysalisNX/cache/hb_appstore.meta";
    static constexpr uint64_t kCacheTtlSec = 6ULL * 3600ULL;

    HbUpdaterService() = default;
    ~HbUpdaterService() { shutdown(); }

    void initialize();
    void requestStop();
    void shutdown();

    // Queue an async check of installed /switch/**/*.nro against HB App Store repo.json.
    // Uses 6-hour disk cache unless forceRefresh == true.
    void checkForUpdates(bool forceRefresh = false);

    // Queue an async update of a single package (by pkgName) or all outdated packages.
    void updatePackage(const std::string& pkgName);
    void updateAll();

    // Cancel any active download/check cleanly.
    void cancel();

    // Thread-safe accessors for UI rendering.
    int availableUpdateCount() const;
    std::vector<HbPackageInfo> packages() const;
    bool isBusy() const { return m_state && m_state->busy.load(std::memory_order_acquire); }
    bool hasChecked() const { return m_state && m_state->hasChecked.load(std::memory_order_acquire); }
    float progress() const { return m_state ? m_state->progress.load(std::memory_order_relaxed) : 0.f; } // 0..100
    std::string statusText() const;
    std::string lastError() const;
    uint64_t revision() const { return m_state ? m_state->revision.load(std::memory_order_acquire) : 0ULL; }

    // Hard protection against overwriting Chrysalis or core homebrew loaders.
    static bool isProtectedApp(const std::string& pkgName, const std::string& path);

    // Compare dotted numeric versions (returns -1 if a < b, 0 if equal/incomparable, +1 if a > b).
    static int compareVersions(const std::string& a, const std::string& b);

private:
    struct Job {
        enum class Kind { Check, UpdateOne, UpdateAll };
        Kind kind = Kind::Check;
        bool forceRefresh = false;
        std::string pkgName;
    };

    struct State {
        mutable std::mutex mutex;
        std::condition_variable cv;
        std::deque<Job> jobs;

        std::atomic<bool> stop{false};
        std::atomic<bool> cancel{false};
        std::atomic<bool> busy{false};
        std::atomic<bool> hasChecked{false};
        std::atomic<bool> done{false};
        std::atomic<bool> inCriticalSdCommit{false};
        std::atomic<float> progress{0.f};
        std::atomic<uint64_t> revision{0};

        std::vector<HbPackageInfo> packages;
        std::string statusText;
        std::string lastError;
    };

    static void workerLoop(std::shared_ptr<State> st);
    static void runCheck(const std::shared_ptr<State>& st, void* curlHandle, bool forceRefresh);
    static bool runUpdateSingle(const std::shared_ptr<State>& st, void* curlHandle,
                                const std::string& pkgName, float progStart, float progSpan);
    static void runUpdateAll(const std::shared_ptr<State>& st, void* curlHandle);

    static bool fetchRepoJson(const std::shared_ptr<State>& st, void* curlHandle,
                              bool forceRefresh, std::string& outJson, std::string& outErr);
    static bool downloadZip(const std::shared_ptr<State>& st, void* curlHandle,
                            const std::string& pkgName, const std::string& dstPath,
                            float progStart, float progSpan, std::string& outErr);
    static bool validateAndExtractZip(const std::shared_ptr<State>& st,
                                      const std::string& zipPath, const HbPackageInfo& pkg,
                                      float progStart, float progSpan, std::string& outErr);
    static bool writePackageInfoMarker(const HbPackageInfo& pkg);

    static void setProgress(const std::shared_ptr<State>& st, float pct, const std::string& status);
    static void setError(const std::shared_ptr<State>& st, const std::string& err);

    std::shared_ptr<State> m_state = std::make_shared<State>();
    std::thread m_worker;
};

} // namespace chrysalis
