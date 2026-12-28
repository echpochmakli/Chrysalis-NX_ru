#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace chrysalis {

struct CompanionAlbumItem {
    std::string id;        // Stable identifier (used by loadAlbumAsset if provided)
    bool isVideo = false;
    uint64_t titleId = 0;
    std::string filePath;  // Direct SD path if known (enables zero-copy 206 Range streaming)
    std::string filename;  // Download filename (e.g. "20261227153000.jpg" or ".mp4")
    std::string dateLabel; // e.g. "Dec 27, 2026"
    std::string timeLabel; // e.g. "3:30 PM"
    uint64_t sizeBytes = 0;
};

struct CompanionEvent {
    enum class Type {
        KeysUpdated,
        WallpaperUploaded,
        LockScreenUploaded,
        GameHeroUploaded,
        GameLogoUploaded,
        ServerStopped,
    };

    Type type = Type::KeysUpdated;

    // Populated when type == KeysUpdated (only fields with has* == true were sent)
    bool hasSgdbApiKey = false;
    std::string sgdbApiKey;
    bool hasRaUsername = false;
    std::string raUsername;
    bool hasRaApiKey = false;
    std::string raApiKey;
    bool hasDiscordToken = false;
    std::string discordToken;

    // Populated for WallpaperUploaded / LockScreenUploaded / GameHeroUploaded / GameLogoUploaded
    std::string savedPath;
    std::string gameKey;
    uint64_t titleId = 0;
    std::string gameTitle;

    // Human-readable toast/status summary
    std::string summary;
};

struct CompanionCallbacks {
    // Optional currently focused game context for Custom Hero / Logo uploads
    std::string activeGameKey;
    uint64_t activeTitleId = 0;
    std::string activeGameTitle;

    // Optional override to supply album items (if unset, CompanionServer scans caps:a & SD directly)
    std::function<std::vector<CompanionAlbumItem>()> listAlbum;
    // Optional cancellable album lister (preferred over listAlbum when provided; M-07)
    std::function<std::vector<CompanionAlbumItem>(const std::function<bool()>& shouldStop)> listAlbumCancellable;
    // Optional override to load raw bytes for a custom album item (thumb=true for thumbnail)
    std::function<bool(const std::string& id, bool thumb,
                       std::vector<uint8_t>& outBytes, std::string& outMime)> loadAlbumAsset;
    // Optional immediate notification callback invoked from worker thread (events are ALSO queued for pollEvents())
    std::function<void(const CompanionEvent&)> onEvent;
};

struct CompanionStatus {
    bool running = false;
    bool autoStopped = false;
    std::string ipAddress;
    uint16_t port = 0;
    std::string token;
    std::string url;
    std::string lastError;
    int qrSize = 0;
    std::vector<uint8_t> qrModules; // Row-major qrSize*qrSize (1 = dark, 0 = light)
    uint32_t requestsServed = 0;
    uint32_t badTokenCount = 0;
    std::string activeGameKey;
    uint64_t activeTitleId = 0;
    std::string activeGameTitle;
};

// QR Phone-to-Switch LAN Companion micro-server (inspired by HeliumNX + Sphaira, 0 pinned IPC).
// Runs ONLY while the QR Companion modal is open.
class CompanionServer {
public:
    static constexpr uint16_t kPortStart = 8090;
    static constexpr uint16_t kPortEnd   = 8094;
    static constexpr uint32_t kMaxBadTokenGuesses = 40;
    static constexpr const char* kWallpapersDir = "sdmc:/switch/ChrysalisNX/wallpapers";
    static constexpr const char* kCustomArtDir  = "sdmc:/switch/ChrysalisNX/custom_art";

    CompanionServer();
    ~CompanionServer();

    CompanionServer(const CompanionServer&) = delete;
    CompanionServer& operator=(const CompanionServer&) = delete;

    // Start the non-blocking HTTP companion server on ports 8090..8094 and generate QR matrix.
    // Returns false (with status().lastError set) if offline or socket bind fails.
    bool start(const CompanionCallbacks& callbacks = {});

    // Stop the server and cleanly join the worker thread (<= ~100ms).
    void requestStop() { m_stop.store(true, std::memory_order_release); }
    void stop();
    void shutdown() { stop(); }

    // Update the focused game context while running (thread-safe).
    void setActiveGame(const std::string& gameKey, uint64_t titleId, const std::string& gameTitle);

    // Drain all queued events on the UI thread so Config/textures update safely.
    std::vector<CompanionEvent> pollEvents();

    // Thread-safe status & QR matrix accessors.
    CompanionStatus status() const;
    bool isRunning() const { return m_running.load(std::memory_order_relaxed); }
    std::string url() const;
    std::string ipAddress() const;
    uint16_t port() const;
    std::string token() const;
    std::string lastError() const;
    int qrSize() const;
    std::vector<uint8_t> qrModules() const;

private:
    struct InternalAlbumEntry;
    struct HttpRequest;

    void serverLoop();
    void handleClient(int clientFd);
    bool readHttpHeaders(int clientFd, HttpRequest& outReq, std::string& outLeftover, int& outStatusError);
    bool readHttpBody(int clientFd, HttpRequest& req, const std::string& leftover,
                      size_t contentLength, int& outStatusError);
    void dispatchRequest(int clientFd, HttpRequest& req, const std::string& leftover,
                         size_t contentLength);

    void handleApiStatus(int clientFd);
    void handleApiKeys(int clientFd, const HttpRequest& req);
    void handleApiUpload(int clientFd, const HttpRequest& req);
    void handleApiAlbumList(int clientFd, const HttpRequest& req);
    void handleApiAlbumThumb(int clientFd, const HttpRequest& req);
    void handleApiAlbumMedia(int clientFd, const HttpRequest& req);

    void ensureAlbumScanned(bool forceRefresh);
    void pushEvent(CompanionEvent ev);

    bool sendAll(int fd, const void* data, size_t len);
    bool sendResponse(int fd, int statusCode, const char* statusText,
                      const char* contentType, const void* body, size_t bodyLen,
                      const std::string& extraHeaders = {}, bool headOnly = false);
    bool sendJson(int fd, int statusCode, const std::string& jsonBody);
    bool streamFileWithRange(int fd, const std::string& path, const char* contentType,
                             const std::string& rangeHeader, const std::string& downloadFilename,
                             bool headOnly);
    bool streamMemoryWithRange(int fd, const uint8_t* data, size_t totalLen, const char* contentType,
                               const std::string& rangeHeader, const std::string& downloadFilename,
                               bool headOnly);
    bool streamCapsaMovieWithRange(int fd, const void* fileIdPtr, const std::string& rangeHeader,
                                   const std::string& downloadFilename, bool headOnly);

    static bool queryLanIp(std::string& outIp);
    static std::string generateToken();
    static bool generateQrMatrix(const std::string& text, std::vector<uint8_t>& outModules, int& outSize);

    mutable std::mutex m_mutex;
    mutable std::mutex m_eventMutex;
    std::mutex m_albumMutex;

    std::thread m_worker;
    std::atomic<bool> m_stop{false};
    std::atomic<bool> m_running{false};
    int m_listenFd = -1;

    CompanionCallbacks m_callbacks;
    CompanionStatus m_status;
    std::vector<CompanionEvent> m_events;

    bool m_albumLoaded = false;
    std::vector<InternalAlbumEntry> m_album;
};

} // namespace chrysalis
