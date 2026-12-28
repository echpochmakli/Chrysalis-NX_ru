#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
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
    bool isBusy() const { return m_busy.load(std::memory_order_relaxed); }
    bool hasChecked() const { return m_hasChecked.load(std::memory_order_relaxed); }
    float progress() const { return m_progress.load(std::memory_order_relaxed); } // 0..100
    std::string statusText() const;
    std::string lastError() const;
    uint64_t revision() const { return m_revision.load(std::memory_order_relaxed); }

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

    void workerLoop();
    void runCheck(bool forceRefresh);
    bool runUpdateSingle(const std::string& pkgName, float progStart, float progSpan);
    void runUpdateAll();

    bool fetchRepoJson(bool forceRefresh, std::string& outJson, std::string& outErr);
    bool downloadZip(const std::string& pkgName, const std::string& dstPath,
                     float progStart, float progSpan, std::string& outErr);
    bool validateAndExtractZip(const std::string& zipPath, const HbPackageInfo& pkg,
                               float progStart, float progSpan, std::string& outErr);
    bool writePackageInfoMarker(const HbPackageInfo& pkg) const;

    void setProgress(float pct, const std::string& status);
    void setError(const std::string& err);

    mutable std::mutex m_mutex;
    std::condition_variable m_cv;
    std::thread m_worker;
    std::deque<Job> m_jobs;

    std::atomic<bool> m_stop{false};
    std::atomic<bool> m_cancel{false};
    std::atomic<bool> m_busy{false};
    std::atomic<bool> m_hasChecked{false};
    std::atomic<float> m_progress{0.f};
    std::atomic<uint64_t> m_revision{0};

    std::vector<HbPackageInfo> m_packages;
    std::string m_statusText;
    std::string m_lastError;
};

} // namespace chrysalis
