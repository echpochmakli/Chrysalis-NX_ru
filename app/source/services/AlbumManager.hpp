#pragma once
#include "core/ImageUtil.hpp"
#include <nxui/core/GpuDevice.hpp>
#include <nxui/core/Renderer.hpp>
#include <nxui/core/Texture.hpp>
#include <switch.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace chrysalis {

struct AlbumShot {
    bool useCapsa = false;
    bool isVideo = false;
    CapsAlbumFileId fileId{};
    uint64_t titleId = 0;       // Exact Horizon ApplicationId (0 if unknown)
    std::string path;           // Fallback SD path if not from capsa
    std::string dateLabel;      // e.g. "Dec 26, 2026"
    std::string timeLabel;      // e.g. "4:32 PM"
    std::string sortKey;        // YYYYMMDDHHMMSSII
    std::string uniqueKey;      // Cache key
};

class AlbumManager {
public:
    ~AlbumManager() { shutdown(); }

    void startScan();
    void requestStop();
    void shutdown();

    void pumpUploads(nxui::GpuDevice& gpu, nxui::Renderer& ren, int maxPerFrame = 2);

    std::vector<AlbumShot> shotsSnapshot() const;
    int totalCount() const;
    bool scanning() const { return m_scanning.load(); }

    // Indices into the global shot list belonging ONLY to titleId (sorted newest-first)
    std::vector<int> shotIndicesForTitle(uint64_t titleId) const;
    int shotCountForTitle(uint64_t titleId) const;

    // Request/get texture for global shot index (returns preview fallback while fullRes decodes)
    const nxui::Texture* getTexture(int index, bool fullRes = false);
    void prioritizeFullscreen(int index);
    bool getShot(int index, AlbumShot& out) const;

    // Delete screenshot/video from Horizon Album (or filesystem fallback)
    std::string deleteShot(int index);

    // Resolve an Album video entry to a readable SD path for Snapshots's MP4 player!
    std::string resolveVideoPath(int index) const;
    // Free cached Snapshots GPU textures when closing Snapshots to preserve 64 MiB VRAM headroom
    void trimTextures();

private:
    struct DecodeJob {
        std::string key;
        bool useCapsa = false;
        bool isVideo = false;
        CapsAlbumFileId fileId{};
        std::string path;
        int maxSide = 640;
    };
    struct DecodedReady {
        std::string key;
        bool fullRes = false;
        img::DecodedImage img;
        uint8_t uploadRetries = 0;
    };

    void workerLoop();
    void rebuildTitleIndexLocked();
    static AlbumShot parseFsShotPath(const std::string& path, bool isVideo);
    static AlbumShot makeCapsaShot(const CapsAlbumEntry& ent, bool isVideo);

    mutable std::mutex m_mutex;
    mutable std::mutex m_capsaMutex; // Serializes all caps:a IPC calls; NEVER acquire while holding m_mutex!
    std::condition_variable m_decodeCv;
    std::vector<AlbumShot> m_shots;
    std::unordered_map<uint64_t, std::vector<int>> m_byTitleId;

    std::atomic<bool> m_scanning{false};
    std::atomic<bool> m_stop{false};
    std::thread m_scanThread;
    std::thread m_decodeThread;

    std::deque<DecodeJob> m_jobs;
    std::deque<DecodedReady> m_ready;
    std::unordered_map<std::string, bool> m_inFlight;
    std::unordered_map<std::string, int64_t> m_failedUntil; // Timed backoff prevents 60 FPS decode/VRAM storms (M-04)

    bool m_hasCachedCounts = false;
    uint64_t m_cachedSdCount = 0;
    uint64_t m_cachedNandCount = 0;

    struct LruEntry {
        std::string key;
        std::unique_ptr<nxui::Texture> tex;
    };
    static constexpr size_t kMaxPreviewCached = 24;
    static constexpr size_t kMaxFullCached    = 2;
    std::list<LruEntry> m_previewLru;
    std::unordered_map<std::string, std::list<LruEntry>::iterator> m_previewMap;
    std::list<LruEntry> m_fullLru;
    std::unordered_map<std::string, std::list<LruEntry>::iterator> m_fullMap;
};

} // namespace chrysalis
