#include "services/SocialClient.hpp"
#include "core/BackgroundThread.hpp"
#include "core/DisplayFit.hpp"
#include "core/WorkerAffinity.hpp"
#include "switchu/tls_roots.hpp"
#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <strings.h>
#include <algorithm>
#include <chrono>

namespace chrysalis {

namespace {
constexpr size_t kMaxSocStrBytes = 3u * 1024u * 1024u;
constexpr size_t kMaxSocVecBytes = 4u * 1024u * 1024u;
constexpr int64_t kRefreshThrottleSec = 30;

struct SocStrSink {
    std::string* out;
    const std::atomic<bool>* stop;
};

struct SocVecSink {
    std::vector<uint8_t>* out;
    const std::atomic<bool>* stop;
};

size_t socWriteStr(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* sink = static_cast<SocStrSink*>(userdata);
    if (!sink || (sink->stop && sink->stop->load(std::memory_order_relaxed))) return 0;
    const size_t n = size * nmemb;
    if (sink->out->size() + n > kMaxSocStrBytes) return 0;
    try {
        sink->out->append(static_cast<const char*>(ptr), n);
    } catch (...) {
        return 0;
    }
    return n;
}

size_t socWriteVec(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* sink = static_cast<SocVecSink*>(userdata);
    if (!sink || (sink->stop && sink->stop->load(std::memory_order_relaxed))) return 0;
    const size_t n = size * nmemb;
    if (sink->out->size() + n > kMaxSocVecBytes) return 0;
    auto* b = static_cast<const uint8_t*>(ptr);
    try {
        sink->out->insert(sink->out->end(), b, b + n);
    } catch (...) {
        return 0;
    }
    return n;
}

std::string urlEscape(CURL* curl, const std::string& val) {
    if (!curl || val.empty()) return {};
    char* esc = curl_easy_escape(curl, val.c_str(), static_cast<int>(val.size()));
    if (!esc) return {};
    std::string out(esc);
    curl_free(esc);
    return out;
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
    if (!m_state) m_state = std::make_shared<State>();
    updateConfig(cfg);
    {
        std::lock_guard<std::mutex> lk(m_state->mutex);
        m_state->stop.store(false);
        // Lazy refresh: only fetch RA friends when user opens Social Drawer (H6)
        m_state->wantRefresh.store(false);
    }
    if (!m_worker.joinable()) {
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
}

void SocialClient::updateConfig(const Config& cfg) {
    if (!m_state) return;
    std::lock_guard<std::mutex> lk(m_state->mutex);
    const bool changed = (m_state->companionUrl != cfg.discordCompanionUrl ||
                          m_state->botToken != cfg.discordBotToken ||
                          m_state->channelId != cfg.discordChannelId ||
                          m_state->raUser != cfg.raUsername ||
                          m_state->raKey != cfg.raApiKey);
    m_state->rpcEnabled   = cfg.discordRpcEnabled;
    m_state->companionUrl = cfg.discordCompanionUrl;
    m_state->webhookUrl   = cfg.discordWebhookUrl;
    m_state->botToken     = cfg.discordBotToken;
    m_state->channelId    = cfg.discordChannelId;
    m_state->raUser       = cfg.raUsername;
    m_state->raKey        = cfg.raApiKey;
    if (changed) m_state->lastRefreshSec = 0;
}

void SocialClient::requestStop() {
    if (!m_state) return;
    {
        std::lock_guard<std::mutex> lk(m_state->mutex);
        m_state->stop.store(true);
    }
    m_state->cv.notify_all();
}

void SocialClient::shutdown() {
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
        // Detach from any abandoned worker's State so future re-init starts completely clean.
        m_state = std::make_shared<State>();
    }
    m_avatarTex.clear();
    m_avatarBytes = 0;
}

void SocialClient::trimForSleep() {
    if (!m_state) {
        m_avatarTex.clear();
        m_avatarBytes = 0;
        return;
    }
    {
        std::lock_guard<std::mutex> lk(m_state->mutex);
        for (const auto& kv : m_avatarTex) {
            m_state->avatarRequested.erase(kv.first);
        }
        for (const auto& ra : m_state->readyAvatars) {
            m_state->avatarRequested.erase(ra.url);
        }
        m_state->readyAvatars.clear();
    }
    m_avatarTex.clear();
    m_avatarBytes = 0;
}

void SocialClient::refreshNow() {
    if (!m_state) return;
    bool wake = false;
    {
        std::lock_guard<std::mutex> lk(m_state->mutex);
        const int64_t now = socNowSec();
        if (m_state->lastRefreshSec == 0 || (now - m_state->lastRefreshSec) >= kRefreshThrottleSec) {
            m_state->wantRefresh.store(true);
            wake = true;
        }
    }
    if (wake) m_state->cv.notify_one();
}

void SocialClient::broadcastPresence(const std::string& gameTitle, const std::string& platform,
                                     const std::string& playtimeStr, bool shareToWebhook) {
    if (gameTitle.empty() || !m_state) return;
    {
        std::lock_guard<std::mutex> lk(m_state->mutex);
        if (!m_state->rpcEnabled && !shareToWebhook) return;
        if (m_state->companionUrl.empty() && !(shareToWebhook && !m_state->webhookUrl.empty())) return;
        m_state->presenceQueue.push_back({gameTitle, platform, playtimeStr, shareToWebhook});
        while (m_state->presenceQueue.size() > 4) m_state->presenceQueue.pop_front();
    }
    m_state->cv.notify_one();
}

SocialSnapshot SocialClient::snapshot() const {
    if (!m_state) return {};
    std::lock_guard<std::mutex> lk(m_state->mutex);
    return m_state->snap;
}

const nxui::Texture* SocialClient::getAvatarTexture(const std::string& avatarUrl, int maxDim) {
    if (avatarUrl.empty() || !m_state) return nullptr;
    auto it = m_avatarTex.find(avatarUrl);
    if (it != m_avatarTex.end()) {
        it->second.lastUsed = ++m_avatarTick;
        return (it->second.tex && it->second.tex->valid()) ? it->second.tex.get() : nullptr;
    }

    bool wake = false;
    {
        std::lock_guard<std::mutex> lk(m_state->mutex);
        if (auto fit = m_state->avatarFailedUntil.find(avatarUrl); fit != m_state->avatarFailedUntil.end()) {
            if (socNowSec() < fit->second) return nullptr;
            m_state->avatarFailedUntil.erase(fit);
        }
        if (m_state->avatarRequested.find(avatarUrl) == m_state->avatarRequested.end() && m_state->avatarQueue.size() < 32) {
            m_state->avatarRequested[avatarUrl] = true;
            m_state->avatarQueue.push_back({avatarUrl, maxDim});
            wake = true;
        }
    }
    if (wake) m_state->cv.notify_one();
    return nullptr;
}

void SocialClient::pumpUploads(nxui::GpuDevice& gpu, nxui::Renderer& ren, int maxPerFrame) {
    if (!m_state) return;
    constexpr size_t kMaxAvatars = 48;
    constexpr size_t kMaxAvatarBytes = 8u * 1024u * 1024u;
    for (int i = 0; i < maxPerFrame; ++i) {
        ReadyAvatar ra;
        {
            std::lock_guard<std::mutex> lk(m_state->mutex);
            if (m_state->readyAvatars.empty()) break;
            ra = std::move(m_state->readyAvatars.front());
            m_state->readyAvatars.pop_front();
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
                    std::lock_guard<std::mutex> lk(m_state->mutex);
                    m_state->avatarRequested.erase(victim->first);
                }
                m_avatarTex.erase(victim);
            }
            m_avatarBytes += texBytes;
            m_avatarTex[ra.url] = CachedAvatar{std::move(tex), ++m_avatarTick, texBytes};
        } else {
            std::lock_guard<std::mutex> lk(m_state->mutex);
            m_state->avatarRequested.erase(ra.url);
            m_state->avatarFailedUntil[ra.url] = socNowSec() + 60;
        }
    }
}

std::string SocialClient::httpRequest(void* curlHandle, const std::shared_ptr<State>& st,
                                      const std::string& url,
                                      const std::string* postJson,
                                      const std::string& authHeader) {
    if (!curlHandle || !st || st->stop.load()) return {};
    CURL* curl = static_cast<CURL*>(curlHandle);
    curl_easy_reset(curl);

    std::string response;
    SocStrSink sink{&response, &st->stop};
    struct curl_slist* headers = nullptr;
    if (postJson)
        headers = curl_slist_append(headers, "Content-Type: application/json");
    if (!authHeader.empty())
        headers = curl_slist_append(headers, authHeader.c_str());

    const bool isHttps = (url.size() >= 8 && strncasecmp(url.c_str(), "https://", 8) == 0);
    const bool hasSecret = !authHeader.empty() || url.find("retroachievements.org/API/") != std::string::npos;

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    if (headers) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    if (postJson) {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, postJson->c_str());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(postJson->size()));
    }
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, socWriteStr);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &sink);
    // Disable redirects on authenticated API requests so credentials never leak cross-origin (M-11).
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, hasSecret ? 0L : 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 3L);
#if LIBCURL_VERSION_NUM >= 0x075500
    const char* allowedProtosStr = isHttps ? "https" : "http,https";
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, allowedProtosStr);
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, allowedProtosStr);
#else
    const long allowedProtos = isHttps ? CURLPROTO_HTTPS : (CURLPROTO_HTTP | CURLPROTO_HTTPS);
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS, allowedProtos);
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, allowedProtos);
#endif
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 4L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_MAXFILESIZE_LARGE, static_cast<curl_off_t>(kMaxSocStrBytes));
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
    if (headers) curl_slist_free_all(headers);

    if (res != CURLE_OK || code < 200 || code >= 300) return {};
    return response;
}

bool SocialClient::downloadAvatar(void* curlHandle, const std::shared_ptr<State>& st,
                                  const std::string& url, int maxDim, img::DecodedImage& out) {
    if (!curlHandle || !st || st->stop.load()) return false;
    CURL* curl = static_cast<CURL*>(curlHandle);
    curl_easy_reset(curl);

    std::vector<uint8_t> bytes;
    SocVecSink sink{&bytes, &st->stop};
    const bool isHttps = (url.size() >= 8 && strncasecmp(url.c_str(), "https://", 8) == 0);

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, socWriteVec);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &sink);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 3L);
#if LIBCURL_VERSION_NUM >= 0x075500
    const char* allowedProtosStr = isHttps ? "https" : "http,https";
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, allowedProtosStr);
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, allowedProtosStr);
#else
    const long allowedProtos = isHttps ? CURLPROTO_HTTPS : (CURLPROTO_HTTP | CURLPROTO_HTTPS);
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS, allowedProtos);
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, allowedProtos);
#endif
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_MAXFILESIZE_LARGE, static_cast<curl_off_t>(kMaxSocVecBytes));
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
    out = img::decodeMemory(bytes.data(), bytes.size(), std::clamp(maxDim, 64, 360));
    return out.valid();
}

void SocialClient::fetchRaFriends(void* curlHandle, const std::shared_ptr<State>& st,
                                  const std::string& user, const std::string& key) {
    if (user.empty() || key.empty() || !curlHandle) return;
    CURL* curl = static_cast<CURL*>(curlHandle);
    const std::string escUser = urlEscape(curl, user);
    const std::string escKey  = urlEscape(curl, key);
    if (escUser.empty() || escKey.empty()) return;

    const std::string url =
        "https://retroachievements.org/API/API_GetUsersIFollow.php?z=" + escUser + "&y=" + escKey + "&c=25";
    const std::string body = httpRequest(curlHandle, st, url);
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
                e.avatarUrl = "https://media.retroachievements.org/UserPic/" + urlEscape(curl, e.name) + ".png";
                int pts = item.value("Points", 0);
                e.activity = std::to_string(pts) + " RA points";
                e.status = PresenceState::Online;
                list.push_back(std::move(e));
            }
        }
    } catch (...) {}

    // Fetch rich presence for top 5 followed RA friends
    for (size_t i = 0; i < std::min<size_t>(5, list.size()) && !st->stop.load(); ++i) {
        const std::string pUrl =
            "https://retroachievements.org/API/API_GetUserProfile.php?z=" + escUser +
            "&y=" + escKey + "&u=" + urlEscape(curl, list[i].name);
        const std::string pBody = httpRequest(curlHandle, st, pUrl);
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

    std::lock_guard<std::mutex> lk(st->mutex);
    st->snap.raFriends = std::move(list);
}

void SocialClient::fetchDiscordSocial(void* curlHandle, const std::shared_ptr<State>& st,
                                      const std::string& companionUrl,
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
        const std::string body = httpRequest(curlHandle, st, url + "/social");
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
    if (!botToken.empty() && !channelId.empty() && !st->stop.load()) {
        const std::string escChan = urlEscape(static_cast<CURL*>(curlHandle), channelId);
        const std::string url = escChan.empty()
            ? std::string{}
            : ("https://discord.com/api/v10/channels/" + escChan + "/messages?limit=12");
        const std::string body = url.empty() ? std::string{} : httpRequest(curlHandle, st, url, nullptr, "Authorization: Bot " + botToken);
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

    std::lock_guard<std::mutex> lk(st->mutex);
    st->snap.discordConnected = connected;
    st->snap.discordStatusText = statusTxt;
    st->snap.discordFriends = std::move(entries);
    st->snap.onlineCount = online + static_cast<int>(st->snap.raFriends.size());
    st->snap.unreadCount = unread;
}

void SocialClient::workerLoop(std::shared_ptr<State> st) {
    moveToWorkerCores();

    // Reuse one worker-owned CURL* handle across all HTTP/avatar requests (C-05).
    CURL* curl = curl_easy_init();
    struct CurlGuard {
        CURL* c;
        ~CurlGuard() { if (c) curl_easy_cleanup(c); }
    } curlGuard{curl};

    while (!st->stop.load()) {
        // 1. Handle outbound presence broadcasts immediately
        PresenceJob pjob;
        bool hasPres = false;
        std::string compUrl, whUrl;
        {
            std::lock_guard<std::mutex> lk(st->mutex);
            compUrl = st->companionUrl;
            whUrl = st->webhookUrl;
            if (!st->presenceQueue.empty()) {
                pjob = std::move(st->presenceQueue.front());
                st->presenceQueue.pop_front();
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
                std::string resp = httpRequest(curl, st, url + "/presence", &body);
                if (!resp.empty()) {
                    std::lock_guard<std::mutex> lk(st->mutex);
                    st->snap.discordConnected = true;
                    st->snap.lastBroadcastGame = pjob.title;
                    st->snap.discordStatusText = "RPC Active • " + pjob.title;
                }
            }
            if (pjob.sendWebhook && !whUrl.empty()) {
                nlohmann::json wh;
                wh["username"] = "Chrysalis";
                wh["content"] = "**Now Playing on Nintendo Switch:** " + pjob.title +
                                " (" + pjob.platform +
                                (pjob.playtime.empty() ? "" : (" • " + pjob.playtime)) + ")";
                std::string body = wh.dump();
                httpRequest(curl, st, whUrl, &body);
            }
            continue;
        }

        // 2. Prioritize avatar & inline chat media downloads ahead of multi-call RA refreshes (M-11)
        AvatarJob avJob;
        bool hasAv = false;
        {
            std::lock_guard<std::mutex> lk(st->mutex);
            if (!st->avatarQueue.empty()) {
                avJob = std::move(st->avatarQueue.front());
                st->avatarQueue.pop_front();
                hasAv = true;
            }
        }
        if (hasAv) {
            img::DecodedImage img;
            if (downloadAvatar(curl, st, avJob.url, avJob.maxDim, img)) {
                std::lock_guard<std::mutex> lk(st->mutex);
                st->readyAvatars.push_back({avJob.url, std::move(img)});
            } else {
                std::lock_guard<std::mutex> lk(st->mutex);
                st->avatarRequested.erase(avJob.url);
                st->avatarFailedUntil[avJob.url] = socNowSec() + 60;
            }
            continue;
        }

        // 3. Refresh social feeds ONLY when explicitly requested (throttled in refreshNow())
        bool doRefresh = false;
        std::string comp, bot, chan, raU, raK;
        {
            std::lock_guard<std::mutex> lk(st->mutex);
            if (st->wantRefresh.exchange(false)) {
                doRefresh = true;
                st->lastRefreshSec = socNowSec();
                comp = st->companionUrl;
                bot  = st->botToken;
                chan = st->channelId;
                raU  = st->raUser;
                raK  = st->raKey;
            }
        }
        if (doRefresh) {
            fetchRaFriends(curl, st, raU, raK);
            if (!st->stop.load()) fetchDiscordSocial(curl, st, comp, bot, chan);
            continue;
        }

        // Park cleanly at 0 wakeups/sec when idle instead of polling every 50ms (saves battery!)
        std::unique_lock<std::mutex> lk(st->mutex);
        st->cv.wait(lk, [&]() {
            return st->stop.load() || st->wantRefresh.load() ||
                   !st->presenceQueue.empty() || !st->avatarQueue.empty();
        });
    }
}

} // namespace chrysalis
