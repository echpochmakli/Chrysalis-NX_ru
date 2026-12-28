#pragma once

#include "core/ImageUtil.hpp"
#ifdef __SWITCH__
#include <switch.h>
#endif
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
    uint64_t revision() const { return m_state ? m_state->revision.load(std::memory_order_acquire) : 1ULL; }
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

    struct DiskCreds {
        std::string clientId;
        std::string refreshToken;
        std::string accessToken;
        int64_t expiresEpochSec = 0;
    };

    struct State {
        mutable std::mutex mutex;
        mutable std::mutex diskMutex;
        std::condition_variable cv;
        std::atomic<bool> stop{false};
        std::atomic<bool> sleeping{false};
        std::atomic<bool> watchingAtomic{false};
        std::atomic<bool> done{false};
        std::atomic<uint64_t> revision{1};

        bool initialized = false;
        bool watching = false;
        int64_t nextPollMs = 0;
        int64_t nextDevicesMs = 0;
        bool libraryLoaded = false;

        std::string clientId;
        std::string accessToken;
        std::string refreshToken;
        int64_t expiresEpochSec = 0;

        SpotifyLoginState loginState = SpotifyLoginState::Idle;
        std::string loginUrl;
        std::string loginStatus;
        std::string loginError;
        std::string pkceVerifier;
        std::string oauthState;
        std::string loginSessionToken;
        std::string authCode;
        int loginServerFd = -1;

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
        std::string pendingToastErr;

        std::string coverForUrl;
        img::DecodedImage decodedCover;
        bool hasNewCover = false;

        std::deque<Command> cmds;
    };

    static void workerLoop(std::shared_ptr<State> st);
    static void loadDisk(const std::shared_ptr<State>& st);
    static DiskCreds snapshotCredsLocked(const State& st);
    static void saveDisk(const std::shared_ptr<State>& st, const DiskCreds& creds);
    static void bumpRevisionLocked(State& st);

    static bool openLoginServerLocked(State& st);
    static void closeLoginServerLocked(State& st);
    static void serveLoginOnce(const std::shared_ptr<State>& st);

    static long httpRequest(const std::shared_ptr<State>& st, void* curlHandle,
                            const char* method, const std::string& url,
                            const std::string& body, const std::vector<std::string>& headers,
                            std::string& outBody, bool allowRedirects = false,
                            int* outRetryAfterSec = nullptr);
    static long spotifyApi(const std::shared_ptr<State>& st, void* curlHandle,
                           const char* method, const std::string& path,
                           const std::string& jsonBody, std::string& outBody,
                           int* outRetryAfterSec = nullptr);
    static bool refreshAccessToken(const std::shared_ptr<State>& st, void* curlHandle);
    static void exchangeAuthCode(const std::shared_ptr<State>& st, void* curlHandle);
    static void pollPlayback(const std::shared_ptr<State>& st, void* curlHandle);
    static void fetchDevices(const std::shared_ptr<State>& st, void* curlHandle);
    static void fetchLibrary(const std::shared_ptr<State>& st, void* curlHandle);
    static void searchTracks(const std::shared_ptr<State>& st, void* curlHandle, const std::string& query);
    static void executeCommand(const std::shared_ptr<State>& st, void* curlHandle, const Command& cmd);

    std::shared_ptr<State> m_state = std::make_shared<State>();
#ifdef __SWITCH__
    Thread m_nxThread{};
    bool m_nxThreadActive = false;
#else
    std::thread m_thread;
#endif
};

} // namespace chrysalis
