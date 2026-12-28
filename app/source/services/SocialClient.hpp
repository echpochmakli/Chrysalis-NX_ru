#pragma once
#include "core/Config.hpp"
#include "core/ImageUtil.hpp"
#include <nxui/core/GpuDevice.hpp>
#include <nxui/core/Renderer.hpp>
#include <nxui/core/Texture.hpp>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace chrysalis {

enum class PresenceState {
    Online,
    Idle,
    Dnd,
    Offline,
};

struct SocialEntry {
    std::string id;
    std::string name;
    std::string activity;    // e.g. "Playing Celeste" or "Online" or recent message
    std::string avatarUrl;
    PresenceState status = PresenceState::Offline;
    bool hasUnread = false;
    bool isPlaying = false;
    bool isDiscord = true;   // true = Discord/Companion, false = RetroAchievements friend
};

struct SocialSnapshot {
    bool discordConnected = false;
    std::string discordStatusText = "Not linked";
    std::string lastBroadcastGame;
    int onlineCount = 0;
    int unreadCount = 0;
    std::vector<SocialEntry> discordFriends;
    std::vector<SocialEntry> raFriends;
};

class SocialClient {
public:
    ~SocialClient() { shutdown(); }

    void initialize(const Config& cfg);
    void updateConfig(const Config& cfg);
    void requestStop();
    void shutdown();

    void refreshNow();
    void broadcastPresence(const std::string& gameTitle, const std::string& platform,
                           const std::string& playtimeStr, bool shareToWebhook = false);

    void pumpUploads(nxui::GpuDevice& gpu, nxui::Renderer& ren, int maxPerFrame = 2);

    SocialSnapshot snapshot() const;
    const nxui::Texture* getAvatarTexture(const std::string& avatarUrl, int maxDim = 96);
    void trimForSleep();

private:
    struct PresenceJob {
        std::string title;
        std::string platform;
        std::string playtime;
        bool sendWebhook = false;
    };
    struct AvatarJob {
        std::string url;
        int maxDim = 96;
    };
    struct ReadyAvatar {
        std::string url;
        img::DecodedImage img;
    };
    struct CachedAvatar {
        std::unique_ptr<nxui::Texture> tex;
        uint64_t lastUsed = 0;
        size_t bytes = 0;
    };

    // Shared with the background worker so shutdown() can safely abandon a thread blocked in DNS (C-05).
    struct State {
        std::atomic<bool> stop{false};
        std::atomic<bool> wantRefresh{false};
        std::atomic<bool> done{true};

        mutable std::mutex mutex;
        std::condition_variable cv;
        std::condition_variable doneCv;

        bool rpcEnabled = true;
        std::string companionUrl;
        std::string webhookUrl;
        std::string botToken;
        std::string channelId;
        std::string raUser;
        std::string raKey;
        int64_t lastRefreshSec = 0;

        SocialSnapshot snap;
        std::deque<PresenceJob> presenceQueue;
        std::deque<AvatarJob> avatarQueue;
        std::unordered_map<std::string, bool> avatarRequested;
        std::unordered_map<std::string, int64_t> avatarFailedUntil; // 60s backoff prevents 60 FPS storms!
        std::deque<ReadyAvatar> readyAvatars;
    };

    static void workerLoop(std::shared_ptr<State> st);
    static void fetchRaFriends(void* curlHandle, const std::shared_ptr<State>& st,
                               const std::string& user, const std::string& key);
    static void fetchDiscordSocial(void* curlHandle, const std::shared_ptr<State>& st,
                                   const std::string& companionUrl,
                                   const std::string& botToken,
                                   const std::string& channelId);
    static std::string httpRequest(void* curlHandle, const std::shared_ptr<State>& st,
                                   const std::string& url,
                                   const std::string* postJson = nullptr,
                                   const std::string& authHeader = "");
    static bool downloadAvatar(void* curlHandle, const std::shared_ptr<State>& st,
                               const std::string& url, int maxDim, img::DecodedImage& out);

    std::shared_ptr<State> m_state = std::make_shared<State>();
    std::thread m_worker;

    uint64_t m_avatarTick = 0;
    size_t m_avatarBytes = 0;
    std::unordered_map<std::string, CachedAvatar> m_avatarTex;
};

} // namespace chrysalis
