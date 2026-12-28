#include "services/SpotifyService.hpp"
#include "core/ClockWrap.hpp"
#include "core/WorkerAffinity.hpp"
#include <switchu/sd_commit.hpp>
#include <switchu/tls_roots.hpp>
#include <curl/curl.h>
#include <mbedtls/sha256.h>
#include <mbedtls/version.h>
#include <nlohmann/json.hpp>
#include <switch.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;

namespace chrysalis {

namespace {

constexpr const char* kScopes =
    "user-read-playback-state user-modify-playback-state user-read-currently-playing "
    "user-read-recently-played playlist-read-private playlist-read-collaborative";

std::string trimAscii(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

bool isValidClientId(const std::string& s) {
    if (s.size() != 32) return false;
    for (unsigned char c : s) {
        if (!std::isxdigit(c)) return false;
    }
    return true;
}

std::string urlEncode(const std::string& s) {
    std::string out;
    out.reserve(s.size() * 2);
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            char buf[4]{};
            std::snprintf(buf, sizeof(buf), "%%%02X", c);
            out += buf;
        }
    }
    return out;
}

std::string urlDecode(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() &&
            std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
            char hex[3] = {s[i + 1], s[i + 2], 0};
            out.push_back(static_cast<char>(std::strtol(hex, nullptr, 16)));
            i += 2;
        } else if (s[i] == '+') {
            out.push_back(' ');
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

std::string queryParam(const std::string& query, const std::string& key) {
    size_t pos = 0;
    while (pos < query.size()) {
        size_t amp = query.find('&', pos);
        std::string pair = query.substr(pos, amp == std::string::npos ? std::string::npos : amp - pos);
        size_t eq = pair.find('=');
        if (pair.substr(0, eq) == key) {
            return eq == std::string::npos ? std::string{} : urlDecode(pair.substr(eq + 1));
        }
        if (amp == std::string::npos) break;
        pos = amp + 1;
    }
    return {};
}

std::string base64Url(const unsigned char* data, size_t len) {
    static constexpr const char* kAlpha =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    out.reserve((len * 4 + 2) / 3);
    for (size_t i = 0; i < len; i += 3) {
        const unsigned v = (static_cast<unsigned>(data[i]) << 16) |
                           (i + 1 < len ? (static_cast<unsigned>(data[i + 1]) << 8) : 0u) |
                           (i + 2 < len ? static_cast<unsigned>(data[i + 2]) : 0u);
        out.push_back(kAlpha[(v >> 18) & 63]);
        out.push_back(kAlpha[(v >> 12) & 63]);
        if (i + 1 < len) out.push_back(kAlpha[(v >> 6) & 63]);
        if (i + 2 < len) out.push_back(kAlpha[v & 63]);
    }
    return out;
}

std::string randomAlnum(size_t len) {
    static constexpr const char* kChars =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    std::vector<unsigned char> raw(len);
    randomGet(raw.data(), raw.size());
    std::string out;
    out.reserve(len);
    for (unsigned char b : raw) out.push_back(kChars[b % 62]);
    return out;
}

std::string buildAuthorizeUrl(const std::string& clientId,
                              const std::string& verifier,
                              const std::string& state) {
    unsigned char digest[32]{};
#if MBEDTLS_VERSION_MAJOR >= 3
    mbedtls_sha256(reinterpret_cast<const unsigned char*>(verifier.data()),
                   verifier.size(), digest, 0);
#else
    mbedtls_sha256_ret(reinterpret_cast<const unsigned char*>(verifier.data()),
                       verifier.size(), digest, 0);
#endif
    return std::string("https://accounts.spotify.com/authorize?client_id=") + urlEncode(clientId) +
           "&response_type=code&redirect_uri=" + urlEncode(SpotifyService::kDefaultRedirect) +
           "&code_challenge_method=S256&code_challenge=" + base64Url(digest, sizeof(digest)) +
           "&scope=" + urlEncode(kScopes) +
           "&state=" + urlEncode(state);
}

std::string htmlEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (char c : s) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&#39;"; break;
            default: out.push_back(c); break;
        }
    }
    return out;
}

void sendAll(int fd, const std::string& s) {
    size_t sent = 0;
    while (sent < s.size()) {
        const ssize_t n = ::send(fd, s.data() + sent, s.size() - sent, 0);
        if (n <= 0) break;
        sent += static_cast<size_t>(n);
    }
}

void sendHtml(int fd, const std::string& body) {
    const std::string resp =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/html; charset=utf-8\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n"
        "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    sendAll(fd, resp);
}

std::string buildLoginHtml(const std::string& clientId,
                           const std::string& authUrl,
                           const std::string& bannerMsg,
                           bool isError) {
    std::string html =
        "<!doctype html><html><head><meta charset=utf-8>"
        "<meta name=viewport content='width=device-width,initial-scale=1'>"
        "<title>Chrysalis-NX • Spotify Sign In</title>"
        "<style>"
        "body{margin:0;font-family:-apple-system,BlinkMacSystemFont,sans-serif;background:#0e1217;color:#eef2f7;padding:20px}"
        ".card{max-width:520px;margin:0 auto;background:#171d26;border:1px solid #263140;border-radius:18px;padding:22px}"
        "h1{margin:0 0 6px;font-size:22px;color:#1ed760}p{color:#b4c0cf;line-height:1.45;font-size:14px}"
        ".step{background:#11161d;border:1px solid #232d3b;border-radius:12px;padding:14px;margin:12px 0}"
        "label{display:block;font-weight:600;margin-bottom:6px;font-size:14px}"
        "input{width:100%;box-sizing:border-box;padding:11px 12px;border-radius:10px;border:1px solid #304054;"
        "background:#0b0f14;color:#fff;font-size:15px}"
        "button,.btn{display:inline-block;margin-top:10px;padding:11px 20px;border:0;border-radius:999px;"
        "background:#1ed760;color:#07130b;font-weight:700;font-size:15px;text-decoration:none;cursor:pointer}"
        ".btn2{background:#263344;color:#eef2f7}"
        "code{background:#0b0f14;padding:2px 6px;border-radius:6px;color:#1ed760;word-break:break-all}"
        ".msg{padding:10px 12px;border-radius:10px;margin:10px 0;font-size:14px;background:"
        + std::string(isError ? "#3d1b22;color:#ff9aa8" : "#123522;color:#7ff0a8") + "}"
        "</style></head><body><div class=card>"
        "<h1>Chrysalis-NX • Spotify</h1>"
        "<p>Connect Spotify Connect remote control to your Switch (uses Spotify Web API PKCE — no secret needed).</p>"
        "<div class=msg style='background:#332810;color:#ffd26a'><b>Not Free — Spotify Premium Required:</b> "
        "Spotify's Web API blocks Play/Pause/Skip/Track selection on Free accounts (Free accounts can only view Now Playing). "
        "Use <b>YouTube Music</b> in Chrysalis-NX for free on-Switch streaming!</div>";

    if (!bannerMsg.empty()) {
        html += "<div class=msg>" + htmlEscape(bannerMsg) + "</div>";
    }

    html +=
        "<div class=step><b>Step 1 — Spotify App Client ID (one-time)</b>"
        "<p>Open <a style='color:#1ed760' href='https://developer.spotify.com/dashboard' target=_blank>"
        "developer.spotify.com/dashboard</a> → Create App → Redirect URI: "
        "<code>http://127.0.0.1:8955/callback</code> → tick <b>Web API</b> → Save → paste Client ID below:</p>"
        "<form action='/setid' method='GET'>"
        "<input name='id' value='" + htmlEscape(clientId) + "' placeholder='32-character Client ID' autocomplete='off'>"
        "<button type='submit'>Save Client ID</button></form></div>";

    if (!clientId.empty() && !authUrl.empty()) {
        html +=
            "<div class=step><b>Step 2 — Authorize on Spotify</b>"
            "<p>Tap below to sign in to Spotify. After clicking <b>Agree</b>, your browser will redirect to "
            "<code>http://127.0.0.1:8955/callback?code=...</code> (an unreachable page — that's expected!).</p>"
            "<a class='btn' href='" + htmlEscape(authUrl) + "' target='_blank'>Open Spotify Login</a></div>"
            "<div class=step><b>Step 3 — Paste Redirect URL</b>"
            "<p>Copy the full URL from your browser's address bar (or just the <code>code=</code> value) and paste it here:</p>"
            "<form action='/finish' method='GET'>"
            "<input name='input' placeholder='http://127.0.0.1:8955/callback?code=...' autocomplete='off'>"
            "<button type='submit'>Finish Sign In</button></form></div>";
    }

    html += "</div></body></html>";
    return html;
}

bool isTlsFailure(CURLcode rc) {
    return rc == CURLE_PEER_FAILED_VERIFICATION ||
           rc == CURLE_SSL_CACERT_BADFILE ||
           rc == CURLE_SSL_CONNECT_ERROR ||
           rc == CURLE_SSL_ISSUER_ERROR ||
           rc == CURLE_SSL_CERTPROBLEM;
}

std::string extractCodeFromUserInput(const std::string& raw, std::string& outErr) {
    std::string s = trimAscii(raw);
    if (s.empty()) return {};
    size_t q = s.find('?');
    if (q != std::string::npos) {
        std::string qs = s.substr(q + 1);
        size_t hash = qs.find('#');
        if (hash != std::string::npos) qs = qs.substr(0, hash);
        std::string err = queryParam(qs, "error");
        if (!err.empty()) {
            outErr = err;
            return {};
        }
        std::string code = queryParam(qs, "code");
        if (!code.empty()) return code;
    }
    if (s.rfind("code=", 0) == 0) {
        std::string code = queryParam(s, "code");
        if (!code.empty()) return code;
    }
    // Raw code pasted directly
    if (s.find(' ') == std::string::npos && s.size() >= 16) {
        return s;
    }
    return {};
}

size_t curlWriteStr(char* ptr, size_t size, size_t nmemb, void* ud) {
    auto* out = static_cast<std::string*>(ud);
    const size_t n = size * nmemb;
    if (!out || out->size() + n > 4u * 1024u * 1024u) return 0;
    out->append(ptr, n);
    return n;
}

} // namespace

int64_t SpotifyService::steadyNowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::string SpotifyService::querySwitchLanIp() {
    u32 ip = 0;
    if (R_FAILED(nifmGetCurrentIpAddress(&ip)) || ip == 0) return {};
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u",
                  ip & 0xFFu, (ip >> 8) & 0xFFu, (ip >> 16) & 0xFFu, (ip >> 24) & 0xFFu);
    return buf;
}

void SpotifyService::initialize() {
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (m_initialized) return;
        m_initialized = true;
    }
    loadDisk();
    m_stop.store(false);
    if (!m_thread.joinable()) {
        m_thread = std::thread([this]() {
            while (!m_stop.load()) {
                try {
                    workerLoop();
                    break;
                } catch (...) {
                    svcSleepThread(50'000'000ULL);
                }
            }
        });
    }
}

void SpotifyService::requestStop() {
    m_stop.store(true);
    m_cv.notify_all();
}

void SpotifyService::shutdown() {
    requestStop();
    if (m_thread.joinable()) m_thread.join();
    closeLoginServer();
    std::lock_guard<std::mutex> lk(m_mutex);
    m_initialized = false;
    m_watching = false;
    m_cmds.clear();
}

void SpotifyService::bumpRevisionLocked() {
    m_revision.fetch_add(1, std::memory_order_relaxed);
}

void SpotifyService::loadDisk() {
    std::ifstream in(kConfigPath);
    if (!in.is_open()) return;
    try {
        auto j = nlohmann::json::parse(in);
        std::lock_guard<std::mutex> lk(m_mutex);
        m_clientId = trimAscii(j.value("client_id", std::string{}));
        m_refreshToken = j.value("refresh_token", std::string{});
        m_accessToken = j.value("access_token", std::string{});
        m_expiresEpochSec = j.value("expires_at", static_cast<int64_t>(0));
        bumpRevisionLocked();
    } catch (...) {}
}

void SpotifyService::saveDiskLocked() const {
    std::error_code ec;
    fs::create_directories("sdmc:/switch/ChrysalisNX", ec);
    nlohmann::json j{
        {"client_id", m_clientId},
        {"refresh_token", m_refreshToken},
        {"access_token", m_accessToken},
        {"expires_at", m_expiresEpochSec},
    };
    const std::string tmp = std::string(kConfigPath) + ".tmp";
    std::ofstream out(tmp, std::ios::trunc);
    if (!out.is_open()) return;
    out << j.dump(2) << '\n';
    out.flush();
    const bool good = out.good();
    out.close();
    if (!good) {
        fs::remove(tmp, ec);
        return;
    }
    fs::remove(kConfigPath, ec);
    ec.clear();
    fs::rename(tmp, kConfigPath, ec);
    if (!ec) {
        switchu::commitSdCard("chrysalis_spotify");
    }
}

void SpotifyService::setWatching(bool on) {
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (on && !m_watching) {
            m_nextPollMs = 0;
            if (!m_libraryLoaded && !m_refreshToken.empty()) {
                m_cmds.push_back({CmdKind::RefreshLibrary, 0, {}});
                m_cmds.push_back({CmdKind::RefreshDevices, 0, {}});
            }
        }
        m_watching = on;
    }
    m_cv.notify_all();
}

void SpotifyService::setSleeping(bool sleeping) {
    m_sleeping.store(sleeping, std::memory_order_release);
    if (sleeping) {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (m_loginState == SpotifyLoginState::Waiting) {
            m_loginState = SpotifyLoginState::Idle;
            m_loginUrl.clear();
            bumpRevisionLocked();
        }
    } else {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_nextPollMs = 0;
    }
    m_cv.notify_all();
}

bool SpotifyService::signedIn() const {
    std::lock_guard<std::mutex> lk(m_mutex);
    return !m_refreshToken.empty();
}

void SpotifyService::refreshSnapshot(SpotifySnapshot& out, uint64_t& inOutRev) const {
    const uint64_t cur = m_revision.load(std::memory_order_relaxed);
    if (cur == inOutRev) return;
    std::lock_guard<std::mutex> lk(m_mutex);
    out.signedIn       = !m_refreshToken.empty();
    out.clientId       = m_clientId;
    out.loginState     = m_loginState;
    out.loginUrl       = m_loginUrl;
    out.loginStatus    = m_loginStatus;
    out.loginError     = m_loginError;
    out.now            = m_now;
    out.playlists      = m_playlists;
    out.recent         = m_recent;
    out.searchResults  = m_searchResults;
    out.searchQuery    = m_searchQuery;
    out.searchLoading  = m_searchLoading;
    out.libraryLoading = m_libraryLoading;
    out.devices        = m_devices;
    out.statusText     = m_statusText;
    out.errorText      = m_errorText;
    out.revision       = m_revision.load(std::memory_order_relaxed);
    inOutRev           = out.revision;
}

SpotifyNowPlaying SpotifyService::nowPlayingSummary() const {
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_now;
}

void SpotifyService::setClientId(const std::string& clientId) {
    const std::string clean = trimAscii(clientId);
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (clean == m_clientId) return;
        m_clientId = clean;
        m_refreshToken.clear();
        m_accessToken.clear();
        m_expiresEpochSec = 0;
        m_now = {};
        m_playlists.clear();
        m_recent.clear();
        m_devices.clear();
        m_libraryLoaded = false;
        saveDiskLocked();
        bumpRevisionLocked();
    }
    m_cv.notify_all();
}

std::string SpotifyService::beginQrLogin(std::string& outErr) {
    initialize();
    const std::string ip = querySwitchLanIp();
    if (ip.empty()) {
        outErr = "Connect your Switch to Wi-Fi first.";
        return {};
    }
    std::lock_guard<std::mutex> lk(m_mutex);
    if (m_loginServerFd < 0 && !openLoginServer()) {
        outErr = "Could not start local login server (port 8955 busy).";
        return {};
    }
    m_pkceVerifier = randomAlnum(64);
    m_oauthState   = randomAlnum(20);
    m_authCode.clear();
    m_loginError.clear();
    m_loginUrl    = "http://" + ip + ":" + std::to_string(kLoginPort) + "/";
    m_loginStatus = "Scan QR on your phone (same Wi-Fi) to authorize Spotify";
    m_loginState  = SpotifyLoginState::Waiting;
    bumpRevisionLocked();
    m_cv.notify_all();
    return m_loginUrl;
}

void SpotifyService::submitCallbackInput(const std::string& rawInput) {
    std::string err;
    std::string code = extractCodeFromUserInput(rawInput, err);
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (!code.empty() && !m_clientId.empty() && !m_pkceVerifier.empty()) {
            m_authCode = std::move(code);
            m_loginError.clear();
            m_loginStatus = "Exchanging Spotify token...";
            m_loginState = SpotifyLoginState::Exchanging;
        } else {
            m_loginError = !err.empty() ? ("Spotify denied: " + err)
                                        : "Could not find authorization code in pasted URL.";
            m_loginState = SpotifyLoginState::Failed;
        }
        bumpRevisionLocked();
    }
    m_cv.notify_all();
}

void SpotifyService::cancelQrLogin() {
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (m_loginState == SpotifyLoginState::Waiting || m_loginState == SpotifyLoginState::Failed) {
            m_loginState = SpotifyLoginState::Idle;
            m_loginUrl.clear();
            m_loginStatus.clear();
            m_loginError.clear();
            bumpRevisionLocked();
        }
    }
    m_cv.notify_all();
}

void SpotifyService::signOut() {
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_refreshToken.clear();
        m_accessToken.clear();
        m_expiresEpochSec = 0;
        m_now = {};
        m_playlists.clear();
        m_recent.clear();
        m_searchResults.clear();
        m_devices.clear();
        m_libraryLoaded = false;
        m_coverForUrl.clear();
        m_decodedCover = {};
        m_hasNewCover = false;
        m_errorText.clear();
        m_statusText = "Signed out of Spotify";
        m_loginState = SpotifyLoginState::Idle;
        saveDiskLocked();
        bumpRevisionLocked();
    }
    m_cv.notify_all();
}

void SpotifyService::togglePlayPause() {
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_now.playing = !m_now.playing;
        m_now.sampledAtMs = steadyNowMs();
        m_cmds.push_back({CmdKind::PlayPause, m_now.playing ? 1 : 0, {}});
        bumpRevisionLocked();
    }
    m_cv.notify_all();
}

void SpotifyService::nextTrack() {
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_cmds.push_back({CmdKind::Next, 0, {}});
    }
    m_cv.notify_all();
}

void SpotifyService::prevTrack() {
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_cmds.push_back({CmdKind::Previous, 0, {}});
    }
    m_cv.notify_all();
}

void SpotifyService::toggleShuffle() {
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_now.shuffle = !m_now.shuffle;
        m_cmds.push_back({CmdKind::Shuffle, m_now.shuffle ? 1 : 0, {}});
        bumpRevisionLocked();
    }
    m_cv.notify_all();
}

void SpotifyService::cycleRepeat() {
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_now.repeat = (m_now.repeat + 1) % 3;
        m_cmds.push_back({CmdKind::Repeat, m_now.repeat, {}});
        bumpRevisionLocked();
    }
    m_cv.notify_all();
}

void SpotifyService::seekTo(uint32_t ms) {
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_now.progressMs = ms;
        m_now.sampledAtMs = steadyNowMs();
        // Coalesce pending seek commands
        for (auto it = m_cmds.begin(); it != m_cmds.end();) {
            if (it->kind == CmdKind::Seek) it = m_cmds.erase(it);
            else ++it;
        }
        m_cmds.push_back({CmdKind::Seek, static_cast<int>(ms), {}});
        bumpRevisionLocked();
    }
    m_cv.notify_all();
}

void SpotifyService::setVolume(int percent) {
    percent = std::clamp(percent, 0, 100);
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_now.volume = percent;
        // Coalesce rapid slider drags into a single API call
        for (auto it = m_cmds.begin(); it != m_cmds.end();) {
            if (it->kind == CmdKind::Volume) it = m_cmds.erase(it);
            else ++it;
        }
        m_cmds.push_back({CmdKind::Volume, percent, {}});
        bumpRevisionLocked();
    }
    m_cv.notify_all();
}

void SpotifyService::playContextUri(const std::string& uri) {
    if (uri.empty()) return;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_cmds.push_back({CmdKind::PlayContext, 0, uri});
    }
    m_cv.notify_all();
}

void SpotifyService::playTrackUri(const std::string& uri) {
    if (uri.empty()) return;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_cmds.push_back({CmdKind::PlayTrack, 0, uri});
    }
    m_cv.notify_all();
}

void SpotifyService::transferToDevice(const std::string& deviceId) {
    if (deviceId.empty()) return;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_cmds.push_back({CmdKind::TransferDevice, 0, deviceId});
    }
    m_cv.notify_all();
}

void SpotifyService::requestRefreshAll() {
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_nextPollMs = 0;
        m_cmds.push_back({CmdKind::PollNow, 0, {}});
        m_cmds.push_back({CmdKind::RefreshDevices, 0, {}});
        m_cmds.push_back({CmdKind::RefreshLibrary, 0, {}});
    }
    m_cv.notify_all();
}

void SpotifyService::requestSearch(const std::string& query) {
    std::string q = trimAscii(query);
    if (q.empty()) return;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_searchQuery = q;
        m_searchLoading = true;
        m_cmds.push_back({CmdKind::SearchTracks, 0, std::move(q)});
        bumpRevisionLocked();
    }
    m_cv.notify_all();
}

std::string SpotifyService::takeError() {
    std::lock_guard<std::mutex> lk(m_mutex);
    std::string out;
    out.swap(m_pendingToastErr);
    return out;
}

bool SpotifyService::takeDecodedCover(img::DecodedImage& outImg) {
    std::lock_guard<std::mutex> lk(m_mutex);
    if (!m_hasNewCover || !m_decodedCover.valid()) return false;
    m_hasNewCover = false;
    outImg = std::move(m_decodedCover);
    m_decodedCover = {};
    return true;
}

bool SpotifyService::openLoginServer() {
    m_loginServerFd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (m_loginServerFd < 0) return false;
    int one = 1;
    ::setsockopt(m_loginServerFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kLoginPort);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (::bind(m_loginServerFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0 ||
        ::listen(m_loginServerFd, 4) < 0) {
        ::close(m_loginServerFd);
        m_loginServerFd = -1;
        return false;
    }
    return true;
}

void SpotifyService::closeLoginServer() {
    if (m_loginServerFd >= 0) {
        ::close(m_loginServerFd);
        m_loginServerFd = -1;
    }
}

void SpotifyService::serveLoginOnce() {
    if (m_loginServerFd < 0) return;
    pollfd pfd{m_loginServerFd, POLLIN, 0};
    if (::poll(&pfd, 1, 0) <= 0) return;
    const int cfd = ::accept(m_loginServerFd, nullptr, nullptr);
    if (cfd < 0) return;

    std::string req;
    char buf[1024];
    for (int i = 0; i < 20 && req.find("\r\n") == std::string::npos && req.size() < 8192; ++i) {
        pollfd q{cfd, POLLIN, 0};
        if (::poll(&q, 1, 80) <= 0) continue;
        const ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        req.append(buf, static_cast<size_t>(n));
    }

    const size_t sp1 = req.find(' ');
    const size_t sp2 = (sp1 == std::string::npos) ? std::string::npos : req.find(' ', sp1 + 1);
    const std::string target = (sp2 == std::string::npos) ? std::string("/") : req.substr(sp1 + 1, sp2 - sp1 - 1);
    const size_t qPos = target.find('?');
    const std::string path = target.substr(0, qPos);
    const std::string qs   = (qPos == std::string::npos) ? std::string{} : target.substr(qPos + 1);

    std::unique_lock<std::mutex> lk(m_mutex);
    std::string banner;
    bool isErr = false;

    if (path == "/setid") {
        const std::string id = trimAscii(queryParam(qs, "id"));
        if (isValidClientId(id)) {
            m_clientId = id;
            m_refreshToken.clear();
            m_accessToken.clear();
            m_expiresEpochSec = 0;
            saveDiskLocked();
            bumpRevisionLocked();
            banner = "Client ID saved! Now tap Open Spotify Login in Step 2.";
        } else {
            banner = "Invalid Client ID — Spotify Client IDs are exactly 32 hex characters.";
            isErr = true;
        }
    } else if (path == "/finish" || path == "/callback") {
        std::string raw = (path == "/finish") ? queryParam(qs, "input") : ("?" + qs);
        std::string errStr;
        std::string code = extractCodeFromUserInput(raw, errStr);
        if (!code.empty() && !m_clientId.empty()) {
            m_authCode = std::move(code);
            m_loginError.clear();
            m_loginStatus = "Exchanging Spotify token...";
            m_loginState = SpotifyLoginState::Exchanging;
            bumpRevisionLocked();
            lk.unlock();
            sendHtml(cfd,
                "<!doctype html><html><head><meta charset=utf-8><meta name=viewport content='width=device-width'>"
                "<title>Chrysalis-NX • Connected</title></head>"
                "<body style='font-family:sans-serif;background:#0e1217;color:#eef2f7;text-align:center;padding:48px 20px'>"
                "<h2 style='color:#1ed760'>Spotify Connected!</h2>"
                "<p>You can close this page and return to your Nintendo Switch.</p></body></html>");
            ::close(cfd);
            m_cv.notify_all();
            return;
        }
        banner = !errStr.empty() ? ("Spotify returned error: " + errStr)
                                 : "Could not read code= from that URL. Copy the full address bar after clicking Agree.";
        isErr = true;
    }

    const std::string cid = m_clientId;
    const std::string authUrl = (!cid.empty() && !m_pkceVerifier.empty())
                                    ? buildAuthorizeUrl(cid, m_pkceVerifier, m_oauthState)
                                    : std::string{};
    lk.unlock();

    sendHtml(cfd, buildLoginHtml(cid, authUrl, banner, isErr));
    ::close(cfd);
}

long SpotifyService::httpRequest(void* curlHandle, const char* method, const std::string& url,
                                 const std::string& body, const std::vector<std::string>& headers,
                                 std::string& outBody) const {
    outBody.clear();
    CURL* curl = static_cast<CURL*>(curlHandle);
    if (!curl || url.empty() || m_stop.load()) return 0;

    curl_easy_reset(curl);
    curl_slist* list = nullptr;
    for (const auto& h : headers) {
        list = curl_slist_append(list, h.c_str());
    }

    struct Guard {
        CURL* c;
        curl_slist* l;
        ~Guard() {
            if (c) curl_easy_reset(c);
            if (l) curl_slist_free_all(l);
        }
    } guard{curl, list};

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    if (list) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, list);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Chrysalis-NX/2.1.1");
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl, CURLOPT_MAXCONNECTS, 4L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 4L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 16L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 250L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 10L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlWriteStr);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &outBody);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, const_cast<std::atomic<bool>*>(&m_stop));
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
        +[](void* p, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
            auto* stop = static_cast<std::atomic<bool>*>(p);
            return (stop && stop->load(std::memory_order_relaxed)) ? 1 : 0;
        });

    if (std::strcmp(method, "GET") != 0) {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
    }

    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    auto resetCb = [&outBody]() { outBody.clear(); };
    CURLcode rc = switchu::tls::perform(
        curl, url, switchu::tls::kHomeCerts, resetCb,
        [this]() { return m_stop.load(std::memory_order_relaxed); });
    if (rc != CURLE_OK && isTlsFailure(rc) && !m_stop.load()) {
        outBody.clear();
        curl_easy_setopt(curl, CURLOPT_CAINFO, static_cast<const char*>(nullptr));
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
        rc = curl_easy_perform(curl);
    }
    long status = 0;
    if (rc == CURLE_OK) {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    }
    return status;
}

void SpotifyService::exchangeAuthCode(void* curlHandle) {
    std::string clientId, code, verifier;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        clientId = m_clientId;
        code     = m_authCode;
        verifier = m_pkceVerifier;
    }
    const std::string form =
        "grant_type=authorization_code&code=" + urlEncode(code) +
        "&redirect_uri=" + urlEncode(kDefaultRedirect) +
        "&client_id=" + urlEncode(clientId) +
        "&code_verifier=" + urlEncode(verifier);

    std::string out;
    const long st = httpRequest(curlHandle, "POST", "https://accounts.spotify.com/api/token",
                                form, {"Content-Type: application/x-www-form-urlencoded"}, out);
    std::lock_guard<std::mutex> lk(m_mutex);
    try {
        auto j = nlohmann::json::parse(out);
        if (st == 200 && j.contains("access_token") && j.contains("refresh_token")) {
            m_accessToken     = j.value("access_token", std::string{});
            m_refreshToken    = j.value("refresh_token", std::string{});
            const int64_t now = static_cast<int64_t>(chrysalis::clock::nowUtcSec());
            m_expiresEpochSec = now + j.value("expires_in", 3600) - 60;
            m_loginState      = SpotifyLoginState::Done;
            m_loginUrl.clear();
            m_loginError.clear();
            m_loginStatus     = "Signed in to Spotify!";
            m_statusText      = "Connected to Spotify";
            m_errorText.clear();
            m_nextPollMs      = 0;
            m_libraryLoaded   = false;
            m_cmds.push_back({CmdKind::RefreshDevices, 0, {}});
            m_cmds.push_back({CmdKind::RefreshLibrary, 0, {}});
            saveDiskLocked();
            bumpRevisionLocked();
            return;
        }
        m_loginError = "Spotify refused sign-in: " +
                       j.value("error_description", j.value("error", std::string("HTTP " + std::to_string(st))));
    } catch (...) {
        m_loginError = st ? ("Spotify token error (HTTP " + std::to_string(st) + ")")
                          : "Could not reach accounts.spotify.com";
    }
    m_loginState = SpotifyLoginState::Failed;
    bumpRevisionLocked();
}

bool SpotifyService::refreshAccessToken(void* curlHandle) {
    std::string clientId, refreshTok;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        clientId   = m_clientId;
        refreshTok = m_refreshToken;
    }
    if (clientId.empty() || refreshTok.empty()) return false;

    const std::string form =
        "grant_type=refresh_token&refresh_token=" + urlEncode(refreshTok) +
        "&client_id=" + urlEncode(clientId);

    std::string out;
    const long st = httpRequest(curlHandle, "POST", "https://accounts.spotify.com/api/token",
                                form, {"Content-Type: application/x-www-form-urlencoded"}, out);
    std::lock_guard<std::mutex> lk(m_mutex);
    try {
        auto j = nlohmann::json::parse(out);
        if (st == 200 && j.contains("access_token")) {
            m_accessToken = j.value("access_token", std::string{});
            if (j.contains("refresh_token") && j["refresh_token"].is_string() &&
                !j["refresh_token"].get<std::string>().empty()) {
                m_refreshToken = j["refresh_token"].get<std::string>();
            }
            const int64_t now = static_cast<int64_t>(chrysalis::clock::nowUtcSec());
            m_expiresEpochSec = now + j.value("expires_in", 3600) - 60;
            saveDiskLocked();
            return true;
        }
        if (st == 400 && j.value("error", std::string{}) == "invalid_grant") {
            m_refreshToken.clear();
            m_accessToken.clear();
            m_expiresEpochSec = 0;
            m_errorText = "Spotify session expired — please sign in again.";
            saveDiskLocked();
            bumpRevisionLocked();
        }
    } catch (...) {}
    return false;
}

long SpotifyService::spotifyApi(void* curlHandle, const char* method, const std::string& path,
                                const std::string& jsonBody, std::string& outBody) {
    for (int attempt = 0; attempt < 2; ++attempt) {
        std::string access;
        bool needRefresh = false;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            access = m_accessToken;
            const int64_t now = static_cast<int64_t>(chrysalis::clock::nowUtcSec());
            needRefresh = access.empty() || now >= m_expiresEpochSec;
        }
        if (needRefresh && !refreshAccessToken(curlHandle)) return 0;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            access = m_accessToken;
        }
        std::vector<std::string> hdrs;
        hdrs.push_back("Authorization: Bearer " + access);
        if (!jsonBody.empty()) {
            hdrs.push_back("Content-Type: application/json");
        } else if (std::strcmp(method, "GET") != 0) {
            hdrs.push_back("Content-Type:");
        }
        const long st = httpRequest(curlHandle, method, "https://api.spotify.com/v1" + path,
                                    jsonBody, hdrs, outBody);
        if (st != 401) return st;
        std::lock_guard<std::mutex> lk(m_mutex);
        m_expiresEpochSec = 0;
    }
    return 401;
}

void SpotifyService::pollPlayback(void* curlHandle) {
    std::string out;
    const long st = spotifyApi(curlHandle, "GET", "/me/player?additional_types=episode", "", out);
    SpotifyNowPlaying np;
    np.sampledAtMs = steadyNowMs();

    if (st == 200 && !out.empty()) {
        try {
            auto j = nlohmann::json::parse(out);
            np.active     = true;
            np.playing    = j.value("is_playing", false);
            np.shuffle    = j.value("shuffle_state", false);
            const std::string rep = j.value("repeat_state", std::string("off"));
            np.repeat     = (rep == "track") ? 2 : (rep == "context" ? 1 : 0);
            np.progressMs = static_cast<uint32_t>(std::max(0, j.value("progress_ms", 0)));
            if (j.contains("device") && j["device"].is_object()) {
                np.deviceName = j["device"].value("name", std::string{});
                np.deviceId   = j["device"].value("id", std::string{});
                if (j["device"].contains("volume_percent") && j["device"]["volume_percent"].is_number()) {
                    np.volume = std::clamp(j["device"]["volume_percent"].get<int>(), 0, 100);
                }
            }
            if (j.contains("item") && j["item"].is_object()) {
                const auto& item = j["item"];
                np.track      = item.value("name", std::string{});
                np.durationMs = static_cast<uint32_t>(std::max(0, item.value("duration_ms", 0)));
                if (item.contains("artists") && item["artists"].is_array()) {
                    for (const auto& a : item["artists"]) {
                        const std::string nm = a.value("name", std::string{});
                        if (!nm.empty()) {
                            if (!np.artist.empty()) np.artist += ", ";
                            np.artist += nm;
                        }
                    }
                }
                const nlohmann::json* imgs = nullptr;
                if (item.contains("album") && item["album"].is_object()) {
                    np.album = item["album"].value("name", std::string{});
                    if (item["album"].contains("images")) imgs = &item["album"]["images"];
                } else if (item.contains("show") && item["show"].is_object()) {
                    if (np.artist.empty()) np.artist = item["show"].value("name", std::string{});
                    if (item["show"].contains("images")) imgs = &item["show"]["images"];
                }
                if (imgs && imgs->is_array()) {
                    for (const auto& im : *imgs) {
                        const std::string u = im.value("url", std::string{});
                        if (!u.empty() && (np.coverUrl.empty() || im.value("width", 0) >= 250)) {
                            np.coverUrl = u;
                        }
                    }
                }
            }
        } catch (...) {
            np.active = false;
        }
    }

    std::string coverToFetch;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (st == 0 || st == 401) {
            m_now.sampledAtMs = np.sampledAtMs;
            return;
        }
        m_now = np;
        if (st == 204) {
            m_statusText = "No active Spotify device — open Spotify on phone or PC";
        } else if (np.active) {
            m_statusText = np.deviceName.empty() ? "Spotify Connect active"
                                                 : ("Playing on " + np.deviceName);
            m_errorText.clear();
        }
        if (!np.coverUrl.empty() && np.coverUrl != m_coverForUrl) {
            m_coverForUrl = np.coverUrl;
            coverToFetch = np.coverUrl;
        }
        bumpRevisionLocked();
    }

    if (!coverToFetch.empty() && !m_stop.load()) {
        std::string imgBytes;
        if (httpRequest(curlHandle, "GET", coverToFetch, "", {}, imgBytes) == 200 && imgBytes.size() >= 32) {
            img::DecodedImage dec = img::decodeMemory(
                reinterpret_cast<const uint8_t*>(imgBytes.data()), imgBytes.size(), 300);
            if (dec.valid()) {
                std::lock_guard<std::mutex> lk(m_mutex);
                m_decodedCover = std::move(dec);
                m_hasNewCover = true;
                bumpRevisionLocked();
            }
        }
    }
}

void SpotifyService::fetchDevices(void* curlHandle) {
    std::string out;
    if (spotifyApi(curlHandle, "GET", "/me/player/devices", "", out) != 200) return;
    std::vector<SpotifyDevice> list;
    try {
        auto j = nlohmann::json::parse(out);
        if (j.contains("devices") && j["devices"].is_array()) {
            for (const auto& d : j["devices"]) {
                if (!d.is_object()) continue;
                SpotifyDevice dev;
                dev.id     = d.value("id", std::string{});
                dev.name   = d.value("name", std::string("Device"));
                dev.type   = d.value("type", std::string{});
                dev.active = d.value("is_active", false);
                if (d.contains("volume_percent") && d["volume_percent"].is_number()) {
                    dev.volume = std::clamp(d["volume_percent"].get<int>(), 0, 100);
                }
                if (!dev.id.empty()) list.push_back(std::move(dev));
            }
        }
    } catch (...) {}

    std::lock_guard<std::mutex> lk(m_mutex);
    m_devices = std::move(list);
    bumpRevisionLocked();
}

void SpotifyService::fetchLibrary(void* curlHandle) {
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_libraryLoading = true;
        bumpRevisionLocked();
    }

    // 1. User Playlists
    std::vector<SpotifyPlaylist> pls;
    {
        std::string out;
        if (spotifyApi(curlHandle, "GET", "/me/playlists?limit=25", "", out) == 200) {
            try {
                auto j = nlohmann::json::parse(out);
                if (j.contains("items") && j["items"].is_array()) {
                    for (const auto& it : j["items"]) {
                        if (!it.is_object()) continue;
                        SpotifyPlaylist pl;
                        pl.id   = it.value("id", std::string{});
                        pl.uri  = it.value("uri", std::string{});
                        pl.name = it.value("name", std::string{});
                        if (it.contains("owner") && it["owner"].is_object()) {
                            pl.owner = it["owner"].value("display_name", std::string{});
                        }
                        if (it.contains("tracks") && it["tracks"].is_object()) {
                            pl.trackCount = it["tracks"].value("total", 0);
                        }
                        if (it.contains("images") && it["images"].is_array() && !it["images"].empty()) {
                            pl.imageUrl = it["images"][0].value("url", std::string{});
                        }
                        if (!pl.uri.empty() && !pl.name.empty()) pls.push_back(std::move(pl));
                    }
                }
            } catch (...) {}
        }
    }

    // 2. Recently Played
    std::vector<SpotifyTrackItem> rec;
    {
        std::string out;
        if (spotifyApi(curlHandle, "GET", "/me/player/recently-played?limit=25", "", out) == 200) {
            try {
                auto j = nlohmann::json::parse(out);
                if (j.contains("items") && j["items"].is_array()) {
                    for (const auto& row : j["items"]) {
                        if (!row.is_object() || !row.contains("track") || !row["track"].is_object()) continue;
                        const auto& tr = row["track"];
                        SpotifyTrackItem item;
                        item.id         = tr.value("id", std::string{});
                        item.uri        = tr.value("uri", std::string{});
                        item.title      = tr.value("name", std::string{});
                        item.durationMs = static_cast<uint32_t>(std::max(0, tr.value("duration_ms", 0)));
                        if (tr.contains("artists") && tr["artists"].is_array()) {
                            for (const auto& a : tr["artists"]) {
                                const std::string nm = a.value("name", std::string{});
                                if (!nm.empty()) {
                                    if (!item.artist.empty()) item.artist += ", ";
                                    item.artist += nm;
                                }
                            }
                        }
                        if (tr.contains("album") && tr["album"].is_object()) {
                            item.album = tr["album"].value("name", std::string{});
                            if (tr["album"].contains("images") && tr["album"]["images"].is_array() &&
                                !tr["album"]["images"].empty()) {
                                item.imageUrl = tr["album"]["images"].back().value("url", std::string{});
                            }
                        }
                        if (!item.uri.empty() && !item.title.empty()) rec.push_back(std::move(item));
                    }
                }
            } catch (...) {}
        }
    }

    std::lock_guard<std::mutex> lk(m_mutex);
    m_playlists = std::move(pls);
    m_recent    = std::move(rec);
    m_libraryLoaded  = true;
    m_libraryLoading = false;
    bumpRevisionLocked();
}

void SpotifyService::searchTracks(void* curlHandle, const std::string& query) {
    std::vector<SpotifyTrackItem> found;
    std::string out;
    const long st = spotifyApi(curlHandle, "GET",
                               "/search?type=track&limit=20&q=" + urlEncode(query), "", out);
    if (st == 200) {
        try {
            auto j = nlohmann::json::parse(out);
            if (j.contains("tracks") && j["tracks"].is_object() &&
                j["tracks"].contains("items") && j["tracks"]["items"].is_array()) {
                for (const auto& tr : j["tracks"]["items"]) {
                    if (!tr.is_object()) continue;
                    SpotifyTrackItem item;
                    item.id         = tr.value("id", std::string{});
                    item.uri        = tr.value("uri", std::string{});
                    item.title      = tr.value("name", std::string{});
                    item.durationMs = static_cast<uint32_t>(std::max(0, tr.value("duration_ms", 0)));
                    if (tr.contains("artists") && tr["artists"].is_array()) {
                        for (const auto& a : tr["artists"]) {
                            const std::string nm = a.value("name", std::string{});
                            if (!nm.empty()) {
                                if (!item.artist.empty()) item.artist += ", ";
                                item.artist += nm;
                            }
                        }
                    }
                    if (tr.contains("album") && tr["album"].is_object()) {
                        item.album = tr["album"].value("name", std::string{});
                        if (tr["album"].contains("images") && tr["album"]["images"].is_array() &&
                            !tr["album"]["images"].empty()) {
                            item.imageUrl = tr["album"]["images"].back().value("url", std::string{});
                        }
                    }
                    if (!item.uri.empty() && !item.title.empty()) found.push_back(std::move(item));
                }
            }
        } catch (...) {}
    }

    std::lock_guard<std::mutex> lk(m_mutex);
    m_searchResults = std::move(found);
    m_searchLoading = false;
    bumpRevisionLocked();
}

void SpotifyService::executeCommand(void* curlHandle, const Command& cmd) {
    if (cmd.kind == CmdKind::PollNow) {
        pollPlayback(curlHandle);
        return;
    }
    if (cmd.kind == CmdKind::RefreshDevices) {
        fetchDevices(curlHandle);
        return;
    }
    if (cmd.kind == CmdKind::RefreshLibrary) {
        fetchLibrary(curlHandle);
        return;
    }
    if (cmd.kind == CmdKind::SearchTracks) {
        searchTracks(curlHandle, cmd.strArg);
        return;
    }

    std::string out;
    long st = 0;
    switch (cmd.kind) {
        case CmdKind::PlayPause:
            st = spotifyApi(curlHandle, "PUT", cmd.intArg ? "/me/player/play" : "/me/player/pause", "", out);
            break;
        case CmdKind::Next:
            st = spotifyApi(curlHandle, "POST", "/me/player/next", "", out);
            break;
        case CmdKind::Previous:
            st = spotifyApi(curlHandle, "POST", "/me/player/previous", "", out);
            break;
        case CmdKind::Shuffle:
            st = spotifyApi(curlHandle, "PUT",
                            std::string("/me/player/shuffle?state=") + (cmd.intArg ? "true" : "false"), "", out);
            break;
        case CmdKind::Repeat: {
            const char* mode = (cmd.intArg == 2) ? "track" : (cmd.intArg == 1 ? "context" : "off");
            st = spotifyApi(curlHandle, "PUT", std::string("/me/player/repeat?state=") + mode, "", out);
            break;
        }
        case CmdKind::Seek:
            st = spotifyApi(curlHandle, "PUT", "/me/player/seek?position_ms=" + std::to_string(cmd.intArg), "", out);
            break;
        case CmdKind::Volume:
            st = spotifyApi(curlHandle, "PUT", "/me/player/volume?volume_percent=" + std::to_string(cmd.intArg), "", out);
            break;
        case CmdKind::PlayContext: {
            nlohmann::json body{{"context_uri", cmd.strArg}};
            st = spotifyApi(curlHandle, "PUT", "/me/player/play", body.dump(), out);
            break;
        }
        case CmdKind::PlayTrack: {
            nlohmann::json body{{"uris", nlohmann::json::array({cmd.strArg})}};
            st = spotifyApi(curlHandle, "PUT", "/me/player/play", body.dump(), out);
            break;
        }
        case CmdKind::TransferDevice: {
            nlohmann::json body{{"device_ids", nlohmann::json::array({cmd.strArg})}, {"play", true}};
            st = spotifyApi(curlHandle, "PUT", "/me/player", body.dump(), out);
            if (st >= 200 && st < 300) fetchDevices(curlHandle);
            break;
        }
        default:
            break;
    }

    std::lock_guard<std::mutex> lk(m_mutex);
    if (st == 403) {
        m_errorText = "Spotify Premium is required for remote playback controls.";
        m_pendingToastErr = m_errorText;
    } else if (st == 404) {
        m_errorText = "No active Spotify device — open Spotify on your phone or PC first.";
        m_pendingToastErr = m_errorText;
    } else if (st == 0) {
        m_errorText = "Could not reach Spotify (check Wi-Fi).";
        m_pendingToastErr = m_errorText;
    } else if (st >= 200 && st < 300) {
        m_errorText.clear();
    }
    m_nextPollMs = steadyNowMs() + 450;
    bumpRevisionLocked();
}

void SpotifyService::workerLoop() {
    moveToWorkerCores();
    CURL* curl = nullptr;
    struct CurlCleanup {
        CURL*& c;
        ~CurlCleanup() {
            if (c) {
                curl_easy_cleanup(c);
                c = nullptr;
            }
        }
    } guard{curl};

    while (!m_stop.load()) {
        SpotifyLoginState lstate = SpotifyLoginState::Idle;
        bool watching = false;
        bool isSignedIn = false;
        bool pollDue = false;
        bool devicesDue = false;
        bool hasCmd = false;
        Command cmd;

        {
            std::unique_lock<std::mutex> lk(m_mutex);
            const auto waitMs = (m_loginState == SpotifyLoginState::Waiting)
                                    ? std::chrono::milliseconds(60)
                                    : (m_watching && !m_sleeping.load()
                                           ? std::chrono::milliseconds(250)
                                           : std::chrono::milliseconds(1500));
            m_cv.wait_for(lk, waitMs, [this]() {
                if (m_stop.load()) return true;
                if (m_sleeping.load()) return false;
                return !m_cmds.empty() || m_loginState == SpotifyLoginState::Exchanging ||
                       (m_watching && !m_refreshToken.empty() && m_nextPollMs == 0);
            });
            if (m_stop.load()) break;

            if (m_loginServerFd >= 0 &&
                m_loginState != SpotifyLoginState::Waiting &&
                m_loginState != SpotifyLoginState::Exchanging) {
                closeLoginServer();
            }

            if (m_sleeping.load()) {
                continue;
            }

            lstate     = m_loginState;
            watching   = m_watching;
            isSignedIn = !m_refreshToken.empty();
            const int64_t nowMs = steadyNowMs();
            pollDue    = watching && isSignedIn && (nowMs >= m_nextPollMs);
            devicesDue = watching && isSignedIn && (nowMs >= m_nextDevicesMs);
            if (!m_cmds.empty()) {
                cmd = std::move(m_cmds.front());
                m_cmds.pop_front();
                hasCmd = true;
            }
        }

        if (lstate == SpotifyLoginState::Waiting) {
            serveLoginOnce();
        }
        if (lstate == SpotifyLoginState::Exchanging) {
            if (!curl) curl = curl_easy_init();
            exchangeAuthCode(curl);
            continue;
        }
        if (hasCmd && isSignedIn) {
            if (!curl) curl = curl_easy_init();
            executeCommand(curl, cmd);
            continue;
        }
        if (pollDue) {
            if (!curl) curl = curl_easy_init();
            {
                std::lock_guard<std::mutex> lk(m_mutex);
                m_nextPollMs = steadyNowMs() + 3000;
            }
            pollPlayback(curl);
        }
        if (devicesDue) {
            if (!curl) curl = curl_easy_init();
            {
                std::lock_guard<std::mutex> lk(m_mutex);
                m_nextDevicesMs = steadyNowMs() + 12000;
            }
            fetchDevices(curl);
        }
    }
}

} // namespace chrysalis
