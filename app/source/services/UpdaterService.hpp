#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

namespace chrysalis {

enum class UpdateState : int {
    Idle = 0,
    Checking,
    UpToDate,
    UpdateAvailable,
    Downloading,
    Installing,
    ReadyToReboot,
    Error,
};

struct UpdateSnapshot {
    UpdateState state = UpdateState::Idle;
    std::string currentVersion;
    std::string latestVersion;
    std::string releaseTitle;
    std::string releaseNotes;
    std::string assetName;
    std::string assetApiUrl;
    std::string assetBrowserUrl;
    uint64_t    assetSize = 0;
    uint64_t    downloadedBytes = 0;
    uint64_t    totalBytes = 0;
    int         extractDone = 0;
    int         extractTotal = 0;
    std::string errorText;
    bool        updateAvailable = false;
    bool        hasCheckedOnce = false;
    bool        lastCheckManual = false;
    uint64_t    revision = 0;
};

class UpdaterService {
public:
    static constexpr const char* kRepoApiLatest =
        "https://api.github.com/repos/sakata32/Chrysalis-NX/releases/latest";
    static constexpr const char* kStagedNroPath =
        "sdmc:/switch/ChrysalisNX/ChrysalisNX.nro.new";

    UpdaterService() = default;
    ~UpdaterService() { shutdown(); }

    void initialize(bool autoCheckOnBoot);
    void requestStop();
    void shutdown();

    void checkNow(bool manual = true);
    void startInstall();
    void cancelDownload();

    UpdateSnapshot snapshot() const;
    uint64_t revision() const { return m_revision.load(std::memory_order_relaxed); }
    bool isBusy() const;
    bool isInstalling() const;
    bool hasUpdateAvailable() const;
    bool isReadyToReboot() const;

    static std::string currentVersion();
    static int compareVersions(const std::string& a, const std::string& b);

private:
    void workerLoop();
    void runCheck(bool manual);
    void runDownloadAndInstall();

    bool httpGetJson(const std::string& url, std::string& outBody, long& outCode, std::string& outErr) const;
    bool resolveRedirect(const std::string& url, const char* acceptHdr, std::string& outFinalUrl, std::string& outErr) const;
    bool downloadFile(const std::string& url, const std::string& dstPath, uint64_t expectedSize, std::string& outErr);
    bool extractAndInstallZip(const std::string& zipPath, std::string& outErr);

    mutable std::mutex      m_mutex;
    std::condition_variable m_cv;
    std::thread             m_worker;
    std::atomic<bool>       m_stop{false};
    std::atomic<bool>       m_cancel{false};
    std::atomic<bool>       m_wantCheck{false};
    std::atomic<bool>       m_wantManual{false};
    std::atomic<bool>       m_wantInstall{false};
    std::atomic<uint64_t>   m_revision{0};
    bool                    m_autoCheckOnBoot = false;

    UpdateSnapshot          m_snap;
};

} // namespace chrysalis
