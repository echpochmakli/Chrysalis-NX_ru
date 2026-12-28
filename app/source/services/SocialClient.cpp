#include "services/SocialClient.hpp"
#include "core/WorkerAffinity.hpp"
#include "switchu/tls_roots.hpp"
#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <chrono>

namespace chrysalis {

namespace {
constexpr size_t kMaxSocStrBytes = 3u * 1024u * 1024u;
constexpr size_t kMaxSocVecBytes = 4u * 1024u * 1024u;

size_t socWriteStr(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* s = static_cast<std::string*>(userdata);
    const size_t n = size * nmemb;
    if (s->size() + n > kMaxSocStrBytes) return 0;
    s->append(static_cast<const char*>(ptr), n);
    return n;
}

size_t socWriteVec(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* v = static_cast<std::vector<uint8_t>*>(userdata);
    const size_t n = size * nmemb;
    if (v->size() + n > kMaxSocVecBytes) return 0;
    auto* b = static_cast<const uint8_t*>(ptr);
    v->insert(v->end(), b, b + n);
    return n;
}

int64_t socNowSec() {
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

PresenceState parsePresence(const std::string& s) {
    if (s == "online" || s == "Online") return PresenceState::Online;
    if (s == "idle" || s == "away" || s == "Away") return PresenceState::Idle;
    if (s == "dnd" || s == "busy") return PresenceState::Dnd;
    return PresenceState::Offline;
}
} // namespace

void SocialClient::initialize(const Config& cfg) {
    updateConfig(cfg);
    m_stop.store(false);
    // Lazy refresh: only fetch RA friends when user opens Social Drawer (H6)
    m_wantRefresh.store(false);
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
    }
}

void SocialClient::updateConfig(const Config& cfg) {
    std::lock_guard<std::mutex> lk(m_mutex);
    m_rpcEnabled   = cfg.discordRpcEnabled;
    m_companionUrl = cfg.discordCompanionUrl;
    m_webhookUrl   = cfg.discordWebhookUrl;
    m_botToken     = cfg.discordBotToken;
    m_channelId    = cfg.discordChannelId;
    m_raUser       = cfg.raUsername;
    m_raKey        = cfg.raApiKey;
}

void SocialClient::requestStop() {
    m_stop.store(true);
    m_cv.notify_all();
}

void SocialClient::shutdown() {
    requestStop();
    if (m_worker.joinable()) m_worker.join();
    m_avatarTex.clear();
}

void SocialClient::refreshNow() {
    m_wantRefresh.store(true);
    m_cv.notify_one();
}

void SocialClient::broadcastPresence(const std::string& gameTitle, const std::string& platform,
                                     const std::string& playtimeStr, bool shareToWebhook) {
    if (gameTitle.empty()) return;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (!m_rpcEnabled && !shareToWebhook) return;
        if (m_companionUrl.empty() && !(shareToWebhook && !m_webhookUrl.empty())) return;
        m_presenceQueue.push_back({gameTitle, platform, playtimeStr, shareToWebhook});
        while (m_presenceQueue.size() > 4) m_presenceQueue.pop_front();
    }
    m_cv.notify_one();
}

SocialSnapshot SocialClient::snapshot() const {
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_snap;
}

const nxui::Texture* SocialClient::getAvatarTexture(const std::string& avatarUrl, int maxDim) {
    if (avatarUrl.empty()) return nullptr;
    auto it = m_avatarTex.find(avatarUrl);
    if (it != m_avatarTex.end()) {
        it->second.lastUsed = ++m_avatarTick;
        return (it->second.tex && it->second.tex->valid()) ? it->second.tex.get() : nullptr;
    }

    bool wake = false;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (auto fit = m_avatarFailedUntil.find(avatarUrl); fit != m_avatarFailedUntil.end()) {
            if (socNowSec() < fit->second) return nullptr;
            m_avatarFailedUntil.erase(fit);
        }
        if (m_avatarRequested.find(avatarUrl) == m_avatarRequested.end() && m_avatarQueue.size() < 32) {
            m_avatarRequested[avatarUrl] = true;
            m_avatarQueue.push_back({avatarUrl, maxDim});
            wake = true;
        }
    }
    if (wake) m_cv.notify_one();
    return nullptr;
}

void SocialClient::pumpUploads(nxui::GpuDevice& gpu, nxui::Renderer& ren, int maxPerFrame) {
    constexpr size_t kMaxAvatars = 48;
    constexpr size_t kMaxAvatarBytes = 8u * 1024u * 1024u;
    for (int i = 0; i < maxPerFrame; ++i) {
        ReadyAvatar ra;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            if (m_readyAvatars.empty()) break;
            ra = std::move(m_readyAvatars.front());
            m_readyAvatars.pop_front();
        }
        auto tex = std::make_unique<nxui::Texture>();
        const size_t texBytes = static_cast<size_t>(ra.img.width) * static_cast<size_t>(ra.img.height) * 4u;
        if (tex->loadFromPixels(gpu, ren, ra.img.rgba.data(), ra.img.width, ra.img.height)) {
            while (!m_avatarTex.empty() &&
                   (m_avatarTex.size() >= kMaxAvatars || m_avatarBytes + texBytes > kMaxAvatarBytes)) {
                auto victim = std::min_element(m_avatarTex.begin(), m_avatarTex.end(),
                    [](const auto& a, const auto& b) { return a.second.lastUsed < b.second.lastUsed; });
                if (victim == m_avatarTex.end()) break;
                m_avatarBytes = (m_avatarBytes >= victim->second.bytes) ? (m_avatarBytes - victim->second.bytes) : 0;
                {
                    std::lock_guard<std::mutex> lk(m_mutex);
                    m_avatarRequested.erase(victim->first);
                }
                m_avatarTex.erase(victim);
            }
            m_avatarBytes += texBytes;
            m_avatarTex[ra.url] = CachedAvatar{std::move(tex), ++m_avatarTick, texBytes};
        } else {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_avatarRequested.erase(ra.url);
            m_avatarFailedUntil[ra.url] = socNowSec() + 60;
        }
    }
}

std::string SocialClient::httpRequest(const std::string& url,
                                      const std::string* postJson,
                                      const std::string& authHeader) const {
    if (m_stop.load()) return {};
    CURL* curl = curl_easy_init();
    if (!curl) return {};
    std::string response;
    struct curl_slist* headers = nullptr;
    if (postJson)
        headers = curl_slist_append(headers, "Content-Type: application/json");
    if (!authHeader.empty())
        headers = curl_slist_append(headers, authHeader.c_str());

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    if (headers) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    if (postJson) {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, postJson->c_str());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(postJson->size()));
    }
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, socWriteStr);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 4L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_MAXFILESIZE_LARGE, static_cast<curl_off_t>(3 * 1024 * 1024));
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
    if (headers) curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    if (res != CURLE_OK || code < 200 || code >= 300) return {};
    return response;
}

bool SocialClient::downloadAvatar(const std::string& url, int maxDim, img::DecodedImage& out) const {
    if (m_stop.load()) return false;
    CURL* curl = curl_easy_init();
    if (!curl) return false;
    std::vector<uint8_t> bytes;
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, socWriteVec);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &bytes);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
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
        curl, url, switchu::tls::kHomeCerts, [&]() { bytes.clear(); },
        [this]() { return m_stop.load(std::memory_order_relaxed); });
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(curl);
    if (res != CURLE_OK || code != 200 || bytes.size() < 64) return false;
    out = img::decodeMemory(bytes.data(), bytes.size(), std::clamp(maxDim, 64, 360));
    return out.valid();
}

void SocialClient::fetchRaFriends(const std::string& user, const std::string& key) {
    if (user.empty() || key.empty()) return;
    const std::string url =
        "https://retroachievements.org/API/API_GetUsersIFollow.php?z=" + user + "&y=" + key + "&c=25";
    const std::string body = httpRequest(url);
    if (body.empty()) return;

    std::vector<SocialEntry> list;
    try {
        auto j = nlohmann::json::parse(body);
        if (j.contains("Results") && j["Results"].is_array()) {
            for (const auto& item : j["Results"]) {
                SocialEntry e;
                e.name = item.value("User", "");
                if (e.name.empty()) continue;
                e.id = "ra:" + e.name;
                e.isDiscord = false;
                e.avatarUrl = "https://media.retroachievements.org/UserPic/" + e.name + ".png";
                int pts = item.value("Points", 0);
                e.activity = std::to_string(pts) + " RA points";
                e.status = PresenceState::Online;
                list.push_back(std::move(e));
            }
        }
    } catch (...) {}

    // Fetch rich presence for top 5 followed RA friends
    for (size_t i = 0; i < std::min<size_t>(5, list.size()) && !m_stop.load(); ++i) {
        const std::string pUrl =
            "https://retroachievements.org/API/API_GetUserProfile.php?z=" + user +
            "&y=" + key + "&u=" + list[i].name;
        const std::string pBody = httpRequest(pUrl);
        if (pBody.empty()) continue;
        try {
            auto pj = nlohmann::json::parse(pBody);
            std::string rp = pj.value("RichPresenceMsg", "");
            if (!rp.empty()) {
                list[i].activity = rp;
                list[i].isPlaying = true;
            }
        } catch (...) {}
    }

    std::lock_guard<std::mutex> lk(m_mutex);
    m_snap.raFriends = std::move(list);
}

void SocialClient::fetchDiscordSocial(const std::string& companionUrl,
                                      const std::string& botToken,
                                      const std::string& channelId) {
    std::vector<SocialEntry> entries;
    bool connected = false;
    std::string statusTxt = "Set Companion URL or Bot/Webhook in config.json";
    int online = 0;
    int unread = 0;

    // Path 1: Chrysalis-NX PC Companion (Official Discord RPC + Local Social Bridge!)
    if (!companionUrl.empty()) {
        std::string url = companionUrl;
        while (!url.empty() && url.back() == '/') url.pop_back();
        const std::string body = httpRequest(url + "/social");
        if (!body.empty()) {
            try {
                auto j = nlohmann::json::parse(body);
                connected = true;
                statusTxt = j.value("status", "Companion Connected");
                unread = j.value("unread", 0);
                if (j.contains("friends") && j["friends"].is_array()) {
                    for (const auto& f : j["friends"]) {
                        SocialEntry e;
                        e.id = f.value("id", "");
                        e.name = f.value("name", "");
                        e.activity = f.value("activity", "Online");
                        e.avatarUrl = f.value("avatar", "");
                        e.status = parsePresence(f.value("status", "offline"));
                        e.hasUnread = f.value("unread", false);
                        e.isPlaying = f.value("playing", false);
                        e.isDiscord = true;
                        if (e.status != PresenceState::Offline) ++online;
                        if (!e.name.empty()) entries.push_back(std::move(e));
                    }
                }
            } catch (...) {}
        } else {
            statusTxt = "Companion unreachable (" + companionUrl + ")";
        }
    }

    // Path 2: Official Discord Bot API v10 (read private server channel messages cleanly!)
    if (!botToken.empty() && !channelId.empty() && !m_stop.load()) {
        const std::string url = "https://discord.com/api/v10/channels/" + channelId + "/messages?limit=12";
        const std::string body = httpRequest(url, nullptr, "Authorization: Bot " + botToken);
        if (!body.empty()) {
            try {
                auto j = nlohmann::json::parse(body);
                if (j.is_array()) {
                    connected = true;
                    statusTxt = "Discord Server Connected";
                    for (const auto& m : j) {
                        if (!m.contains("author")) continue;
                        const auto& a = m["author"];
                        SocialEntry e;
                        e.id = m.value("id", "");
                        e.name = a.value("global_name", "");
                        if (e.name.empty()) e.name = a.value("username", "User");
                        e.activity = m.value("content", "");
                        if (e.activity.empty()) e.activity = "[Attachment / Embed]";
                        std::string uid = a.value("id", "");
                        std::string av  = a.value("avatar", "");
                        if (!uid.empty() && !av.empty()) {
                            e.avatarUrl = "https://cdn.discordapp.com/avatars/" + uid + "/" + av + ".png?size=64";
                        }
                        e.status = PresenceState::Online;
                        e.hasUnread = true;
                        e.isDiscord = true;
                        entries.push_back(std::move(e));
                    }
                    unread = static_cast<int>(entries.size());
                    online = std::max(online, 1);
                }
            } catch (...) {}
        }
    }

    std::lock_guard<std::mutex> lk(m_mutex);
    m_snap.discordConnected = connected;
    m_snap.discordStatusText = statusTxt;
    m_snap.discordFriends = std::move(entries);
    m_snap.onlineCount = online + static_cast<int>(m_snap.raFriends.size());
    m_snap.unreadCount = unread;
}

void SocialClient::workerLoop() {
    moveToWorkerCores();

    while (!m_stop.load()) {
        // 1. Handle outbound presence broadcasts immediately
        PresenceJob pjob;
        bool hasPres = false;
        std::string compUrl, whUrl;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            compUrl = m_companionUrl;
            whUrl = m_webhookUrl;
            if (!m_presenceQueue.empty()) {
                pjob = std::move(m_presenceQueue.front());
                m_presenceQueue.pop_front();
                hasPres = true;
            }
        }
        if (hasPres) {
            if (!compUrl.empty()) {
                std::string url = compUrl;
                while (!url.empty() && url.back() == '/') url.pop_back();
                nlohmann::json payload;
                payload["title"] = pjob.title;
                payload["platform"] = pjob.platform;
                payload["playtime"] = pjob.playtime;
                std::string body = payload.dump();
                std::string resp = httpRequest(url + "/presence", &body);
                if (!resp.empty()) {
                    std::lock_guard<std::mutex> lk(m_mutex);
                    m_snap.discordConnected = true;
                    m_snap.lastBroadcastGame = pjob.title;
                    m_snap.discordStatusText = "RPC Active • " + pjob.title;
                }
            }
            if (pjob.sendWebhook && !whUrl.empty()) {
                nlohmann::json wh;
                wh["username"] = "Chrysalis";
                wh["content"] = "**Now Playing on Nintendo Switch:** " + pjob.title +
                                " (" + pjob.platform +
                                (pjob.playtime.empty() ? "" : (" • " + pjob.playtime)) + ")";
                std::string body = wh.dump();
                httpRequest(whUrl, &body);
            }
            continue;
        }

        // 2. Refresh social feeds ONLY when explicitly requested (e.g. Social Drawer opened)
        if (m_wantRefresh.exchange(false)) {
            std::string comp, bot, chan, raU, raK;
            {
                std::lock_guard<std::mutex> lk(m_mutex);
                comp = m_companionUrl;
                bot  = m_botToken;
                chan = m_channelId;
                raU  = m_raUser;
                raK  = m_raKey;
            }
            fetchRaFriends(raU, raK);
            fetchDiscordSocial(comp, bot, chan);
            continue;
        }

        // 3. Avatar & inline chat media downloads
        AvatarJob avJob;
        bool hasAv = false;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            if (!m_avatarQueue.empty()) {
                avJob = std::move(m_avatarQueue.front());
                m_avatarQueue.pop_front();
                hasAv = true;
            }
        }
        if (hasAv) {
            img::DecodedImage img;
            if (downloadAvatar(avJob.url, avJob.maxDim, img)) {
                std::lock_guard<std::mutex> lk(m_mutex);
                m_readyAvatars.push_back({avJob.url, std::move(img)});
            } else {
                std::lock_guard<std::mutex> lk(m_mutex);
                m_avatarRequested.erase(avJob.url);
                m_avatarFailedUntil[avJob.url] = socNowSec() + 60;
            }
            continue;
        }

        // Park cleanly at 0 wakeups/sec when idle instead of polling every 50ms (saves battery!)
        std::unique_lock<std::mutex> lk(m_mutex);
        m_cv.wait(lk, [this]() {
            return m_stop.load() || m_wantRefresh.load() ||
                   !m_presenceQueue.empty() || !m_avatarQueue.empty();
        });
    }
}

} // namespace chrysalis
