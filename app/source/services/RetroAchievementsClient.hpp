#pragma once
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
#include <unordered_set>
#include <vector>

namespace chrysalis {

struct RaAchievement {
    int id = 0;
    std::string title;
    std::string description;
    std::string badgeName;
    int points = 0;
    bool unlocked = false;
    bool hardcore = false;
};

struct RaGameProgress {
    int gameId = 0;
    int consoleId = 0;
    std::string title;
    std::string normTitle; // Pre-normalized once on worker thread (0 allocs on UI scroll!)
    std::string consoleName;
    int numUnlocked = 0;
    int numTotal = 0;
    int pointsEarned = 0;
    int pointsTotal = 0;
    std::vector<RaAchievement> achievements;
};

struct RaUserProfile {
    std::string username;
    int totalPoints = 0;
    int totalSoftcorePoints = 0;
    int rank = 0;
    bool loaded = false;
    std::vector<RaGameProgress> recentGames;
};

class RetroAchievementsClient {
public:
    ~RetroAchievementsClient() { shutdown(); }

    void initialize(const std::string& username, const std::string& apiKey);
    void requestStop();
    void shutdown();

    void refreshUserSummary();
    void requestGameDetails(int gameId);

    void pumpUploads(nxui::GpuDevice& gpu, nxui::Renderer& ren, int maxPerFrame = 3);

    RaUserProfile profileSnapshot();

    // STRICT game-specific + console-scoped match! Never cross-matches GBA vs DS vs PS1 or native Switch.
    // Returns outMatched = false when the selected game has no matching RetroAchievements set.
    RaGameProgress getProgressForGame(const std::string& gameTitle,
                                      const std::string& platform,
                                      bool& outMatched,
                                      const std::string& ticoSystem = "");

    // Maps Chrysalis platform label or Tico system slug to RetroAchievements ConsoleID
    // (-1 = non-RA platform like Switch/Homebrew, 0 = generic/unknown, >0 = exact RA ConsoleID)
    static int consoleIdForSystem(const std::string& platformOrSlug);

    // For global RetroAchievements profile view (opened from Dock Trophy icon or [X])
    int globalGameCount();
    RaGameProgress getGlobalGame(int index);

    const nxui::Texture* getBadgeTexture(const std::string& badgeName, bool unlocked);
    bool isFetching() const { return m_state && m_state->fetching.load(); }
    uint64_t revision() const { return m_state ? m_state->revision.load() : 0; }
    int totalPoints() const { return m_state ? m_state->totalPoints.load() : 0; }

private:
    struct ReadyBadge {
        std::string cacheKey;
        img::DecodedImage img;
    };
    struct CachedBadge {
        std::unique_ptr<nxui::Texture> tex;
        uint64_t lastUsed = 0;
    };

    // Shared with the background worker so shutdown() can safely abandon a thread blocked in DNS (C-05).
    struct State {
        std::string user;
        std::string apiKey;

        std::atomic<bool> stop{false};
        std::atomic<bool> done{true};
        std::atomic<bool> fetching{false};
        std::atomic<bool> wantSummary{false};
        std::atomic<bool> manualSummary{false};
        std::atomic<uint64_t> revision{0};
        std::atomic<int> totalPoints{0};

        std::mutex mutex;
        std::condition_variable cv;
        std::condition_variable doneCv;
        RaUserProfile profile;
        std::unordered_map<std::string, int> matchCache; // (ticoSys|platform|title) -> index in recentGames (-1 = none)
        std::unordered_map<int, RaGameProgress> gameDetails;
        std::deque<int> gameDetailsOrder;
        std::deque<int> gameQueue;
        std::unordered_set<int> gameInFlight;
        std::unordered_map<int, int64_t> gameFailedUntil;
        std::unordered_map<int, int> gameFailCount;
        std::deque<std::pair<std::string, bool>> badgeQueue;
        std::unordered_map<std::string, bool> badgeRequested;
        std::unordered_map<std::string, int64_t> badgeFailedUntil;
        std::deque<ReadyBadge> readyBadges;
    };

    void ensureWorkerStarted();
    static void workerLoop(std::shared_ptr<State> st);
    static bool enqueueGameDetailsLocked(State& st, int gameId);
    static std::string httpGet(void* curlHandle, const std::shared_ptr<State>& st, const std::string& url);
    static bool downloadBadge(void* curlHandle, const std::shared_ptr<State>& st,
                              const std::string& badgeName, bool unlocked, img::DecodedImage& out);

    std::shared_ptr<State> m_state = std::make_shared<State>();
    std::thread m_worker;

    uint64_t m_badgeTick = 0;
    std::unordered_map<std::string, CachedBadge> m_badgeTex;
};

} // namespace chrysalis
