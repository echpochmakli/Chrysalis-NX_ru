#include "services/RetroAchievementsClient.hpp"
#include "core/WorkerAffinity.hpp"
#include "core/Config.hpp"
#include "switchu/tls_roots.hpp"
#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <set>

namespace fs = std::filesystem;

namespace chrysalis {

namespace {
size_t raWriteStr(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* s = static_cast<std::string*>(userdata);
    s->append(static_cast<const char*>(ptr), size * nmemb);
    return size * nmemb;
}

size_t raWriteVec(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* v = static_cast<std::vector<uint8_t>*>(userdata);
    auto* b = static_cast<const uint8_t*>(ptr);
    v->insert(v->end(), b, b + size * nmemb);
    return size * nmemb;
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

void RetroAchievementsClient::initialize(const std::string& username, const std::string& apiKey) {
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_user = username;
        m_apiKey = apiKey;
        m_profile = RaUserProfile{};
        m_profile.username = username;
        m_matchCache.clear();
        m_gameDetails.clear();
        m_gameDetailsOrder.clear();
        m_gameQueue.clear();
        m_gameInFlight.clear();
        m_gameFailedUntil.clear();
        m_gameFailCount.clear();
        m_totalPoints.store(0);
        m_revision.fetch_add(1);
    }
    m_stop.store(false);
    m_wantSummary.store(!username.empty() && !apiKey.empty());
    if (!m_worker.joinable()) {
        m_worker = std::thread([this]() {
            while (!m_stop.load()) {
                try {
                    workerLoop();
                    break;
                } catch (...) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                }
            }
        });
    } else {
        m_cv.notify_one();
    }
}

void RetroAchievementsClient::requestStop() {
    m_stop.store(true);
    m_cv.notify_all();
}

void RetroAchievementsClient::shutdown() {
    requestStop();
    if (m_worker.joinable()) m_worker.join();
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_badgeQueue.clear();
        m_badgeRequested.clear();
        m_badgeFailedUntil.clear();
        m_readyBadges.clear();
        m_gameQueue.clear();
        m_gameInFlight.clear();
        m_gameFailedUntil.clear();
        m_gameFailCount.clear();
        m_gameDetails.clear();
        m_gameDetailsOrder.clear();
        m_matchCache.clear();
        m_profile = RaUserProfile{};
        m_totalPoints.store(0);
        m_revision.fetch_add(1);
    }
    m_badgeTex.clear();
}

void RetroAchievementsClient::refreshUserSummary() {
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_gameFailedUntil.clear();
        m_gameFailCount.clear();
    }
    m_wantSummary.store(true);
    m_cv.notify_one();
}

bool RetroAchievementsClient::enqueueGameDetailsLocked(int gameId) {
    if (gameId <= 0) return false;
    if (m_gameDetails.find(gameId) != m_gameDetails.end()) return false;
    if (m_gameInFlight.find(gameId) != m_gameInFlight.end()) return false;
    if (auto fit = m_gameFailedUntil.find(gameId); fit != m_gameFailedUntil.end()) {
        if (steadyNowSec() < fit->second) return false;
        m_gameFailedUntil.erase(fit);
    }
    if (std::find(m_gameQueue.begin(), m_gameQueue.end(), gameId) != m_gameQueue.end()) return false;
    m_gameQueue.push_front(gameId);
    if (m_gameQueue.size() > 32) m_gameQueue.pop_back();
    return true;
}

void RetroAchievementsClient::requestGameDetails(int gameId) {
    if (gameId <= 0) return;
    bool wake = false;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        wake = enqueueGameDetailsLocked(gameId);
    }
    if (wake) m_cv.notify_one();
}

RaUserProfile RetroAchievementsClient::profileSnapshot() {
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_profile;
}

RaGameProgress RetroAchievementsClient::getProgressForGame(const std::string& gameTitle,
                                                           const std::string& platform,
                                                           bool& outMatched,
                                                           const std::string& ticoSystem) {
    outMatched = false;
    if (gameTitle.empty()) return {};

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

    std::lock_guard<std::mutex> lk(m_mutex);
    if (m_profile.recentGames.empty()) return {};

    // Key cache by platform + ticoSystem + title so GBA vs DS vs PS1 entries never collide!
    const std::string cacheKey = ticoSystem + "|" + platform + "|" + gameTitle;
    int idx = -1;
    auto cit = m_matchCache.find(cacheKey);
    if (cit != m_matchCache.end()) {
        idx = cit->second;
    } else {
        const std::string normQ = compactNorm(gameTitle);
        for (size_t i = 0; i < m_profile.recentGames.size(); ++i) {
            const auto& gp = m_profile.recentGames[i];
            if (!matchesConsole(gp)) continue;
            const bool titleOk = (expectedCid > 0)
                ? strictNormMatch(normQ, gp.normTitle)
                : (!normQ.empty() && normQ.size() >= 4 && normQ == gp.normTitle);
            if (titleOk) {
                idx = static_cast<int>(i);
                break;
            }
        }
        if (m_matchCache.size() > 512) m_matchCache.clear();
        m_matchCache[cacheKey] = idx;
    }

    if (idx < 0 || idx >= static_cast<int>(m_profile.recentGames.size()))
        return {};

    outMatched = true;
    const auto& summary = m_profile.recentGames[idx];
    const int matchedId = summary.gameId;
    if (matchedId <= 0) return {};

    auto it = m_gameDetails.find(matchedId);
    if (it != m_gameDetails.end())
        return it->second;

    if (enqueueGameDetailsLocked(matchedId)) {
        m_cv.notify_one();
    }
    return summary;
}

int RetroAchievementsClient::globalGameCount() {
    std::lock_guard<std::mutex> lk(m_mutex);
    return static_cast<int>(m_profile.recentGames.size());
}

RaGameProgress RetroAchievementsClient::getGlobalGame(int index) {
    std::lock_guard<std::mutex> lk(m_mutex);
    if (index < 0 || index >= static_cast<int>(m_profile.recentGames.size()))
        return {};
    const auto& g = m_profile.recentGames[index];
    auto it = m_gameDetails.find(g.gameId);
    if (it != m_gameDetails.end())
        return it->second;
    if (enqueueGameDetailsLocked(g.gameId)) {
        m_cv.notify_one();
    }
    return g;
}

const nxui::Texture* RetroAchievementsClient::getBadgeTexture(const std::string& badgeName, bool unlocked) {
    if (badgeName.empty()) return nullptr;
    const std::string key = badgeName + (unlocked ? "" : "_lock");
    auto it = m_badgeTex.find(key);
    if (it != m_badgeTex.end()) {
        it->second.lastUsed = ++m_badgeTick;
        return (it->second.tex && it->second.tex->valid()) ? it->second.tex.get() : nullptr;
    }

    std::lock_guard<std::mutex> lk(m_mutex);
    const int64_t nowSec = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    if (auto fit = m_badgeFailedUntil.find(key); fit != m_badgeFailedUntil.end()) {
        if (nowSec < fit->second) return nullptr;
        m_badgeFailedUntil.erase(fit);
    }
    if (m_badgeRequested.find(key) == m_badgeRequested.end() && m_badgeQueue.size() < 48) {
        m_badgeRequested[key] = true;
        m_badgeQueue.push_back({badgeName, unlocked});
        m_cv.notify_one();
    }
    return nullptr;
}

void RetroAchievementsClient::pumpUploads(nxui::GpuDevice& gpu, nxui::Renderer& ren, int maxPerFrame) {
    constexpr size_t kMaxBadges = 40;
    for (int i = 0; i < maxPerFrame; ++i) {
        ReadyBadge rb;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            if (m_readyBadges.empty()) break;
            rb = std::move(m_readyBadges.front());
            m_readyBadges.pop_front();
        }
        auto tex = std::make_unique<nxui::Texture>();
        if (tex->loadFromPixels(gpu, ren, rb.img.rgba.data(), rb.img.width, rb.img.height)) {
            while (m_badgeTex.size() >= kMaxBadges) {
                auto victim = std::min_element(m_badgeTex.begin(), m_badgeTex.end(),
                    [](const auto& a, const auto& b) { return a.second.lastUsed < b.second.lastUsed; });
                if (victim == m_badgeTex.end()) break;
                {
                    std::lock_guard<std::mutex> lk(m_mutex);
                    m_badgeRequested.erase(victim->first);
                }
                m_badgeTex.erase(victim);
            }
            m_badgeTex[rb.cacheKey] = CachedBadge{std::move(tex), ++m_badgeTick};
        } else {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_badgeRequested.erase(rb.cacheKey);
        }
    }
}

std::string RetroAchievementsClient::httpGet(const std::string& url) const {
    if (m_stop.load()) return {};
    CURL* curl = curl_easy_init();
    if (!curl) return {};
    std::string response;
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, raWriteStr);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_MAXFILESIZE_LARGE, static_cast<curl_off_t>(4 * 1024 * 1024));
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "ChrysalisNX/1.0");
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, const_cast<std::atomic<bool>*>(&m_stop));
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
        +[](void* p, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
            return (p && static_cast<const std::atomic<bool>*>(p)->load(std::memory_order_relaxed)) ? 1 : 0;
        });
    CURLcode res = switchu::tls::perform(
        curl, url, switchu::tls::kHomeCerts, [&]() { response.clear(); },
        [this]() { return m_stop.load(std::memory_order_relaxed); });
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(curl);
    if (res != CURLE_OK || code < 200 || code >= 300) return {};
    return response;
}

bool RetroAchievementsClient::downloadBadge(const std::string& badgeName, bool unlocked, img::DecodedImage& out) {
    if (m_stop.load() || badgeName.empty()) return false;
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
    CURL* curl = curl_easy_init();
    if (!curl) return false;
    std::vector<uint8_t> bytes;
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, raWriteVec);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &bytes);
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 6L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 12L);
    curl_easy_setopt(curl, CURLOPT_MAXFILESIZE_LARGE, static_cast<curl_off_t>(1024 * 1024));
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "ChrysalisNX/1.0");
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, const_cast<std::atomic<bool>*>(&m_stop));
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
        +[](void* p, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
            return (p && static_cast<const std::atomic<bool>*>(p)->load(std::memory_order_relaxed)) ? 1 : 0;
        });
    CURLcode res = switchu::tls::perform(
        curl, url, switchu::tls::kHomeCerts, [&]() { bytes.clear(); },
        [this]() { return m_stop.load(std::memory_order_relaxed); });
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(curl);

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

void RetroAchievementsClient::workerLoop() {
    moveToWorkerCores();
    int summaryRetries = 0;
    std::chrono::steady_clock::time_point nextSummaryRetry{};
    bool pendingAutoRetry = false;
    while (!m_stop.load()) {
        const bool manualSummary = m_wantSummary.exchange(false);
        const bool doSummary = manualSummary || pendingAutoRetry;
        pendingAutoRetry = false;
        if (doSummary) {
            if (manualSummary) {
                summaryRetries = 0;
                nextSummaryRetry = {};
            }
            std::string user, key;
            {
                std::lock_guard<std::mutex> lk(m_mutex);
                user = m_user;
                key = m_apiKey;
            }
            if (!user.empty() && !key.empty()) {
                m_fetching.store(true);
                RaUserProfile prof;
                prof.username = user;
                std::set<int> seenIds;

                // 1. User summary (points, rank, recent 12 games)
                const std::string sumUrl =
                    "https://retroachievements.org/API/API_GetUserSummary.php?z=" + user +
                    "&y=" + key + "&u=" + user + "&g=12&a=12";
                const std::string sumBody = httpGet(sumUrl);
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
                if (!m_stop.load()) {
                    const std::string compUrl =
                        "https://retroachievements.org/API/API_GetUserCompletionProgress.php?z=" + user +
                        "&y=" + key + "&u=" + user + "&c=500";
                    const std::string compBody = httpGet(compUrl);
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

                if (prof.loaded) {
                    summaryRetries = 0;
                    nextSummaryRetry = {};
                    std::lock_guard<std::mutex> lk(m_mutex);
                    m_totalPoints.store(prof.totalPoints > 0 ? prof.totalPoints : prof.totalSoftcorePoints);
                    m_profile = std::move(prof);
                    m_matchCache.clear();
                    m_revision.fetch_add(1);
                } else if (!m_stop.load() && summaryRetries < 4) {
                    // Cold-boot Wi-Fi race recovery: retry after 5s, 10s, 15s, 20s
                    ++summaryRetries;
                    nextSummaryRetry = std::chrono::steady_clock::now() + std::chrono::seconds(5 * summaryRetries);
                } else {
                    nextSummaryRetry = {};
                }
                m_fetching.store(false);
            } else {
                summaryRetries = 0;
                nextSummaryRetry = {};
            }
            continue;
        }

        int gameId = 0;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            if (!m_gameQueue.empty()) {
                gameId = m_gameQueue.front();
                m_gameQueue.pop_front();
                m_gameInFlight.insert(gameId);
            }
        }
        if (gameId > 0) {
            std::string user, key;
            {
                std::lock_guard<std::mutex> lk(m_mutex);
                user = m_user;
                key = m_apiKey;
            }
            bool fetchSucceeded = false;
            if (!user.empty() && !key.empty()) {
                m_fetching.store(true);
                const std::string url =
                    "https://retroachievements.org/API/API_GetGameInfoAndUserProgress.php?z=" + user +
                    "&y=" + key + "&u=" + user + "&g=" + std::to_string(gameId);
                const std::string body = httpGet(url);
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
                            for (auto& [aid, a] : j["Achievements"].items()) {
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

                        std::lock_guard<std::mutex> lk(m_mutex);
                        if (m_gameDetails.find(gameId) == m_gameDetails.end()) {
                            while (m_gameDetailsOrder.size() >= 8) {
                                int evictId = m_gameDetailsOrder.front();
                                m_gameDetailsOrder.pop_front();
                                m_gameDetails.erase(evictId);
                            }
                            m_gameDetailsOrder.push_back(gameId);
                        }
                        m_gameDetails[gameId] = std::move(gp);
                        m_gameFailedUntil.erase(gameId);
                        m_gameFailCount.erase(gameId);
                        m_gameInFlight.erase(gameId);
                        m_revision.fetch_add(1);
                        fetchSucceeded = true;
                    } catch (...) {}
                }
                m_fetching.store(false);
            }
            if (!fetchSucceeded) {
                // P1 FIX: Record exponential backoff cooldown (60s -> 180s -> 300s) so failed lookups
                // never hammer the RetroAchievements API on every focus change!
                const int64_t nowSec = steadyNowSec();
                std::lock_guard<std::mutex> lk(m_mutex);
                m_gameInFlight.erase(gameId);
                if (!m_stop.load()) {
                    const int fails = ++m_gameFailCount[gameId];
                    const int64_t cooldownSec = (fails <= 1) ? 60 : (fails == 2 ? 180 : 300);
                    m_gameFailedUntil[gameId] = nowSec + cooldownSec;
                }
            }
            continue;
        }

        std::pair<std::string, bool> badgeJob;
        bool hasBadge = false;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            if (!m_badgeQueue.empty()) {
                badgeJob = m_badgeQueue.front();
                m_badgeQueue.pop_front();
                hasBadge = true;
            }
        }
        if (hasBadge) {
            const std::string key = badgeJob.first + (badgeJob.second ? "" : "_lock");
            img::DecodedImage img;
            if (downloadBadge(badgeJob.first, badgeJob.second, img)) {
                std::lock_guard<std::mutex> lk(m_mutex);
                m_readyBadges.push_back({key, std::move(img)});
            } else {
                const int64_t nowSec = std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
                std::lock_guard<std::mutex> lk(m_mutex);
                m_badgeRequested.erase(key);
                m_badgeFailedUntil[key] = nowSec + 60;
            }
            continue;
        }

        {
            std::unique_lock<std::mutex> lk(m_mutex);
            auto wakePred = [this]() {
                return m_stop.load() || m_wantSummary.load() || !m_gameQueue.empty() || !m_badgeQueue.empty();
            };
            if (nextSummaryRetry != std::chrono::steady_clock::time_point{}) {
                if (!m_cv.wait_until(lk, nextSummaryRetry, wakePred)) {
                    nextSummaryRetry = {};
                    pendingAutoRetry = true;
                }
            } else {
                m_cv.wait(lk, wakePred);
            }
        }
    }
}

} // namespace chrysalis
