#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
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
    uint64_t revision() const { return m_state ? m_state->revision.load(std::memory_order_acquire) : 0ULL; }
    bool isBusy() const;
    bool isInstalling() const;
    bool hasUpdateAvailable() const;
    bool isReadyToReboot() const;

    static std::string currentVersion();
    static int compareVersions(const std::string& a, const std::string& b);

private:
    struct State {
        mutable std::mutex      mutex;
        std::condition_variable cv;
        std::atomic<bool>       stop{false};
        std::atomic<bool>       cancel{false};
        std::atomic<bool>       wantCheck{false};
        std::atomic<bool>       wantManual{false};
        std::atomic<bool>       wantInstall{false};
        std::atomic<bool>       done{false};
        std::atomic<bool>       inCriticalSdCommit{false};
        std::atomic<uint64_t>   revision{0};
        bool                    autoCheckOnBoot = false;
        std::string             assetSha256;
        UpdateSnapshot          snap;
    };

    static void workerLoop(std::shared_ptr<State> st);
    static void runCheck(const std::shared_ptr<State>& st, void* curlHandle, bool manual);
    static void runDownloadAndInstall(const std::shared_ptr<State>& st, void* curlHandle);

    static bool httpGetJson(const std::shared_ptr<State>& st, void* curlHandle,
                            const std::string& url, std::string& outBody, long& outCode, std::string& outErr);
    static bool resolveRedirect(const std::shared_ptr<State>& st, void* curlHandle,
                                const std::string& url, const char* acceptHdr,
                                std::string& outFinalUrl, std::string& outErr);
    static bool downloadFile(const std::shared_ptr<State>& st, void* curlHandle,
                             const std::string& url, const std::string& dstPath,
                             uint64_t expectedSize, std::string& outErr);
    static bool extractAndInstallZip(const std::shared_ptr<State>& st,
                                     const std::string& zipPath, std::string& outErr);

    std::shared_ptr<State> m_state = std::make_shared<State>();
    std::thread            m_worker;
};

} // namespace chrysalis
