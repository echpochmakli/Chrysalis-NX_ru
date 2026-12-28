#pragma once

#include "core/ImageUtil.hpp"
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace chrysalis {

struct SpotifyDevice {
    std::string id;
    std::string name;
    std::string type;
    bool active = false;
    int volume = -1;
};

struct SpotifyPlaylist {
    std::string id;
    std::string uri;
    std::string name;
    std::string owner;
    std::string imageUrl;
    int trackCount = 0;
};

struct SpotifyTrackItem {
    std::string id;
    std::string uri;
    std::string title;
    std::string artist;
    std::string album;
    std::string imageUrl;
    uint32_t durationMs = 0;
};

struct SpotifyNowPlaying {
    bool active = false;
    bool playing = false;
    bool shuffle = false;
    int repeat = 0; // 0=Off, 1=Context (Playlist), 2=Track
    uint32_t progressMs = 0;
    uint32_t durationMs = 0;
    int volume = -1;
    std::string track;
    std::string artist;
    std::string album;
    std::string deviceName;
    std::string deviceId;
    std::string coverUrl;
    int64_t sampledAtMs = 0; // steady clock ms when progressMs was sampled

    uint32_t interpolatedProgressMs(int64_t nowMs) const {
        if (!active || durationMs == 0) return 0;
        if (!playing || sampledAtMs <= 0 || nowMs <= sampledAtMs) {
            return progressMs > durationMs ? durationMs : progressMs;
        }
        const uint64_t delta = static_cast<uint64_t>(nowMs - sampledAtMs);
        const uint64_t cur = static_cast<uint64_t>(progressMs) + delta;
        return cur > durationMs ? durationMs : static_cast<uint32_t>(cur);
    }
};

enum class SpotifyLoginState {
    Idle = 0,
    Waiting,
    Exchanging,
    Done,
    Failed
};

struct SpotifySnapshot {
    bool signedIn = false;
    std::string clientId;
    SpotifyLoginState loginState = SpotifyLoginState::Idle;
    std::string loginUrl;
    std::string loginStatus;
    std::string loginError;
    SpotifyNowPlaying now;
    std::vector<SpotifyPlaylist> playlists;
    std::vector<SpotifyTrackItem> recent;
    std::vector<SpotifyTrackItem> searchResults;
    std::string searchQuery;
    bool searchLoading = false;
    bool libraryLoading = false;
    std::vector<SpotifyDevice> devices;
    std::string statusText;
    std::string errorText;
    uint64_t revision = 0;
};

// Built-in Spotify Connect Remote powered by Spotify Web API + PKCE QR OAuth.
// Controls Spotify playback on your phone, PC, or speaker while showing live
// Now Playing, album art, playlists, recently played, search, and device switching.
class SpotifyService {
public:
    static constexpr const char* kConfigPath = "sdmc:/switch/ChrysalisNX/spotify.json";
    static constexpr const char* kDefaultRedirect = "http://127.0.0.1:8955/callback";
    static constexpr uint16_t kLoginPort = 8955;

    enum class CmdKind {
        PlayPause,
        Next,
        Previous,
        Shuffle,
        Repeat,
        Seek,
        Volume,
        PlayContext,
        PlayTrack,
        TransferDevice,
        RefreshLibrary,
        RefreshDevices,
        SearchTracks,
        PollNow,
    };

    SpotifyService() = default;
    ~SpotifyService() { shutdown(); }

    void initialize();
    void requestStop();
    void shutdown();

    void setWatching(bool on);
    void setSleeping(bool sleeping);

    bool signedIn() const;
    uint64_t revision() const { return m_revision.load(std::memory_order_relaxed); }
    void refreshSnapshot(SpotifySnapshot& out, uint64_t& inOutRev) const;
    SpotifyNowPlaying nowPlayingSummary() const;

    void setClientId(const std::string& clientId);
    std::string beginQrLogin(std::string& outErr);
    void submitCallbackInput(const std::string& rawInput);
    void cancelQrLogin();
    void signOut();

    void togglePlayPause();
    void nextTrack();
    void prevTrack();
    void toggleShuffle();
    void cycleRepeat();
    void seekTo(uint32_t ms);
    void setVolume(int percent);
    void playContextUri(const std::string& uri);
    void playTrackUri(const std::string& uri);
    void transferToDevice(const std::string& deviceId);
    void requestRefreshAll();
    void requestSearch(const std::string& query);

    std::string takeError();
    bool takeDecodedCover(img::DecodedImage& outImg);

    static int64_t steadyNowMs();
    static std::string querySwitchLanIp();

private:
    struct Command {
        CmdKind kind = CmdKind::PollNow;
        int intArg = 0;
        std::string strArg;
    };

    void workerLoop();
    void loadDisk();
    void saveDiskLocked() const;
    void bumpRevisionLocked();

    bool openLoginServer();
    void closeLoginServer();
    void serveLoginOnce();

    long httpRequest(void* curlHandle, const char* method, const std::string& url,
                     const std::string& body, const std::vector<std::string>& headers,
                     std::string& outBody) const;
    long spotifyApi(void* curlHandle, const char* method, const std::string& path,
                    const std::string& jsonBody, std::string& outBody);
    bool refreshAccessToken(void* curlHandle);
    void exchangeAuthCode(void* curlHandle);
    void pollPlayback(void* curlHandle);
    void fetchDevices(void* curlHandle);
    void fetchLibrary(void* curlHandle);
    void searchTracks(void* curlHandle, const std::string& query);
    void executeCommand(void* curlHandle, const Command& cmd);

    mutable std::mutex m_mutex;
    std::condition_variable m_cv;
    std::thread m_thread;
    std::atomic<bool> m_stop{false};
    std::atomic<bool> m_sleeping{false};
    std::atomic<uint64_t> m_revision{1};

    bool m_initialized = false;
    bool m_watching = false;
    int64_t m_nextPollMs = 0;
    int64_t m_nextDevicesMs = 0;
    bool m_libraryLoaded = false;

    std::string m_clientId;
    std::string m_accessToken;
    std::string m_refreshToken;
    int64_t m_expiresEpochSec = 0;

    SpotifyLoginState m_loginState = SpotifyLoginState::Idle;
    std::string m_loginUrl;
    std::string m_loginStatus;
    std::string m_loginError;
    std::string m_pkceVerifier;
    std::string m_oauthState;
    std::string m_authCode;
    int m_loginServerFd = -1;

    SpotifyNowPlaying m_now;
    std::vector<SpotifyPlaylist> m_playlists;
    std::vector<SpotifyTrackItem> m_recent;
    std::vector<SpotifyTrackItem> m_searchResults;
    std::string m_searchQuery;
    bool m_searchLoading = false;
    bool m_libraryLoading = false;
    std::vector<SpotifyDevice> m_devices;
    std::string m_statusText;
    std::string m_errorText;
    std::string m_pendingToastErr;

    std::string m_coverForUrl;
    img::DecodedImage m_decodedCover;
    bool m_hasNewCover = false;

    std::deque<Command> m_cmds;
};

} // namespace chrysalis
