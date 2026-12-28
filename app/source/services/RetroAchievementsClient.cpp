#include "services/RetroAchievementsClient.hpp"
#include "core/BackgroundThread.hpp"
#include "core/ClockWrap.hpp"
#include "core/Config.hpp"
#include "core/DisplayFit.hpp"
#include "core/WorkerAffinity.hpp"
#include "switchu/tls_roots.hpp"
#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <switch.h>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <set>

namespace fs = std::filesystem;

namespace chrysalis {

namespace {
constexpr size_t kMaxRaJsonBytes  = 4u * 1024u * 1024u;
constexpr size_t kMaxRaBadgeBytes = 1u * 1024u * 1024u;
constexpr uint64_t kRaSummaryCacheTtlSec = 1800ULL; // 30-min disk TTL cache (M-03)

struct RaStrSink {
    std::string* out;
    const std::atomic<bool>* stop;
};

struct RaVecSink {
    std::vector<uint8_t>* out;
    const std::atomic<bool>* stop;
};

size_t raWriteStr(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* sink = static_cast<RaStrSink*>(userdata);
    if (!sink || (sink->stop && sink->stop->load(std::memory_order_relaxed))) return 0;
    const size_t n = size * nmemb;
    if (sink->out->size() + n > kMaxRaJsonBytes) return 0;
    try {
        sink->out->append(static_cast<const char*>(ptr), n);
    } catch (...) {
        return 0;
    }
    return n;
}

size_t raWriteVec(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* sink = static_cast<RaVecSink*>(userdata);
    if (!sink || (sink->stop && sink->stop->load(std::memory_order_relaxed))) return 0;
    const size_t n = size * nmemb;
    if (sink->out->size() + n > kMaxRaBadgeBytes) return 0;
    auto* b = static_cast<const uint8_t*>(ptr);
    try {
        sink->out->insert(sink->out->end(), b, b + n);
    } catch (...) {
        return 0;
    }
    return n;
}

std::string raUrlEscape(CURL* curl, const std::string& s) {
    if (!curl || s.empty()) return {};
    char* esc = curl_easy_escape(curl, s.c_str(), static_cast<int>(s.size()));
    if (!esc) return {};
    std::string out(esc);
    curl_free(esc);
    return out;
}

bool isNetworkConnected() {
    NifmInternetConnectionStatus status{};
    if (R_FAILED(nifmGetInternetConnectionStatus(nullptr, nullptr, &status)))
        return true; // If nifm isn't initialized, let curl attempt the connection
    return status == NifmInternetConnectionStatus_Connected;
}

std::string raSummaryCachePath() {
    return std::string(Config::kRaCacheDir) + "/summary_cache.json";
}

bool saveTextAtomicBak(const std::string& path, const std::string& content) {
    std::error_code ec;
    fs::create_directories(fs::path(path).parent_path(), ec);
    const std::string tmpPath = path + ".tmp";
    const std::string bakPath = path + ".bak";
    {
        std::ofstream f(tmpPath, std::ios::binary | std::ios::trunc);
        if (!f.is_open()) return false;
        f.write(content.data(), static_cast<std::streamsize>(content.size()));
        f.flush();
        f.close();
        if (f.fail()) {
            fs::remove(tmpPath, ec);
            return false;
        }
    }
    ec.clear();
    const bool hadOld = fs::exists(path, ec) && !ec;
    if (hadOld) {
        ec.clear();
        fs::remove(bakPath, ec);
        ec.clear();
        fs::rename(path, bakPath, ec);
    }
    ec.clear();
    fs::rename(tmpPath, path, ec);
    if (ec) {
        if (hadOld) {
            std::error_code rec;
            fs::rename(bakPath, path, rec);
        }
        std::error_code tec;
        fs::remove(tmpPath, tec);
        return false;
    }
    if (hadOld) {
        ec.clear();
        fs::remove(bakPath, ec);
    }
    return true;
}

bool loadSummaryCacheFromDisk(const std::string& expectedUser, RaUserProfile& outProf, uint64_t& outSavedUtc) {
    const std::string basePath = raSummaryCachePath();
    for (const std::string& p : {basePath, basePath + ".bak"}) {
        std::ifstream f(p, std::ios::binary);
        if (!f.is_open()) continue;
        try {
            auto j = nlohmann::json::parse(f);
            if (!j.is_object() || j.value("version", 0) != 1) continue;
            const std::string cachedUser = j.value("username", "");
            if (cachedUser.empty() || cachedUser != expectedUser) continue;
            outSavedUtc = j.value("saved_utc", uint64_t{0});
            RaUserProfile prof;
            prof.username = cachedUser;
            prof.totalPoints = j.value("total_points", 0);
            prof.totalSoftcorePoints = j.value("softcore_points", 0);
            prof.rank = j.value("rank", 0);
            prof.loaded = true;
            if (j.contains("games") && j["games"].is_array()) {
                for (const auto& g : j["games"]) {
                    RaGameProgress gp;
                    gp.gameId = g.value("id", 0);
                    gp.consoleId = g.value("cid", 0);
                    gp.title = g.value("title", "");
                    gp.normTitle = g.value("norm", "");
                    gp.consoleName = g.value("cname", "");
                    gp.numUnlocked = g.value("u", 0);
                    gp.numTotal = g.value("t", 0);
                    if (gp.gameId > 0) prof.recentGames.push_back(std::move(gp));
                }
            }
            outProf = std::move(prof);
            return true;
        } catch (...) {}
    }
    return false;
}

void saveSummaryCacheToDisk(const RaUserProfile& prof) {
    if (!prof.loaded || prof.username.empty()) return;
    try {
        nlohmann::json j;
        j["version"] = 1;
        j["username"] = prof.username;
        j["saved_utc"] = chrysalis::clock::nowUtcSec();
        j["total_points"] = prof.totalPoints;
        j["softcore_points"] = prof.totalSoftcorePoints;
        j["rank"] = prof.rank;
        nlohmann::json games = nlohmann::json::array();
        for (const auto& gp : prof.recentGames) {
            games.push_back({
                {"id", gp.gameId},
                {"cid", gp.consoleId},
                {"title", gp.title},
                {"norm", gp.normTitle},
                {"cname", gp.consoleName},
                {"u", gp.numUnlocked},
                {"t", gp.numTotal}
            });
        }
        j["games"] = std::move(games);
        saveTextAtomicBak(raSummaryCachePath(), j.dump());
    } catch (...) {}
}

std::string stripTagsAndNorm(const std::string& raw) {
    std::string cleaned;
    int p = 0, b = 0;
    for (char c : raw) {
        if (c == '(') { ++p; continue; }
        if (c == ')' && p > 0) { --p; continue; }
        if (c == '[') { ++b; continue; }
        if (c == ']' && b > 0) { --b; continue; }
        if (p > 0 || b > 0) continue;
        cleaned.push_back(c);
    }
    std::string out;
    for (unsigned char c : cleaned) {
        if (std::isalnum(c)) out.push_back(static_cast<char>(std::tolower(c)));
        else if (std::isspace(c) || c == ':' || c == '-' || c == '_') {
            if (!out.empty() && out.back() != ' ') out.push_back(' ');
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    if (out.rfind("the ", 0) == 0) out = out.substr(4);
    return out;
}

std::string compactNorm(const std::string& s) {
    std::string out;
    for (unsigned char c : stripTagsAndNorm(s)) {
        if (std::isalnum(c)) out.push_back(static_cast<char>(c));
    }
    return out;
}

bool strictNormMatch(const std::string& a, const std::string& b) {
    if (a.size() < 4 || b.size() < 4) return false;
    if (a == b) return true;

    // Allow suffix variants like "Ocarina of Time 3D" vs "Legend of Zelda Ocarina of Time"
    // only when the shorter string is at least 70% of the longer and >= 8 chars!
    const std::string& shorter = (a.size() < b.size()) ? a : b;
    const std::string& longer  = (a.size() < b.size()) ? b : a;
    if (shorter.size() >= 8 &&
        longer.find(shorter) != std::string::npos &&
        shorter.size() * 10 >= longer.size() * 7) {
        return true;
    }
    return false;
}

std::string toLowerTrim(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    bool prevSp = true;
    for (unsigned char c : raw) {
        if (std::isspace(c)) {
            if (!prevSp) { out.push_back(' '); prevSp = true; }
        } else {
            out.push_back(static_cast<char>(std::tolower(c)));
            prevSp = false;
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

int64_t steadyNowSec() {
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

int parseIntField(const nlohmann::json& j, const char* key, int def = 0) {
    if (!j.contains(key)) return def;
    const auto& v = j[key];
    if (v.is_number_integer()) return v.get<int>();
    if (v.is_string()) {
        try { return std::stoi(v.get<std::string>()); } catch (...) {}
    }
    return def;
}

std::string parseStrField(const nlohmann::json& j, const char* key) {
    if (!j.contains(key)) return {};
    const auto& v = j[key];
    if (v.is_string()) return v.get<std::string>();
    if (v.is_number_integer()) return std::to_string(v.get<int64_t>());
    return {};
}
} // namespace

int RetroAchievementsClient::consoleIdForSystem(const std::string& platformOrSlug) {
    const std::string s = toLowerTrim(platformOrSlug);
    if (s.empty()) return 0;

    // Non-RetroAchievements platforms: NEVER attach retro achievements to Switch/Homebrew/Folders!
    if (s == "switch" || s == "nintendo switch" || s == "homebrew" ||
        s == "folder" || s == "custom folder") {
        return -1;
    }

    // Exact RetroAchievements ConsoleIDs
    if (s == "md" || s == "genesis" || s == "genesis / md" || s == "mega drive" ||
        s == "genesis/mega drive" || s == "sega genesis") return 1;
    if (s == "n64" || s == "nintendo 64") return 2;
    if (s == "snes" || s == "sfc" || s == "super nintendo" ||
        s == "snes/super famicom" || s == "super famicom") return 3;
    if (s == "gb" || s == "game boy") return 4;
    if (s == "gba" || s == "game boy adv" || s == "game boy advance") return 5;
    if (s == "gbc" || s == "game boy color") return 6;
    if (s == "nes" || s == "fc" || s == "famicom" || s == "nes/famicom") return 7;
    if (s == "pce" || s == "pc engine" || s == "turbografx-16" || s == "pc engine/turbografx-16") return 8;
    if (s == "sms" || s == "master system") return 11;
    if (s == "ps1" || s == "psx" || s == "playstation") return 12;
    if (s == "ngp" || s == "ngc" || s == "neo geo pocket") return 14;
    if (s == "gg" || s == "game gear") return 15;
    if (s == "gc" || s == "gamecube" || s == "nintendo gamecube") return 16;
    if (s == "nds" || s == "ds" || s == "nintendo ds") return 18;
    if (s == "wii" || s == "nintendo wii") return 19;
    if (s == "ps2" || s == "playstation 2") return 21;
    if (s == "dc" || s == "dreamcast") return 40;
    if (s == "psp" || s == "playstation portable") return 41;
    if (s == "ws" || s == "wsc" || s == "wonderswan") return 53;
    if (s == "3ds" || s == "nintendo 3ds") return 62;
    if (s == "dsi" || s == "nintendo dsi") return 78;

    return 0;
}

void RetroAchievementsClient::ensureWorkerStarted() {
    if (m_worker.joinable() || !m_state || m_state->stop.load()) return;
    auto st = m_state;
    st->done.store(false, std::memory_order_release);
    m_worker = std::thread([st]() {
        while (!st->stop.load()) {
            try {
                workerLoop(st);
                break;
            } catch (...) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        }
        {
            std::lock_guard<std::mutex> lk(st->mutex);
            st->done.store(true, std::memory_order_release);
        }
        st->doneCv.notify_all();
    });
}

void RetroAchievementsClient::initialize(const std::string& username, const std::string& apiKey) {
    if (!m_state) m_state = std::make_shared<State>();
    const bool hasCreds = !username.empty() && !apiKey.empty();
    {
        std::lock_guard<std::mutex> lk(m_state->mutex);
        m_state->user = username;
        m_state->apiKey = apiKey;
        m_state->profile = RaUserProfile{};
        m_state->profile.username = username;
        m_state->matchCache.clear();
        m_state->gameDetails.clear();
        m_state->gameDetailsOrder.clear();
        m_state->gameQueue.clear();
        m_state->gameInFlight.clear();
        m_state->gameFailedUntil.clear();
        m_state->gameFailCount.clear();
        m_state->totalPoints.store(0);
        m_state->stop.store(false);
        m_state->wantSummary.store(hasCreds);
        m_state->manualSummary.store(false);
        m_state->revision.fetch_add(1);
    }
    // Lazy-spawn RA worker only when credentials are configured (saves an idle OS thread) (M-03).
    if (hasCreds) {
        if (!m_worker.joinable()) {
            ensureWorkerStarted();
        } else {
            m_state->cv.notify_one();
        }
    }
}

void RetroAchievementsClient::requestStop() {
    if (!m_state) return;
    {
        std::lock_guard<std::mutex> lk(m_state->mutex);
        m_state->stop.store(true);
    }
    m_state->cv.notify_all();
}

void RetroAchievementsClient::shutdown() {
    requestStop();
    if (m_worker.joinable()) {
        auto st = m_state;
        bool finished = false;
        {
            std::unique_lock<std::mutex> lk(st->mutex);
            finished = st->doneCv.wait_for(lk, std::chrono::milliseconds(250),
                                           [&]() { return st->done.load(std::memory_order_acquire); });
        }
        if (finished) {
            m_worker.join();
        } else {
            abandonThread(m_worker);
            chrysalis::display::setLingeringNetworkThreads(true);
        }
        const uint64_t nextRev = st->revision.load() + 1;
        m_state = std::make_shared<State>();
        m_state->revision.store(nextRev);
    } else if (m_state) {
        std::lock_guard<std::mutex> lk(m_state->mutex);
        m_state->badgeQueue.clear();
        m_state->badgeRequested.clear();
        m_state->badgeFailedUntil.clear();
        m_state->readyBadges.clear();
        m_state->gameQueue.clear();
        m_state->gameInFlight.clear();
        m_state->gameFailedUntil.clear();
        m_state->gameFailCount.clear();
        m_state->gameDetails.clear();
        m_state->gameDetailsOrder.clear();
        m_state->matchCache.clear();
        m_state->profile = RaUserProfile{};
        m_state->totalPoints.store(0);
        m_state->revision.fetch_add(1);
    }
    m_badgeTex.clear();
}

void RetroAchievementsClient::refreshUserSummary() {
    if (!m_state) return;
    bool hasCreds = false;
    {
        std::lock_guard<std::mutex> lk(m_state->mutex);
        m_state->gameFailedUntil.clear();
        m_state->gameFailCount.clear();
        hasCreds = !m_state->user.empty() && !m_state->apiKey.empty();
        if (hasCreds) {
            m_state->manualSummary.store(true);
            m_state->wantSummary.store(true);
        }
    }
    if (hasCreds) {
        ensureWorkerStarted();
        m_state->cv.notify_one();
    }
}

bool RetroAchievementsClient::enqueueGameDetailsLocked(State& st, int gameId) {
    if (gameId <= 0) return false;
    if (st.gameDetails.find(gameId) != st.gameDetails.end()) return false;
    if (st.gameInFlight.find(gameId) != st.gameInFlight.end()) return false;
    if (auto fit = st.gameFailedUntil.find(gameId); fit != st.gameFailedUntil.end()) {
        if (steadyNowSec() < fit->second) return false;
        st.gameFailedUntil.erase(fit);
    }
    if (std::find(st.gameQueue.begin(), st.gameQueue.end(), gameId) != st.gameQueue.end()) return false;
    st.gameQueue.push_front(gameId);
    if (st.gameQueue.size() > 32) st.gameQueue.pop_back();
    return true;
}

void RetroAchievementsClient::requestGameDetails(int gameId) {
    if (gameId <= 0 || !m_state) return;
    bool wake = false;
    {
        std::lock_guard<std::mutex> lk(m_state->mutex);
        wake = enqueueGameDetailsLocked(*m_state, gameId);
    }
    if (wake) {
        ensureWorkerStarted();
        m_state->cv.notify_one();
    }
}

RaUserProfile RetroAchievementsClient::profileSnapshot() {
    if (!m_state) return {};
    std::lock_guard<std::mutex> lk(m_state->mutex);
    return m_state->profile;
}

RaGameProgress RetroAchievementsClient::getProgressForGame(const std::string& gameTitle,
                                                           const std::string& platform,
                                                           bool& outMatched,
                                                           const std::string& ticoSystem) {
    outMatched = false;
    if (gameTitle.empty() || !m_state) return {};

    // P1 FIX: Scope matching strictly to the entry's platform / ticoSystem ConsoleID!
    const int slugCid = !ticoSystem.empty() ? consoleIdForSystem(ticoSystem) : 0;
    const int platCid = consoleIdForSystem(platform);
    const int expectedCid = (slugCid != 0) ? slugCid : platCid;
    if (expectedCid < 0) {
        // Native Switch / Homebrew / Folder entries never belong to RetroAchievements
        return {};
    }
    const bool allowGbOrGbc = (slugCid == 0 && expectedCid == 4 && toLowerTrim(platform) == "game boy");

    auto matchesConsole = [&](const RaGameProgress& gp) -> bool {
        if (expectedCid == 0) return true; // Generic "Port / Retro" checked via exact title match below
        const int actualCid = (gp.consoleId > 0) ? gp.consoleId : consoleIdForSystem(gp.consoleName);
        if (actualCid <= 0) return false;
        if (allowGbOrGbc) return (actualCid == 4 || actualCid == 6);
        if (expectedCid == 18) return (actualCid == 18 || actualCid == 78); // NDS / DSi
        return actualCid == expectedCid;
    };

    bool wake = false;
    RaGameProgress result{};
    {
        std::lock_guard<std::mutex> lk(m_state->mutex);
        if (m_state->profile.recentGames.empty()) return {};

        // Key cache by platform + ticoSystem + title so GBA vs DS vs PS1 entries never collide!
        const std::string cacheKey = ticoSystem + "|" + platform + "|" + gameTitle;
        int idx = -1;
        auto cit = m_state->matchCache.find(cacheKey);
        if (cit != m_state->matchCache.end()) {
            idx = cit->second;
        } else {
            const std::string normQ = compactNorm(gameTitle);
            for (size_t i = 0; i < m_state->profile.recentGames.size(); ++i) {
                const auto& gp = m_state->profile.recentGames[i];
                if (!matchesConsole(gp)) continue;
                const bool titleOk = (expectedCid > 0)
                    ? strictNormMatch(normQ, gp.normTitle)
                    : (!normQ.empty() && normQ.size() >= 4 && normQ == gp.normTitle);
                if (titleOk) {
                    idx = static_cast<int>(i);
                    break;
                }
            }
            if (m_state->matchCache.size() > 512) m_state->matchCache.clear();
            m_state->matchCache[cacheKey] = idx;
        }

        if (idx < 0 || idx >= static_cast<int>(m_state->profile.recentGames.size()))
            return {};

        outMatched = true;
        const auto& summary = m_state->profile.recentGames[idx];
        const int matchedId = summary.gameId;
        if (matchedId <= 0) return {};

        auto it = m_state->gameDetails.find(matchedId);
        if (it != m_state->gameDetails.end())
            return it->second;

        wake = enqueueGameDetailsLocked(*m_state, matchedId);
        result = summary;
    }
    if (wake) {
        ensureWorkerStarted();
        m_state->cv.notify_one();
    }
    return result;
}

int RetroAchievementsClient::globalGameCount() {
    if (!m_state) return 0;
    std::lock_guard<std::mutex> lk(m_state->mutex);
    return static_cast<int>(m_state->profile.recentGames.size());
}

RaGameProgress RetroAchievementsClient::getGlobalGame(int index) {
    if (!m_state) return {};
    bool wake = false;
    RaGameProgress result{};
    {
        std::lock_guard<std::mutex> lk(m_state->mutex);
        if (index < 0 || index >= static_cast<int>(m_state->profile.recentGames.size()))
            return {};
        const auto& g = m_state->profile.recentGames[index];
        auto it = m_state->gameDetails.find(g.gameId);
        if (it != m_state->gameDetails.end())
            return it->second;
        wake = enqueueGameDetailsLocked(*m_state, g.gameId);
        result = g;
    }
    if (wake) {
        ensureWorkerStarted();
        m_state->cv.notify_one();
    }
    return result;
}

const nxui::Texture* RetroAchievementsClient::getBadgeTexture(const std::string& badgeName, bool unlocked) {
    if (badgeName.empty() || !m_state) return nullptr;
    const std::string key = badgeName + (unlocked ? "" : "_lock");
    auto it = m_badgeTex.find(key);
    if (it != m_badgeTex.end()) {
        it->second.lastUsed = ++m_badgeTick;
        return (it->second.tex && it->second.tex->valid()) ? it->second.tex.get() : nullptr;
    }

    bool wake = false;
    {
        std::lock_guard<std::mutex> lk(m_state->mutex);
        const int64_t nowSec = steadyNowSec();
        if (auto fit = m_state->badgeFailedUntil.find(key); fit != m_state->badgeFailedUntil.end()) {
            if (nowSec < fit->second) return nullptr;
            m_state->badgeFailedUntil.erase(fit);
        }
        if (m_state->badgeRequested.find(key) == m_state->badgeRequested.end() && m_state->badgeQueue.size() < 48) {
            m_state->badgeRequested[key] = true;
            m_state->badgeQueue.push_back({badgeName, unlocked});
            wake = true;
        }
    }
    if (wake) {
        ensureWorkerStarted();
        m_state->cv.notify_one();
    }
    return nullptr;
}

void RetroAchievementsClient::pumpUploads(nxui::GpuDevice& gpu, nxui::Renderer& ren, int maxPerFrame) {
    if (!m_state) return;
    constexpr size_t kMaxBadges = 40;
    for (int i = 0; i < maxPerFrame; ++i) {
        ReadyBadge rb;
        {
            std::lock_guard<std::mutex> lk(m_state->mutex);
            if (m_state->readyBadges.empty()) break;
            rb = std::move(m_state->readyBadges.front());
            m_state->readyBadges.pop_front();
        }
        auto tex = std::make_unique<nxui::Texture>();
        if (tex->loadFromPixels(gpu, ren, rb.img.rgba.data(), rb.img.width, rb.img.height)) {
            while (m_badgeTex.size() >= kMaxBadges) {
                auto victim = std::min_element(m_badgeTex.begin(), m_badgeTex.end(),
                    [](const auto& a, const auto& b) { return a.second.lastUsed < b.second.lastUsed; });
                if (victim == m_badgeTex.end()) break;
                {
                    std::lock_guard<std::mutex> lk(m_state->mutex);
                    m_state->badgeRequested.erase(victim->first);
                }
                m_badgeTex.erase(victim);
            }
            m_badgeTex[rb.cacheKey] = CachedBadge{std::move(tex), ++m_badgeTick};
        } else {
            // Back off 30s on VRAM upload failure to prevent 60 FPS decode/download storms (M-04).
            std::lock_guard<std::mutex> lk(m_state->mutex);
            m_state->badgeRequested.erase(rb.cacheKey);
            m_state->badgeFailedUntil[rb.cacheKey] = steadyNowSec() + 30;
        }
    }
}

std::string RetroAchievementsClient::httpGet(void* curlHandle, const std::shared_ptr<State>& st,
                                             const std::string& url) {
    if (!curlHandle || !st || st->stop.load()) return {};
    CURL* curl = static_cast<CURL*>(curlHandle);
    curl_easy_reset(curl);

    std::string response;
    RaStrSink sink{&response, &st->stop};
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, raWriteStr);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &sink);
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L); // never redirect RA API key query params
#if LIBCURL_VERSION_NUM >= 0x075500
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "https");
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "https");
#else
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS, CURLPROTO_HTTPS);
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, CURLPROTO_HTTPS);
#endif
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_MAXFILESIZE_LARGE, static_cast<curl_off_t>(kMaxRaJsonBytes));
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "ChrysalisNX/1.0");
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, const_cast<std::atomic<bool>*>(&st->stop));
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
        +[](void* p, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
            return (p && static_cast<const std::atomic<bool>*>(p)->load(std::memory_order_relaxed)) ? 1 : 0;
        });
    CURLcode res = switchu::tls::perform(
        curl, url, switchu::tls::kHomeCerts, [&]() { response.clear(); },
        [&]() { return st->stop.load(std::memory_order_relaxed); });
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    if (res != CURLE_OK || code < 200 || code >= 300) return {};
    return response;
}

bool RetroAchievementsClient::downloadBadge(void* curlHandle, const std::shared_ptr<State>& st,
                                            const std::string& badgeName, bool unlocked, img::DecodedImage& out) {
    if (!curlHandle || !st || st->stop.load() || badgeName.empty()) return false;
    std::string safeName;
    safeName.reserve(badgeName.size());
    for (unsigned char c : badgeName) {
        if (std::isalnum(c) || c == '_' || c == '-') safeName.push_back(static_cast<char>(c));
    }
    if (safeName.empty()) return false;
    const std::string fname = safeName + (unlocked ? ".png" : "_lock.png");
    const std::string cachePath = std::string(Config::kRaCacheDir) + "/badges/" + fname;

    std::error_code ec;
    if (fs::is_regular_file(cachePath, ec) && !ec && fs::file_size(cachePath, ec) > 64 && !ec) {
        out = img::decodeFile(cachePath, 96);
        if (out.valid()) return true;
    }

    const std::string url = "https://media.retroachievements.org/Badge/" + fname;
    CURL* curl = static_cast<CURL*>(curlHandle);
    curl_easy_reset(curl);

    std::vector<uint8_t> bytes;
    RaVecSink sink{&bytes, &st->stop};
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, raWriteVec);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &sink);
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 3L);
#if LIBCURL_VERSION_NUM >= 0x075500
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "https");
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "https");
#else
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS, CURLPROTO_HTTPS);
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, CURLPROTO_HTTPS);
#endif
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 6L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 12L);
    curl_easy_setopt(curl, CURLOPT_MAXFILESIZE_LARGE, static_cast<curl_off_t>(kMaxRaBadgeBytes));
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "ChrysalisNX/1.0");
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, const_cast<std::atomic<bool>*>(&st->stop));
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
        +[](void* p, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
            return (p && static_cast<const std::atomic<bool>*>(p)->load(std::memory_order_relaxed)) ? 1 : 0;
        });
    CURLcode res = switchu::tls::perform(
        curl, url, switchu::tls::kHomeCerts, [&]() { bytes.clear(); },
        [&]() { return st->stop.load(std::memory_order_relaxed); });
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);

    if (res != CURLE_OK || code != 200 || bytes.size() < 64) return false;

    fs::create_directories(fs::path(cachePath).parent_path(), ec);
    const std::string tmpPath = cachePath + ".tmp";
    std::ofstream f(tmpPath, std::ios::binary | std::ios::trunc);
    if (f.is_open()) {
        f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        f.close();
        if (f.good()) {
            fs::remove(cachePath, ec);
            ec.clear();
            fs::rename(tmpPath, cachePath, ec);
        } else {
            fs::remove(tmpPath, ec);
        }
    }
    out = img::decodeMemory(bytes.data(), bytes.size(), 96);
    return out.valid();
}

void RetroAchievementsClient::workerLoop(std::shared_ptr<State> st) {
    moveToWorkerCores();

    // Reuse one worker-owned CURL* handle across all RA requests (C-05).
    CURL* curl = curl_easy_init();
    struct CurlGuard {
        CURL* c;
        ~CurlGuard() { if (c) curl_easy_cleanup(c); }
    } curlGuard{curl};

    int summaryRetries = 0;
    std::chrono::steady_clock::time_point nextSummaryRetry{};
    bool pendingAutoRetry = false;
    while (!st->stop.load()) {
        bool requestedSummary = false;
        bool bypassCache = false;
        {
            std::lock_guard<std::mutex> lk(st->mutex);
            requestedSummary = st->wantSummary.exchange(false);
            if (requestedSummary) {
                bypassCache = st->manualSummary.exchange(false);
            }
        }
        const bool doSummary = requestedSummary || pendingAutoRetry;
        pendingAutoRetry = false;
        if (doSummary) {
            if (requestedSummary) {
                summaryRetries = 0;
                nextSummaryRetry = {};
            }
            std::string user, key;
            {
                std::lock_guard<std::mutex> lk(st->mutex);
                user = st->user;
                key = st->apiKey;
            }
            if (!user.empty() && !key.empty()) {
                // Disk TTL cache (30 min): load immediately for instant HOME display and skip redundant boot calls (M-03).
                if (!bypassCache && summaryRetries == 0) {
                    RaUserProfile cachedProf;
                    uint64_t savedUtc = 0;
                    if (loadSummaryCacheFromDisk(user, cachedProf, savedUtc)) {
                        for (auto& gp : cachedProf.recentGames) {
                            if (gp.normTitle.empty()) gp.normTitle = compactNorm(gp.title);
                        }
                        const uint64_t nowUtc = chrysalis::clock::nowUtcSec();
                        const bool fresh = (nowUtc > 0 && savedUtc > 0 && nowUtc >= savedUtc &&
                                            (nowUtc - savedUtc) < kRaSummaryCacheTtlSec);
                        {
                            std::lock_guard<std::mutex> lk(st->mutex);
                            st->totalPoints.store(cachedProf.totalPoints > 0
                                                      ? cachedProf.totalPoints
                                                      : cachedProf.totalSoftcorePoints);
                            st->profile = std::move(cachedProf);
                            st->matchCache.clear();
                            st->revision.fetch_add(1);
                        }
                        if (fresh) {
                            summaryRetries = 0;
                            nextSummaryRetry = {};
                            continue;
                        }
                    }
                }

                // Skip automatic boot/retry network requests when offline (M-03).
                if (!bypassCache && !isNetworkConnected()) {
                    summaryRetries = 0;
                    nextSummaryRetry = {};
                    continue;
                }

                st->fetching.store(true);
                RaUserProfile prof;
                prof.username = user;
                std::set<int> seenIds;

                const std::string escUser = raUrlEscape(curl, user);
                const std::string escKey  = raUrlEscape(curl, key);

                // 1. User summary (points, rank, recent 12 games)
                if (!escUser.empty() && !escKey.empty()) {
                    const std::string sumUrl =
                        "https://retroachievements.org/API/API_GetUserSummary.php?z=" + escUser +
                        "&y=" + escKey + "&u=" + escUser + "&g=12&a=12";
                    const std::string sumBody = httpGet(curl, st, sumUrl);
                    if (!sumBody.empty()) {
                        try {
                            auto j = nlohmann::json::parse(sumBody);
                            prof.totalPoints = parseIntField(j, "TotalPoints");
                            prof.totalSoftcorePoints = parseIntField(j, "TotalSoftcorePoints");
                            prof.rank = parseIntField(j, "Rank");
                            prof.loaded = true;

                            if (j.contains("RecentlyPlayed") && j["RecentlyPlayed"].is_array()) {
                                for (const auto& g : j["RecentlyPlayed"]) {
                                    RaGameProgress gp;
                                    gp.gameId = parseIntField(g, "GameID");
                                    gp.consoleId = parseIntField(g, "ConsoleID");
                                    gp.title = parseStrField(g, "Title");
                                    gp.normTitle = compactNorm(gp.title);
                                    gp.consoleName = parseStrField(g, "ConsoleName");
                                    if (gp.consoleId <= 0) gp.consoleId = consoleIdForSystem(gp.consoleName);
                                    if (j.contains("Awarded") && j["Awarded"].is_object()) {
                                        std::string gidStr = std::to_string(gp.gameId);
                                        if (j["Awarded"].contains(gidStr)) {
                                            const auto& aw = j["Awarded"][gidStr];
                                            gp.numTotal = parseIntField(aw, "NumPossibleAchievements");
                                            gp.numUnlocked = std::max(
                                                parseIntField(aw, "NumAchieved"),
                                                parseIntField(aw, "NumAchievedHardcore"));
                                        }
                                    }
                                    if (gp.gameId > 0 && seenIds.insert(gp.gameId).second)
                                        prof.recentGames.push_back(std::move(gp));
                                }
                            }
                        } catch (...) {}
                    }

                    // 2. Full user completion history (up to 500 played RA games for accurate per-game matching!)
                    if (!st->stop.load()) {
                        const std::string compUrl =
                            "https://retroachievements.org/API/API_GetUserCompletionProgress.php?z=" + escUser +
                            "&y=" + escKey + "&u=" + escUser + "&c=500";
                        const std::string compBody = httpGet(curl, st, compUrl);
                        if (!compBody.empty()) {
                            try {
                                auto j = nlohmann::json::parse(compBody);
                                if (j.contains("Results") && j["Results"].is_array()) {
                                    for (const auto& g : j["Results"]) {
                                        int gid = parseIntField(g, "GameID");
                                        if (gid <= 0 || !seenIds.insert(gid).second) continue;
                                        RaGameProgress gp;
                                        gp.gameId = gid;
                                        gp.consoleId = parseIntField(g, "ConsoleID");
                                        gp.title = parseStrField(g, "Title");
                                        gp.normTitle = compactNorm(gp.title);
                                        gp.consoleName = parseStrField(g, "ConsoleName");
                                        if (gp.consoleId <= 0) gp.consoleId = consoleIdForSystem(gp.consoleName);
                                        gp.numTotal = parseIntField(g, "MaxPossible");
                                        gp.numUnlocked = std::max(
                                            parseIntField(g, "NumAwarded"),
                                            parseIntField(g, "NumAwardedHardcore"));
                                        prof.recentGames.push_back(std::move(gp));
                                    }
                                    prof.loaded = true;
                                }
                            } catch (...) {}
                        }
                    }
                }

                if (prof.loaded) {
                    summaryRetries = 0;
                    nextSummaryRetry = {};
                    if (!st->stop.load()) saveSummaryCacheToDisk(prof);
                    std::lock_guard<std::mutex> lk(st->mutex);
                    st->totalPoints.store(prof.totalPoints > 0 ? prof.totalPoints : prof.totalSoftcorePoints);
                    st->profile = std::move(prof);
                    st->matchCache.clear();
                    st->revision.fetch_add(1);
                } else if (!st->stop.load() && summaryRetries < 2 && isNetworkConnected()) {
                    // Only retry transient failures when online (capped backoff: 15s, 45s) (M-03).
                    ++summaryRetries;
                    const int backoffSec = (summaryRetries == 1) ? 15 : 45;
                    nextSummaryRetry = std::chrono::steady_clock::now() + std::chrono::seconds(backoffSec);
                } else {
                    nextSummaryRetry = {};
                }
                st->fetching.store(false);
            } else {
                summaryRetries = 0;
                nextSummaryRetry = {};
            }
            continue;
        }

        int gameId = 0;
        {
            std::lock_guard<std::mutex> lk(st->mutex);
            if (!st->gameQueue.empty()) {
                gameId = st->gameQueue.front();
                st->gameQueue.pop_front();
                st->gameInFlight.insert(gameId);
            }
        }
        if (gameId > 0) {
            std::string user, key;
            {
                std::lock_guard<std::mutex> lk(st->mutex);
                user = st->user;
                key = st->apiKey;
            }
            bool fetchSucceeded = false;
            if (!user.empty() && !key.empty()) {
                const std::string escUser = raUrlEscape(curl, user);
                const std::string escKey  = raUrlEscape(curl, key);
                if (!escUser.empty() && !escKey.empty()) {
                    st->fetching.store(true);
                    const std::string url =
                        "https://retroachievements.org/API/API_GetGameInfoAndUserProgress.php?z=" + escUser +
                        "&y=" + escKey + "&u=" + escUser + "&g=" + std::to_string(gameId);
                    const std::string body = httpGet(curl, st, url);
                    if (!body.empty()) {
                        try {
                            auto j = nlohmann::json::parse(body);
                            RaGameProgress gp;
                            gp.gameId = gameId;
                            gp.consoleId = parseIntField(j, "ConsoleID");
                            gp.title = parseStrField(j, "Title");
                            gp.normTitle = compactNorm(gp.title);
                            gp.consoleName = parseStrField(j, "ConsoleName");
                            if (gp.consoleId <= 0) gp.consoleId = consoleIdForSystem(gp.consoleName);

                            if (j.contains("Achievements") && j["Achievements"].is_object()) {
                                for (const auto& item : j["Achievements"].items()) {
                                    const auto& a = item.value();
                                    RaAchievement ach;
                                    ach.id = parseIntField(a, "ID");
                                    ach.title = parseStrField(a, "Title");
                                    ach.description = parseStrField(a, "Description");
                                    ach.badgeName = parseStrField(a, "BadgeName");
                                    ach.points = parseIntField(a, "Points");
                                    ach.hardcore = a.contains("DateEarnedHardcore") && a["DateEarnedHardcore"].is_string() &&
                                                   !a["DateEarnedHardcore"].get<std::string>().empty();
                                    ach.unlocked = ach.hardcore ||
                                                   (a.contains("DateEarned") && a["DateEarned"].is_string() &&
                                                    !a["DateEarned"].get<std::string>().empty());
                                    gp.pointsTotal += ach.points;
                                    if (ach.unlocked) {
                                        ++gp.numUnlocked;
                                        gp.pointsEarned += ach.points;
                                    }
                                    gp.achievements.push_back(std::move(ach));
                                }
                                gp.numTotal = static_cast<int>(gp.achievements.size());
                                std::stable_sort(gp.achievements.begin(), gp.achievements.end(),
                                    [](const RaAchievement& x, const RaAchievement& y) {
                                        return x.unlocked > y.unlocked;
                                    });
                            }

                            std::lock_guard<std::mutex> lk(st->mutex);
                            if (st->gameDetails.find(gameId) == st->gameDetails.end()) {
                                while (st->gameDetailsOrder.size() >= 8) {
                                    int evictId = st->gameDetailsOrder.front();
                                    st->gameDetailsOrder.pop_front();
                                    st->gameDetails.erase(evictId);
                                }
                                st->gameDetailsOrder.push_back(gameId);
                            }
                            st->gameDetails[gameId] = std::move(gp);
                            st->gameFailedUntil.erase(gameId);
                            st->gameFailCount.erase(gameId);
                            st->gameInFlight.erase(gameId);
                            st->revision.fetch_add(1);
                            fetchSucceeded = true;
                        } catch (...) {}
                    }
                    st->fetching.store(false);
                }
            }
            if (!fetchSucceeded) {
                // P1 FIX: Record exponential backoff cooldown (60s -> 180s -> 300s) so failed lookups
                // never hammer the RetroAchievements API on every focus change!
                const int64_t nowSec = steadyNowSec();
                std::lock_guard<std::mutex> lk(st->mutex);
                st->gameInFlight.erase(gameId);
                if (!st->stop.load()) {
                    const int fails = ++st->gameFailCount[gameId];
                    const int64_t cooldownSec = (fails <= 1) ? 60 : (fails == 2 ? 180 : 300);
                    st->gameFailedUntil[gameId] = nowSec + cooldownSec;
                }
            }
            continue;
        }

        std::pair<std::string, bool> badgeJob;
        bool hasBadge = false;
        {
            std::lock_guard<std::mutex> lk(st->mutex);
            if (!st->badgeQueue.empty()) {
                badgeJob = st->badgeQueue.front();
                st->badgeQueue.pop_front();
                hasBadge = true;
            }
        }
        if (hasBadge) {
            const std::string key = badgeJob.first + (badgeJob.second ? "" : "_lock");
            img::DecodedImage img;
            if (downloadBadge(curl, st, badgeJob.first, badgeJob.second, img)) {
                std::lock_guard<std::mutex> lk(st->mutex);
                st->readyBadges.push_back({key, std::move(img)});
            } else {
                const int64_t nowSec = steadyNowSec();
                std::lock_guard<std::mutex> lk(st->mutex);
                st->badgeRequested.erase(key);
                st->badgeFailedUntil[key] = nowSec + 60;
            }
            continue;
        }

        {
            std::unique_lock<std::mutex> lk(st->mutex);
            auto wakePred = [&]() {
                return st->stop.load() || st->wantSummary.load() || !st->gameQueue.empty() || !st->badgeQueue.empty();
            };
            if (nextSummaryRetry != std::chrono::steady_clock::time_point{}) {
                if (!st->cv.wait_until(lk, nextSummaryRetry, wakePred)) {
                    nextSummaryRetry = {};
                    pendingAutoRetry = true;
                }
            } else {
                st->cv.wait(lk, wakePred);
            }
        }
    }
}

} // namespace chrysalis
