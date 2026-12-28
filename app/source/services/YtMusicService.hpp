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
    uint64_t revision() const { return m_revision.load(std::memory_order_acquire); }
    void refreshSnapshot(YtMusicSnapshot& cache, uint64_t& lastRev) const;

private:
    enum class JobKind {
        HomeFeed, Search, Playlist, ResolveAndPlay, SaveRemotePlaylist, DownloadTrack,
        VerifyCookieAuth, FetchLikedSongs, SyncAccountPlaylists, AutoSyncAccount,
        PushCreatePlaylist, PushAddTrack, PushRemoveTrack, PushDeletePlaylist
    };
    struct Job {
        JobKind kind = JobKind::HomeFeed;
        std::string arg;
        std::string localPlId;
        std::string title;
        std::string coverUrl;
        switube::YtSearchFilter filter = switube::YtSearchFilter::All;
        switube::YtTrack track;
        int queueIdx = -1;
    };

    void workerLoop();
    void downloadWorkerLoop();
    void oauthPollLoop(std::string clientId, std::string clientSecret);
    void enqueueJob(Job j);
    void loadAuthFromDisk();
    void saveAuthToDisk(const switube::YtAuthConfig& cfg) const;
    void mergeRemotePlaylistsIntoLibrary(const std::vector<switube::YtTrack>& remotePls);
    void rebuildSpeedDialLocked(const std::vector<switube::YtTrack>& preferred);
    void loadRecentFromDisk();
    void loadPlaylistsFromDisk();
    void recordRecentLocked(const switube::YtTrack& track);
    static std::string offlineFilePath(const std::string& videoId);
    void saveRecentToDisk(const std::vector<switube::YtTrack>& list) const;
    void savePlaylistsToDisk(const std::vector<YtSavedPlaylist>& lists) const;

    struct WriteGuard {
        std::lock_guard<std::mutex> lk;
        std::atomic<uint64_t>& rev;
        WriteGuard(std::mutex& m, std::atomic<uint64_t>& r) : lk(m), rev(r) {}
        ~WriteGuard() { rev.fetch_add(1, std::memory_order_release); }
    };
    void bumpRevision() { m_revision.fetch_add(1, std::memory_order_release); }

    switube::YtMusicClient m_client;
    std::atomic<uint64_t> m_revision{1};
    std::atomic<bool> m_stop{false};
    std::atomic<bool> m_oauthCancel{false};
    std::atomic<bool> m_trackFinished{false};
    std::atomic<bool> m_started{false};
#ifdef __SWITCH__
    Thread m_workerNx{};
    bool m_workerNxActive = false;
#else
    std::thread m_worker;
#endif
    std::thread m_dlThread;
    std::thread m_oauthThread;
    std::atomic<bool> m_workerDone{true};
    std::atomic<bool> m_dlDone{true};
    std::atomic<bool> m_oauthDone{true};
    int m_streamRetryCount = 0;

    mutable std::mutex m_mutex;
    mutable std::mutex m_diskMutex;
    std::condition_variable m_jobCv;
    std::condition_variable m_dlCv;
    std::deque<Job> m_jobs;
    std::deque<switube::YtTrack> m_dlJobs;
    std::unordered_map<std::string, std::string> m_createdRemoteIdByLocal;
    std::unordered_set<std::string> m_downloadedIds; // O(1) cache avoids 120 SD stat()/sec in render!
    switube::YtAuthConfig m_auth;
    bool m_authBusy = false;
    bool m_oauthPolling = false;
    std::string m_qrUrl;
    std::string m_qrUserCode;
    std::string m_authStatus;
    std::string m_authError;
    bool m_clientReady = false;
    bool m_loadingFeed = false;
    bool m_loadingPlay = false;
    bool m_syncingPlaylist = false;
    bool m_shuffle = false;
    bool m_currentOffline = false;
    bool m_downloading = false;
    std::string m_downloadingTitle;
    YtRepeatMode m_repeatMode = YtRepeatMode::Off;
    std::string m_browseTitle = "YouTube Music";
    std::string m_browsePlaylistId;
    std::string m_browsePlaylistCover;
    std::string m_statusText;
    std::string m_errorText;
    std::vector<switube::YtTrack> m_speedDial;
    std::vector<switube::YtTrack> m_browseItems;
    std::vector<switube::YtTrack> m_queue;
    std::vector<switube::YtTrack> m_recent;
    std::vector<YtSavedPlaylist> m_playlists;
    int m_queueIndex = -1;
    switube::YtTrack m_current;
    uint64_t m_playGen = 0;
};

} // namespace chrysalis
