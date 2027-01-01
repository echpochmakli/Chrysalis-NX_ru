#pragma once
#include <nxui/core/GpuDevice.hpp>
#include <nxui/core/Renderer.hpp>
#include <nxui/core/Texture.hpp>
#include <switch.h>
#include <array>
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

struct UserAccountInfo {
    AccountUid uid{};
    std::string uidHex;
    std::string nickname;
    std::unique_ptr<nxui::Texture> avatar;
};

struct GameActivityStats {
    uint64_t titleId = 0;
    uint64_t totalPlaySec = 0;
    uint32_t timesPlayed = 0;
    uint64_t avgPlaySec = 0;
    uint64_t firstPlayedPosix = 0;
    uint64_t lastPlayedPosix = 0;
    std::array<float, 7> dailyHours{}; // [0] = 6 days ago ... [6] = today
    bool hasData = false;
};

struct PlayStatSummary {
    uint64_t titleId = 0;
    std::string entryKey; // Non-empty for Tico ROMs (titleId == 0)
    uint64_t playTimeSeconds = 0;
    uint32_t playCount = 0;
    uint64_t lastPlayedTimestamp = 0;
};

enum class ControllerKind : uint8_t {
    Handheld = 0,
    DualJoyCon = 1,
    ProController = 2,
    SingleJoyCon = 3,
};

struct SystemStatusSnapshot {
    int batteryPercent = 100;
    bool charging = false;
    bool wifiConnected = false;
    int wifiStrength = 0; // 0..3
    bool isDocked = false;
    ControllerKind controllerKind = ControllerKind::Handheld;
    uint32_t ctrlColorLeft  = 0x0AB9E6FFu; // Real Joy-Con / Pro body color (0xRRGGBBAA)
    uint32_t ctrlColorRight = 0xFF3C28FFu; // Real Joy-Con R body color (0xRRGGBBAA)
    int localHour = 12;
    int localMinute = 0;
    int localYear = 2026;
    int localMonth = 1;
    int localDay = 1;
    std::string clockText = "12:00 PM";
    std::string dateText  = "";
    std::array<std::string, 7> dayLabels{"Пн", "Вт", "Ср", "Чт", "Пт", "Сб", "Вс"};
    float brightness = 0.7f;

    // Hardware telemetry (Tier B)
    int socTempC = 0;
    int pcbTempC = 0;
    int gpuMhz = 0;
    std::string atmosphereVersion;
    bool isEmuNand = false;
};

class SystemInfo {
public:
    ~SystemInfo() { shutdown(); }

    void initialize(nxui::GpuDevice& gpu, nxui::Renderer& ren,
                    const std::string& preferredUidHex = "");
    void requestStop();
    void shutdown();

    void update(float dt, bool use24Hour, bool wantThermal = false);
    void setSleeping(bool sleeping);
    void forcePollNow() { m_pollTimer = 99.f; }

    const SystemStatusSnapshot& status() const { return m_status; }
    std::string displayProfileName() const { return m_accounts.empty() ? "Игрок" : m_profileName; }
    const std::string& profileName() const { return m_profileName; }
    const nxui::Texture* profileAvatar() const {
        return (m_profileAvatar && m_profileAvatar->valid()) ? m_profileAvatar : nullptr;
    }

    // Multi-user accounts (Tier A)
    const std::vector<UserAccountInfo>& accounts() const { return m_accounts; }
    int activeAccountIndex() const { return m_activeAccountIdx; }
    AccountUid activeAccountUid() const;
    std::string activeAccountUidHex() const;
    void setActiveAccount(int idx);
    void setActiveAccountByHex(const std::string& uidHex);

    // Non-blocking cached Horizon pdm:qry stats for a Switch Title ID!
    // Never blocks the UI thread — queues async lookup on miss & bumps statsRevision().
    GameActivityStats getGameActivity(uint64_t titleId);
    // Non-blocking cached Tico retro ROM playtime & 7-day activity stats (persisted in tico_playtime.json)
    GameActivityStats getTicoActivity(const std::string& key) const;
    uint64_t statsRevision() const { return m_statsRevision.load(std::memory_order_relaxed); }
    // Overall console 7-day & lifetime activity (sums across both Switch & Tico played titles)
    GameActivityStats getOverallActivity();
    // Top played games (Switch + Tico) sorted descending by lifetime playTimeSeconds
    std::vector<PlayStatSummary> topPlayedGames(size_t maxCount = 10) const;
    // Fast single-lock snapshots of cached lifetime play seconds (for MostPlayed view sort)
    std::unordered_map<uint64_t, uint64_t> playSecondsSnapshot() const;
    std::unordered_map<std::string, uint64_t> ticoPlaySecondsSnapshot() const;
    // Async triggers (0 UI-thread SD I/O): ingest daemon-flushed Tico playtime or record standalone launch
    void refreshTicoPlaytimeAsync();
    void recordTicoLaunchOnlyAsync(const std::string& key, uint64_t nowUtc);

    // v2.0 Live SoC temperature polled safely on background thread every ~3s (-1.0f if unavailable)
    float socTempC() const { return m_socTempC.load(std::memory_order_relaxed); }
    bool isOverheating() const { return socTempC() >= 60.0f; }

    void setBrightness(float b);

    // Tier A/B System Utilities (run safely on worker or on-demand; cancellable via stop flag!)
    static bool syncClockFromHttps(std::string& outMsg, const std::atomic<bool>* stop = nullptr);
    static bool setManualClock(int year, int month, int day, int hour, int minute, std::string& outMsg);
    static std::string runPingTest(const std::atomic<bool>* stop = nullptr);
    static std::string runSdBenchmark(const std::atomic<bool>* stop = nullptr);
    static std::string formatUidHex(const AccountUid& uid);

    static std::string formatDuration(uint64_t seconds);
    static std::string formatDate(uint64_t posixSec);

private:
    void pollHardware(bool use24Hour);
    void pollTelemetry();
    void pollSocTempScoped();
    void loadAllProfiles(nxui::GpuDevice& gpu, nxui::Renderer& ren, const std::string& preferredUidHex);
    void scanRecentPlayEventsAsync();

    SystemStatusSnapshot m_status;
    std::string m_profileName = "Player";
    const nxui::Texture* m_profileAvatar = nullptr; // Points into m_accounts[m_activeAccountIdx]
    std::vector<UserAccountInfo> m_accounts;
    int m_activeAccountIdx = -1;

    float m_pollTimer = 99.f;
    float m_telemetryTimer = 99.f;
    bool m_last24h = false;

    std::atomic<bool> m_stop{false};
    std::atomic<bool> m_wantThermal{false};
    std::atomic<bool> m_sleeping{false};
    std::atomic<uint64_t> m_statsRevision{0};
    std::atomic<float> m_socTempC{-1.0f};
    std::atomic<float> m_pcbTempC{-1.0f};
    std::thread m_pdmThread;
    mutable std::mutex m_pdmMutex;
    std::condition_variable m_pdmCv;
    std::deque<uint64_t> m_pdmPriorityQueue;
    std::unordered_set<uint64_t> m_pdmRequested;
    struct TicoPlayRecord {
        uint64_t totalPlaySec = 0;
        uint32_t timesPlayed = 0;
        uint64_t firstPlayedPosix = 0;
        uint64_t lastPlayedPosix = 0;
        std::unordered_map<std::string, uint64_t> dailySec; // "YYYY-MM-DD" -> seconds
    };

    std::unordered_map<uint64_t, GameActivityStats> m_statsCache;
    std::unordered_map<uint64_t, std::array<float, 7>> m_dailyByTid;
    std::vector<uint64_t> m_discoveredTids;
    std::array<float, 7> m_dailyTotal{};
    std::unordered_map<std::string, TicoPlayRecord> m_ticoStats;
    std::unordered_map<std::string, std::array<float, 7>> m_ticoDailyHours;
    std::array<float, 7> m_ticoDailyTotal{};
    bool m_ticoRefreshPending = false;
    std::deque<std::pair<std::string, uint64_t>> m_ticoManualLaunches;
    bool m_eventsScanned = false;
    uint64_t m_todayMidnightUtc = 0;
};

} // namespace chrysalis
