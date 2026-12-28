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
    bool isFetching() const { return m_fetching.load(); }
    uint64_t revision() const { return m_revision.load(); }
    int totalPoints() const { return m_totalPoints.load(); }

private:
    struct ReadyBadge {
        std::string cacheKey;
        img::DecodedImage img;
    };
    struct CachedBadge {
        std::unique_ptr<nxui::Texture> tex;
        uint64_t lastUsed = 0;
    };

    void workerLoop();
    bool enqueueGameDetailsLocked(int gameId);
    std::string httpGet(const std::string& url) const;
    bool downloadBadge(const std::string& badgeName, bool unlocked, img::DecodedImage& out);

    std::string m_user;
    std::string m_apiKey;

    std::atomic<bool> m_stop{false};
    std::atomic<bool> m_fetching{false};
    std::atomic<bool> m_wantSummary{false};
    std::atomic<uint64_t> m_revision{0};
    std::atomic<int> m_totalPoints{0};
    std::unordered_map<std::string, int> m_matchCache; // (ticoSys|platform|title) -> index in recentGames (-1 = none)
    std::thread m_worker;

    std::mutex m_mutex;
    std::condition_variable m_cv;
    RaUserProfile m_profile;
    std::unordered_map<int, RaGameProgress> m_gameDetails;
    std::deque<int> m_gameDetailsOrder;
    std::deque<int> m_gameQueue;
    std::unordered_set<int> m_gameInFlight;
    std::unordered_map<int, int64_t> m_gameFailedUntil;
    std::unordered_map<int, int> m_gameFailCount;
    std::deque<std::pair<std::string, bool>> m_badgeQueue;
    std::unordered_map<std::string, bool> m_badgeRequested;
    std::unordered_map<std::string, int64_t> m_badgeFailedUntil;
    std::deque<ReadyBadge> m_readyBadges;

    uint64_t m_badgeTick = 0;
    std::unordered_map<std::string, CachedBadge> m_badgeTex;
};

} // namespace chrysalis
