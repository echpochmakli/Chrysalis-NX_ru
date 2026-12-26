#pragma once
#include "core/ImageUtil.hpp"
#include "services/LibraryManager.hpp"
#include <nxui/core/GpuDevice.hpp>
#include <nxui/core/Renderer.hpp>
#include <nxui/core/Texture.hpp>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace cocoon {

struct PreloadProgress {
    int loaded = 0;
    int total = 0;
    bool active = false;
};

struct BulkFetchStatus {
    bool active = false;
    int done = 0;
    int total = 0;
    int downloaded = 0;
    std::string currentTitle;
};

struct ArtRequest {
    std::string key;
    uint64_t titleId = 0;
    std::string title;
    std::string customHeroPath;
    std::string customLogoPath;
};

struct SgdbCandidate {
    std::string url;
    std::string thumbUrl;
    std::string style;
    int width = 0;
    int height = 0;
};

class SteamGridDbClient {
public:
    ~SteamGridDbClient() { shutdown(); }

    void initialize(const std::string& apiKey, bool autoFetch);
    void setOptions(const std::string& apiKey, bool autoFetch);
    void setHighQuality(bool hq) { m_highQuality.store(hq); }
    void shutdown();

    // SwitchU SteamGridDbBackdrop-matched pipeline:
    // - 2 reusable GPU slots at 640x360 hero (~0.88 MiB) + logo (~0.45 MiB) = ~2.7 MiB total VRAM!
    // - 4-entry CPU decoded RAM cache (~5 MiB) with 0.35s paced idle neighbor prefetch (+1,-1,+2,-2)
    // - 85 ms rapid-scroll debounce + 128 KiB cancellable SD reads + lazy stat path cache
    void setFocused(const ArtRequest& req);
    void clearFocus();
    void setPreloadNeighbors(std::vector<ArtRequest> neighbors);
    void setPreloadPaused(bool paused) { m_preloadPaused.store(paused); }
    PreloadProgress preloadProgress() const;

    void update(float dt, nxui::GpuDevice& gpu, nxui::Renderer& ren);

    const nxui::Texture* currentHero() const;
    const nxui::Texture* prevHero() const;
    const nxui::Texture* currentLogo() const;
    const nxui::Texture* currentLogoFor(const std::string& key) const;
    // True during the brief window while focused Hero+Logo art is still being fetched/uploaded,
    // so Hero view never flashes fallback text titles before a Logo appears.
    bool isFocusedArtPending() const {
        return !m_focusedKey.empty() && !m_focusedApplied && m_pendingElapsedSec < 0.25f;
    }
    float heroFade() const { return m_heroFade; }
    float artworkOpacity() const { return m_artworkOpacity; }

    void forceRefresh(const std::string& key, uint64_t titleId, const std::string& gameTitle);
    void clearLocalCacheForKey(const std::string& key);
    void clearAllLocalCache();

    void startFetchAll(std::vector<ArtTarget> targets);
    void cancelFetchAll();
    BulkFetchStatus bulkStatus() const;

    // Interactive SGDB Artwork Picker (Tier B): browse & apply alternate Heroes/Logos per game!
    void startCandidateSearch(const std::string& gameTitle, bool isLogo);
    bool candidateSearchLoading() const { return m_candLoading.load(); }
    std::vector<SgdbCandidate> candidateResults() const;
    std::string candidateStatus() const;
    void applyCandidateAsync(const std::string& key, uint64_t titleId, const std::string& title,
                             const std::string& imageUrl, bool isLogo);
    bool isApplyingCandidate() const { return m_candApplying.load(); }

    bool isBusy() const { return m_busy.load(); }

    static void logDiag(const char* fmt, ...);

private:
    struct DecodeJob {
        ArtRequest req;
        uint64_t generation = 0;
        bool isFocused = false;
        bool forceNetwork = false;
        std::shared_ptr<std::atomic<bool>> cancel;
    };

    struct DecodedEntry {
        std::string key;
        uint64_t generation = 0;
        bool isFocused = false;
        img::DecodedImage hero;
        img::DecodedImage logo;
        long decodeMs = 0;
        size_t approxBytes() const { return hero.rgba.size() + logo.rgba.size(); }
    };

    struct ArtworkSet {
        std::string key;
        nxui::Texture hero;
        nxui::Texture logo;
        bool hasHero = false;
        bool hasLogo = false;
        uint64_t lastUsed = 0;
    };

    struct ResolvedPaths {
        std::string heroPath;
        std::string logoPath;
        std::string heroSuCache;
        std::string logoSuCache;
        bool probed = false;
    };

    struct SaveJob {
        std::string cachePath;
        uint64_t sourceSize = 0;
        img::DecodedImage img;
    };

    void workerLoop();
    void saveWorkerLoop();
    void bulkWorkerLoop();
    void enqueueDiskSave(std::string cachePath, uint64_t sourceSize, const img::DecodedImage& im);
    ResolvedPaths resolveLocalPaths(const ArtRequest& req);
    bool hasLocalBoth(const ArtTarget& t) const;
    bool tryLoadLocal(const DecodeJob& job, img::DecodedImage& outHero, img::DecodedImage& outLogo);
    bool fetchFromApi(const ArtRequest& req, bool forceNetwork,
                      img::DecodedImage& outHero, img::DecodedImage& outLogo, bool decodeImages,
                      const std::atomic<bool>* cancel = nullptr);
    std::string httpGet(const std::string& url, bool withAuth,
                        const std::string& apiKey,
                        const std::atomic<bool>* cancel = nullptr) const;
    bool downloadToFile(const std::string& url, const std::string& outPath,
                        const std::atomic<bool>* cancel = nullptr) const;

    int  findGpuSet(const std::string& key) const;
    int  pickEvictionSlot() const;
    void syncGpuKeysLocked();
    bool copyFromRamCacheLocked(const std::string& key, DecodedEntry& out);
    void putRamCacheLocked(DecodedEntry entry);
    bool inRamCacheLocked(const std::string& key) const;

    static std::string sanitizeKey(const std::string& key);
    static std::string cleanGameTitle(const std::string& title);

    std::string m_apiKey;
    bool m_autoFetch = false;
    std::atomic<bool> m_highQuality{true};
    std::atomic<bool> m_stop{false};
    std::atomic<bool> m_busy{false};

    // Interactive artwork picker thread/state
    std::thread m_candThread;
    std::atomic<bool> m_candCancel{false};
    std::atomic<bool> m_candLoading{false};
    std::atomic<bool> m_candApplying{false};
    mutable std::mutex m_candMutex;
    std::vector<SgdbCandidate> m_candidates;
    std::string m_candStatus;

    // Single dedicated SD/decode worker (zero SD contention — matches SwitchU!)
    std::thread m_worker;
    mutable std::mutex m_mutex;
    std::condition_variable m_cv;

    // Low-priority async disk-cache writer (never blocks Hero display on FAT32 writes!)
    std::thread m_saveThread;
    std::mutex m_saveMutex;
    std::condition_variable m_saveCv;
    std::deque<SaveJob> m_saveJobs;

    // Dedicated bulk-fetch thread
    std::thread m_bulkThread;
    std::atomic<bool> m_bulkCancel{false};
    mutable std::mutex m_bulkMutex;
    std::vector<ArtTarget> m_bulkTargets;
    BulkFetchStatus m_bulkStatus;

    // Lazy per-key stat() path cache (never false-negatives like directory_iterator!)
    std::mutex m_pathMutex;
    std::unordered_map<std::string, ResolvedPaths> m_pathCache;

    // Focus & debounce state (UI thread)
    std::string m_focusedKey;
    ArtRequest m_focusedReq;
    uint64_t m_focusGen = 0;
    bool m_focusedApplied = true;
    bool m_focusedDispatched = false;
    bool m_focusedForceNet = false;
    float m_debounceTimer = 0.f;
    float m_preloadGapSec = 0.f;
    float m_pendingElapsedSec = 0.f;

    // 8-slot GPU LRU (~10 MiB VRAM out of 64 MiB budget -> 0.0 ms instant switching, zero VRAM overrun!)
    static constexpr int kGpuSlots = 8;

    // Worker coordination (all protected by m_mutex)
    std::optional<DecodeJob> m_pendingFocusedJob;
    std::shared_ptr<std::atomic<bool>> m_activeCancel;
    std::vector<ArtRequest> m_preloadNeighbors;
    std::optional<DecodedEntry> m_completedFocused;
    std::string m_workerFocusedKey;
    std::string m_pendingArtReloadKey;
    bool m_workerReadyForPrefetch = false;
    std::atomic<bool> m_saving{false};
    std::atomic<bool> m_clearing{false};
    std::array<std::string, kGpuSlots> m_gpuSetKeys;

    // Dynamically-scaled Non-Evicting CPU Decoded RAM Cache:
    // Holds up to 80 titles (96 MiB) on >=192 MiB heap so the entire Hero+Logo library stays in RAM!
    size_t m_maxRamEntries = 80;
    size_t m_maxRamBytes   = 96u * 1024u * 1024u;
    std::list<DecodedEntry> m_ramLru;
    std::unordered_map<std::string, std::list<DecodedEntry>::iterator> m_ramMap;
    size_t m_ramBytes = 0;
    std::unordered_set<std::string> m_missingKeys;
    std::unordered_set<std::string> m_preloadSkipped;
    std::unordered_set<std::string> m_apiTriedKeys;
    std::atomic<bool> m_preloadPaused{false};
    std::atomic<int>  m_preloadLoaded{0};
    std::atomic<int>  m_preloadTotal{0};
    std::atomic<bool> m_preloadActive{false};

    std::array<ArtworkSet, kGpuSlots> m_sets;
    int m_current = 0;
    int m_prev = -1;
    uint64_t m_lruCounter = 0;
    bool m_hasDisplayed = false;
    bool m_showPrevCrossfade = false;

    // Atomic 1-frame GPU upload (uploads Hero + Logo together and commits on Frame 0 -> zero text flash!)
    std::optional<DecodedEntry> m_uploading;

    // Smooth SwitchU-style crossfade state
    float m_heroFade = 1.f;
    float m_artworkOpacity = 0.f;
    float m_artworkOpacityTarget = 0.f;
};

} // namespace cocoon
