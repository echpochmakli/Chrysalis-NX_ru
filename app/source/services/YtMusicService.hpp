#pragma once
#include "upstream/track.hpp"
#include "yt_music_client.hpp"
#ifdef __SWITCH__
#include <switch.h>
#endif
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace chrysalis {

enum class YtRepeatMode : int {
    Off = 0,
    One = 1, // Repeat current song forever
    All = 2, // Loop entire queue
};

struct YtSavedPlaylist {
    std::string id;        // Unique local ID (e.g. "liked" or "pl_<epoch>")
    std::string name;      // Display title
    std::string browseId;  // Optional YouTube playlist/album browseId (allows live sync)
    std::string coverUrl;  // Cover art URL (auto-falls back to first track)
    int remoteTrackCount = 0; // Reported YouTube item count before tracks are lazily loaded
    std::vector<switube::YtTrack> tracks;
};

struct YtNowPlayingSummary {
    bool playing = false;
    bool paused = false;
    bool loadingPlay = false;
    bool shuffle = false;
    bool offline = false;
    YtRepeatMode repeatMode = YtRepeatMode::Off;
    uint32_t positionMs = 0;
    uint32_t durationMs = 0;
    std::string id;
    std::string title;
    std::string artist;
};

struct YtAccountSummary {
    bool signedIn = false;
    switube::YtAuthMode mode = switube::YtAuthMode::None;
    bool busy = false;
    bool oauthPolling = false;
    std::string accountName;
    std::string accountHandle;
    std::string avatarUrl;
    std::string oauthClientId;
    bool hasOAuthSecret = false;
    std::string qrUrl;
    std::string qrUserCode;
    std::string authStatus;
    std::string authError;
};

struct YtMusicSnapshot {
    bool initialized = false;
    bool loadingFeed = false;
    bool loadingPlay = false;
    bool syncingPlaylist = false;
    bool playing = false;
    bool paused = false;
    bool shuffle = false;
    bool offline = false;
    bool downloading = false;
    YtRepeatMode repeatMode = YtRepeatMode::Off;
    uint32_t positionMs = 0;
    uint32_t durationMs = 0;
    int queueIndex = -1;
    std::string browseTitle = "YouTube Music";
    std::string browsePlaylistId;    // Non-empty when currently viewing an opened YT playlist/album
    std::string browsePlaylistCover;
    std::string statusText;
    std::string errorText;
    std::string downloadingTitle;
    switube::YtTrack current;
    std::vector<switube::YtTrack> speedDial;
    std::vector<switube::YtTrack> browseItems;
    std::vector<switube::YtTrack> queue;
    std::vector<switube::YtTrack> recent;
    std::vector<YtSavedPlaylist> playlists;
    YtAccountSummary account;
};

class YtMusicService {
public:
    YtMusicService();
    ~YtMusicService() { shutdown(); }

    void initialize();
    void requestStop();
    void shutdown();
    void update(); // Main-thread lightweight tick (handles Repeat & auto-next when a track ends)

    void requestHomeFeed();
    void requestSearch(const std::string& query,
                       switube::YtSearchFilter filter = switube::YtSearchFilter::All);
    void requestPlaylist(const std::string& browseId, const std::string& title,
                         const std::string& coverUrl = "");
    void playFromBrowse(int index);
    void playFromSpeedDial(int index);
    void playFromQueue(int index);
    void playFromRecent(int index);
    void playFromPlaylist(int playlistIdx, int trackIdx);
    void addToQueue(const switube::YtTrack& track);

    // Saved Playlists (persisted atomically to sdmc:/switch/ChrysalisNX/yt_playlists.json)
    int  createPlaylist(const std::string& name, const std::string& browseId = "",
                        const std::string& coverUrl = "");
    bool deletePlaylist(int playlistIdx);
    bool renamePlaylist(int playlistIdx, const std::string& newName);
    bool addTrackToPlaylist(int playlistIdx, const switube::YtTrack& track);
    bool removeTrackFromPlaylist(int playlistIdx, int trackIdx);
    int  saveTracksAsPlaylist(const std::string& name,
                              const std::vector<switube::YtTrack>& tracks,
                              const std::string& browseId = "",
                              const std::string& coverUrl = "");
    void saveRemotePlaylist(const std::string& browseId, const std::string& title,
                            const std::string& coverUrl = "");

    void togglePause();
    void next();
    void prev();
    void stop();
    void setPaused(bool paused);
    void seekTo(uint32_t positionMs);
    void setVolume(float vol);
    YtRepeatMode cycleRepeatMode();
    bool toggleShuffle();
    bool removeFromQueue(int index);

    // Offline track downloads (sdmc:/switch/ChrysalisNX/music/downloads/<videoId>.aac)
    void downloadTrack(const switube::YtTrack& track);
    bool isTrackDownloaded(const std::string& videoId) const;
    bool deleteDownloadedTrack(const std::string& videoId);

    // YouTube Music Account Authentication (Browser Cookie + Google TV OAuth QR)
    void signInWithCookie(const std::string& rawCookieOrHeaders);
    bool importCookieFromFile(std::string& outMsg);
    void setOAuthCredentials(const std::string& clientId, const std::string& clientSecret);
    void startOAuthQrLogin();
    void cancelOAuthQrLogin();
    void signOut();
    void requestAutoSyncAccount();
    void requestLikedSongs();
    void requestSyncAccountPlaylists();
    void requestImportPlaylistByUrl(const std::string& urlOrId);

    bool isActive() const;
    YtNowPlayingSummary nowPlayingSummary() const;
    YtMusicSnapshot snapshot() const;
    uint64_t revision() const;
    void refreshSnapshot(YtMusicSnapshot& cache, uint64_t& lastRev) const;

private:
    enum class JobKind {
        HomeFeed, Search, Playlist, ResolveAndPlay, StopPlayback, SaveRemotePlaylist, DownloadTrack,
        VerifyCookieAuth, FetchLikedSongs, SyncAccountPlaylists, AutoSyncAccount,
        PushCreatePlaylist, PushAddTrack, PushRemoveTrack, PushDeletePlaylist
    };
    struct Job {
        JobKind kind = JobKind::HomeFeed;
        std::string arg;
        std::string localPlId;
        std::string title;
        std::string coverUrl;
        std::string importedFilePath;
        switube::YtSearchFilter filter = switube::YtSearchFilter::All;
        switube::YtTrack track;
        int queueIdx = -1;
        uint64_t playGen = 0;
    };

    // C-02: Shared worker-owned state so abandoned workers never UAF after ~YtMusicService().
    struct State {
        switube::YtMusicClient client;
        std::atomic<uint64_t> revision{1};
        std::atomic<bool> stop{false};
        std::atomic<bool> trackFinished{false};
        std::atomic<bool> workerDone{true};
        std::atomic<bool> dlDone{true};
        std::atomic<bool> saveDone{true};
        std::atomic<int> streamRetryCountAtomic{0};

        mutable std::mutex mutex;
        mutable std::mutex diskMutex;
        std::condition_variable jobCv;
        std::condition_variable dlCv;
        std::condition_variable saveCv;

        std::deque<Job> jobs;
        std::deque<switube::YtTrack> dlJobs;

        // H-16: Background disk-save coalescing state
        bool dirtyAuth = false;
        switube::YtAuthConfig pendingAuth;
        bool dirtyRecent = false;
        std::vector<switube::YtTrack> pendingRecent;
        bool dirtyPlaylists = false;
        std::vector<YtSavedPlaylist> pendingPlaylists;
        std::deque<std::string> pendingDeletes;

        // Guard against initial async disk load clobbering early user edits
        bool diskLoaded = false;
        bool authTouchedByUser = false;
        bool recentTouchedByUser = false;
        bool playlistsTouchedByUser = false;
        std::unordered_set<std::string> deletedDownloadIds;

        // H-16: Non-blocking OAuth cancellation generation & per-attempt cancel token
        uint64_t oauthGen = 0;
        std::shared_ptr<std::atomic<bool>> oauthCancelToken;

        int streamRetryCount = 0;
        std::unordered_map<std::string, std::string> createdRemoteIdByLocal;
        std::unordered_set<std::string> downloadedIds; // O(1) cache avoids 120 SD stat()/sec in render!
        switube::YtAuthConfig auth;
        bool authBusy = false;
        bool oauthPolling = false;
        std::string qrUrl;
        std::string qrUserCode;
        std::string authStatus;
        std::string authError;
        bool clientReady = false;
        bool loadingFeed = false;
        bool loadingPlay = false;
        bool syncingPlaylist = false;
        bool shuffle = false;
        bool currentOffline = false;
        bool downloading = false;
        std::string downloadingTitle;
        YtRepeatMode repeatMode = YtRepeatMode::Off;
        std::string browseTitle = "YouTube Music";
        std::string browsePlaylistId;
        std::string browsePlaylistCover;
        std::string statusText;
        std::string errorText;
        std::vector<switube::YtTrack> speedDial;
        std::vector<switube::YtTrack> browseItems;
        std::vector<switube::YtTrack> queue;
        std::vector<switube::YtTrack> recent;
        std::vector<YtSavedPlaylist> playlists;
        int queueIndex = -1;
        switube::YtTrack current;
        uint64_t playGen = 0;
    };

    struct WorkerHandle {
#ifdef __SWITCH__
        Thread th{};
        bool active = false;
#else
        std::thread th;
#endif
        std::shared_ptr<std::atomic<bool>> done;
    };

    struct WriteGuard {
        std::lock_guard<std::mutex> lk;
        std::atomic<uint64_t>& rev;
        WriteGuard(std::mutex& m, std::atomic<uint64_t>& r) : lk(m), rev(r) {}
        ~WriteGuard() { rev.fetch_add(1, std::memory_order_release); }
    };

    void playFromQueueInternal(int index, bool isRetry);
    void signInWithCookieInternal(const std::string& rawCookieOrHeaders, const std::string& importedFilePath);
    void enqueueJob(Job j);
    void reapFinishedOAuthWorkers();

    static void workerLoop(std::shared_ptr<State> st);
    static void downloadWorkerLoop(std::shared_ptr<State> st);
    static void saveWorkerLoop(std::shared_ptr<State> st);
    static void oauthPollLoop(std::shared_ptr<State> st, uint64_t myGen,
                              std::shared_ptr<std::atomic<bool>> cancelTok,
                              std::string clientId, std::string clientSecret);
    static void loadDiskInitialState(const std::shared_ptr<State>& st);
    static void loadAuthFromDisk(const std::shared_ptr<State>& st);
    static void saveAuthToDisk(const std::shared_ptr<State>& st, const switube::YtAuthConfig& cfg);
    static void loadRecentFromDisk(const std::shared_ptr<State>& st);
    static void saveRecentToDisk(const std::shared_ptr<State>& st, const std::vector<switube::YtTrack>& list);
    static void loadPlaylistsFromDisk(const std::shared_ptr<State>& st);
    static void savePlaylistsToDisk(const std::shared_ptr<State>& st, const std::vector<YtSavedPlaylist>& lists);
    static void mergeRemotePlaylistsIntoLibrary(const std::shared_ptr<State>& st,
                                                const std::vector<switube::YtTrack>& remotePls);
    static int  saveTracksAsPlaylistState(const std::shared_ptr<State>& st,
                                          const std::string& name,
                                          const std::vector<switube::YtTrack>& tracks,
                                          const std::string& browseId,
                                          const std::string& coverUrl,
                                          std::vector<Job>& outPushJobs);
    static void rebuildSpeedDialLocked(State& st, const std::vector<switube::YtTrack>& preferred);
    static void recordRecentLocked(State& st, const switube::YtTrack& track);
    static void scheduleSaveAuthLocked(State& st, const switube::YtAuthConfig& cfg);
    static void scheduleSaveRecentLocked(State& st);
    static void scheduleSavePlaylistsLocked(State& st);
    static void enqueueJobToState(const std::shared_ptr<State>& st, Job j);
    static std::string downloadTrackToDisk(const std::shared_ptr<State>& st, const switube::YtTrack& track);
    static std::string offlineFilePath(const std::string& videoId);

    std::shared_ptr<State> m_state;
    std::atomic<bool> m_started{false};
#ifdef __SWITCH__
    Thread m_workerNx{};
    bool m_workerNxActive = false;
    Thread m_dlNx{};
    bool m_dlNxActive = false;
    Thread m_saveNx{};
    bool m_saveNxActive = false;
#else
    std::thread m_worker;
    std::thread m_dlThread;
    std::thread m_saveThread;
#endif
    std::vector<WorkerHandle> m_oauthWorkers;
};

} // namespace chrysalis
