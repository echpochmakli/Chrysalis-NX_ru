#pragma once
// Discord: "Playing <game>" on your profile, with the game's icon and how long, while a game runs.
// CardsNX's Settings > Internet turns it on (sdmc:/config/CardsNX/presence.json). HOME's own Discord
// connection stops during games, so this one lives here, in the daemon, which keeps running: it signs
// in with the HomeNX Discord account when a game starts and signs out when it closes, and Discord then
// takes the status away. It keeps nothing it doesn't need: the first message (megabytes for an
// account in many servers) and anything big are skipped as they arrive. Off unless turned on: setting
// a status from a user account is automating it, which Discord's rules don't allow.
#include <switch.h>
#include "menu_launcher.hpp"

#include <malloc.h>
#include <reent.h>

#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <switchu/control_cache.hpp>
#include <switchu/file_log.hpp>
#include <switchu/tls_roots.hpp>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <map>
#include <mutex>
#include <new>
#include <string>
#include <vector>

#include <cctype>
#include <sys/stat.h>

namespace switchu::daemon::presence {
namespace detail {

// Optional Discord Developer Portal application ID for Rich Presence art assets.
// Empty by default (clean "Playing <game> on Nintendo Switch" status without third-party assets).
// Users may optionally configure "discord_rpc_app_id" in config.json.
inline constexpr const char* kAppId = "";
inline constexpr const char* kUserAgent =
    "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/134.0.0.0 Safari/537.36";
inline constexpr size_t kKeep = 16 * 1024; // messages bigger than this are skipped, never stored

inline Thread g_thread;
inline UEvent g_wakeEvent{};
inline bool g_wakeEventInit = false;
inline std::atomic<bool> g_run{false};
inline std::atomic<bool> g_cfgDirty{true};
inline std::atomic<bool> g_sdRemoved{false};
inline bool g_started = false;
inline time_t g_lastCheckedCfgMtime = 0;
inline off_t g_lastCheckedCfgSize = -1;
inline time_t g_lastCheckedDiscMtime = 0;
inline off_t g_lastCheckedDiscSize = -1;
inline bool g_lastCheckedRecovery = false;
inline bool g_mtimeInitialized = false;
inline std::atomic<long long> g_discordEpochOffsetMs{0}; // (Discord server UTC ms - monotonic tick ms)
inline std::atomic<uint64_t>  g_activeDonorTid{0};       // Non-zero while Full-RAM homebrew/port/Tico borrows a donor TID

inline std::string readActiveFullRamTitle() {
    if (g_sdRemoved.load(std::memory_order_acquire)) return {};
    std::FILE* f = std::fopen("sdmc:/switch/ChrysalisNX/cache/active_fullram.txt", "rb");
    if (!f) return {};
    char line1[512]{}, line2[512]{};
    const bool ok1 = (std::fgets(line1, sizeof(line1), f) != nullptr);
    const bool ok2 = ok1 && (std::fgets(line2, sizeof(line2), f) != nullptr);
    std::fclose(f);
    if (!ok2) return {};
    std::string t(line2);
    while (!t.empty() && (t.back() == '\n' || t.back() == '\r' || t.back() == ' ')) t.pop_back();
    return t;
}

inline int abortIfStopped(void*, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    return g_run.load(std::memory_order_acquire) ? 0 : 1;
}

inline void ensureWakeEvent() {
    if (!g_wakeEventInit) {
        ueventCreate(&g_wakeEvent, true);
        g_wakeEventInit = true;
    }
}

inline void waitAbortableMs(u64 ms) {
    if (!g_run.load(std::memory_order_acquire))
        return;
    ensureWakeEvent();
    const u64 timeoutNs = (ms == UINT64_MAX) ? UINT64_MAX : (ms * 1'000'000ULL);
    waitSingle(waiterForUEvent(&g_wakeEvent), timeoutNs);
}

inline void sleepAbortableMs(u64 ms) {
    waitAbortableMs(ms);
}

inline u64 monotonicMs() {
    return armTicksToNs(armGetSystemTick()) / 1'000'000ULL;
}

// Daemon intentionally does not hold timeInitialize() open permanently, so std::time(nullptr)
// stays near 1970-01-01. Query Horizon's clock on-demand via ScopedTimeSession.
inline long long horizonUtcSec() {
    constexpr u64 kMinValidUtc = 1577836800ULL; // 2020-01-01 00:00:00 UTC
    u64 sec = 0;
    {
        switchu::daemon::ScopedTimeSession timeGuard;
        if (timeGuard.active) {
            if (R_SUCCEEDED(timeGetCurrentTime(TimeType_NetworkSystemClock, &sec)) && sec >= kMinValidUtc)
                return static_cast<long long>(sec);
            if (R_SUCCEEDED(timeGetCurrentTime(TimeType_UserSystemClock, &sec)) && sec >= kMinValidUtc)
                return static_cast<long long>(sec);
            if (R_SUCCEEDED(timeGetCurrentTime(TimeType_LocalSystemClock, &sec)) && sec >= kMinValidUtc)
                return static_cast<long long>(sec);
        }
    }
    const long long fallback = static_cast<long long>(std::time(nullptr));
    return fallback >= static_cast<long long>(kMinValidUtc) ? fallback : 0;
}

inline size_t captureDateHeader(char* buf, size_t size, size_t nitems, void*) {
    const size_t total = size * nitems;
    if (total > 6 && (buf[0] == 'D' || buf[0] == 'd') && (buf[1] == 'a' || buf[1] == 'A')
        && (buf[2] == 't' || buf[2] == 'T') && (buf[3] == 'e' || buf[3] == 'E') && buf[4] == ':') {
        std::string val(buf + 5, total - 5);
        while (!val.empty() && (val.back() == '\r' || val.back() == '\n' || val.back() == ' ')) val.pop_back();
        size_t s = 0;
        while (s < val.size() && val[s] == ' ') ++s;
        if (s < val.size()) {
            const time_t parsed = curl_getdate(val.c_str() + s, nullptr);
            if (parsed >= 1577836800) {
                const long long offset = static_cast<long long>(parsed) * 1000LL
                                       - static_cast<long long>(monotonicMs());
                g_discordEpochOffsetMs.store(offset, std::memory_order_release);
            }
        }
    }
    return total;
}

// Compute the exact UTC millisecond timestamp for a game launch recorded at monotonic tick `eventTickMs`.
// Prefers Discord's own HTTP Date: offset (accurate to ~1s even if Switch RTC is drifted/unsynced),
// falling back to Horizon's Network/User/Local system clock via ScopedTimeSession.
inline long long utcMsForTick(u64 eventTickMs) {
    constexpr long long kMinValidUtcMs = 1577836800000LL; // 2020-01-01 UTC
    const long long offset = g_discordEpochOffsetMs.load(std::memory_order_acquire);
    if (offset != 0) {
        const long long ts = offset + static_cast<long long>(eventTickMs);
        if (ts >= kMinValidUtcMs) return ts;
    }
    const long long nowUtcSec = horizonUtcSec();
    if (nowUtcSec > 0) {
        const u64 nowTick = monotonicMs();
        const u64 elapsedMs = (nowTick >= eventTickMs) ? (nowTick - eventTickMs) : 0ULL;
        const long long ts = nowUtcSec * 1000LL - static_cast<long long>(elapsedMs);
        if (ts >= kMinValidUtcMs) return ts;
    }
    return 0;
}

struct Config {
    bool enabled = false;
    std::string appId, token;
};

inline void plog(const char* fmt, ...) {
    if (g_sdRemoved.load(std::memory_order_acquire)) return;
    constexpr const char* kPath = "sdmc:/config/ChrysalisNX/presence.log";
    FILE* f = std::fopen(kPath, "a");
    if (!f) return;
    std::fseek(f, 0, SEEK_END);
    if (std::ftell(f) > 64 * 1024) { // (kept small: the newest only)
        std::fclose(f);
        f = std::fopen(kPath, "w");
        if (!f) return;
    }
    const u64 ms = monotonicMs();
    std::fprintf(f, "[%llu.%03llus] ",
                 static_cast<unsigned long long>(ms / 1000ULL),
                 static_cast<unsigned long long>(ms % 1000ULL));
    va_list args;
    va_start(args, fmt);
    std::vfprintf(f, fmt, args);
    va_end(args);
    std::fputc('\n', f);
    std::fclose(f);
}

inline Config readConfig() {
    Config c;
    c.enabled = false; // Strictly opt-in (off by default)
    if (g_sdRemoved.load(std::memory_order_acquire)) return c;
    // Honor Safe Mode: pause Discord Rich Presence when recovery.flag is present
    struct stat st{};
    if (stat("sdmc:/config/ChrysalisNX/recovery.flag", &st) == 0) {
        return c;
    }
    constexpr off_t kMaxJsonBytes = 256 * 1024;
    try {
        for (const char* cfgPath : {
                 "sdmc:/switch/ChrysalisNX/config.json",
                 "sdmc:/switch/ChrysalisNX/config.json.bak"}) {
            struct stat cfgSt{};
            if (stat(cfgPath, &cfgSt) != 0 || cfgSt.st_size <= 0 || cfgSt.st_size > kMaxJsonBytes)
                continue;
            std::ifstream f(cfgPath);
            if (!f) continue;
            const auto j = nlohmann::json::parse(f, nullptr, false);
            if (j.is_object()) {
                c.enabled = j.value("discord_rpc_enabled", j.value("discordRpcEnabled", false));
                c.appId = j.value("discord_rpc_app_id", j.value("discordRpcAppId", std::string()));
                break;
            }
        }
        if (!c.enabled) return c;
        if (c.appId.empty()) c.appId = kAppId;
        for (const char* discPath : {
                 "sdmc:/switch/ChrysalisNX/discord.json",
                 "sdmc:/switch/ChrysalisNX/discord.json.bak"}) {
            struct stat discSt{};
            if (stat(discPath, &discSt) != 0 || discSt.st_size <= 0 || discSt.st_size > kMaxJsonBytes)
                continue;
            std::ifstream d(discPath);
            if (!d) continue;
            const auto j = nlohmann::json::parse(d, nullptr, false);
            if (j.is_object() && j.contains("accounts") && j["accounts"].is_array()) {
                const std::string current = j.value("current", std::string());
                for (const auto& a : j["accounts"]) {
                    if (!a.is_object()) continue;
                    const std::string token = a.value("token", std::string());
                    if (!token.empty() && (c.token.empty() || a.value("id", std::string()) == current)) c.token = token;
                }
                if (!c.token.empty()) break;
            }
        }
    } catch (...) {
        c.enabled = false;
    }
    if (c.token.empty()) c.enabled = false;
    return c;
}

inline std::string jsonText(const std::string& s) {
    std::string out = "\"";
    for (unsigned char ch : s) {
        if (ch == '"' || ch == '\\') {
            out += '\\';
            out += static_cast<char>(ch);
        } else if (ch < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\u%04x", ch);
            out += buf;
        } else {
            out += static_cast<char>(ch);
        }
    }
    return out + "\"";
}

inline std::string base64(const unsigned char* d, size_t n) {
    static const char* k = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i = 0; i < n; i += 3) {
        const unsigned v = (d[i] << 16) | ((i + 1 < n ? d[i + 1] : 0) << 8) | (i + 2 < n ? d[i + 2] : 0);
        out += k[(v >> 18) & 63];
        out += k[(v >> 12) & 63];
        out += i + 1 < n ? k[(v >> 6) & 63] : '=';
        out += i + 2 < n ? k[v & 63] : '=';
    }
    return out;
}

// A number after "key": in a small JSON message (no parser needed for op, s, heartbeat_interval).
inline long long numberAfter(const std::string& s, const char* key, long long fallback) {
    const size_t at = s.find(key);
    if (at == std::string::npos) return fallback;
    const char* p = s.c_str() + at + std::strlen(key);
    while (*p == ' ' || *p == ':') ++p;
    if (*p < '0' || *p > '9') return fallback;
    return std::strtoll(p, nullptr, 10);
}

inline size_t keepText(char* data, size_t size, size_t count, void* out) {
    auto* s = static_cast<std::string*>(out);
    if (s->size() < 64 * 1024) s->append(data, std::min(size * count, 64 * 1024 - s->size()));
    return size * count;
}

// One HTTPS request to Discord's API with the account's token. Returns the body ("" if it failed).
// The daemon's malloc/free/new are Atmosphere's allocator on a 2 MB static heap (ecs.cpp) that all
// of HOME's core shares; the process's real heap (8 MB) is newlib's, which only stdio and strdup
// used. curl's buffers in the small shared heap crashed HOME, twice, with curl's own pointers
// overwritten by its request text (2026-11-28, found with symbols: Curl_hash_pick, then
// Curl_checkheaders). Everything here (curl, this thread's stack, a game's control data) takes
// newlib's heap instead: thread-safe, its own, and roomy.
inline void* nlMalloc(size_t n) { return _malloc_r(_REENT, n); }
inline void nlFree(void* p) { _free_r(_REENT, p); }
inline void* nlRealloc(void* p, size_t n) { return _realloc_r(_REENT, p, n); }
inline void* nlCalloc(size_t count, size_t n) { return _calloc_r(_REENT, count, n); }
inline char* nlStrdup(const char* text) {
    const size_t n = std::strlen(text) + 1;
    char* copy = static_cast<char*>(nlMalloc(n));
    if (copy) std::memcpy(copy, text, n);
    return copy;
}

inline std::string api(const std::string& token, const std::string& path, const std::string& post = std::string()) {
    if (!g_run.load(std::memory_order_acquire)) return {};
    CURL* c = curl_easy_init();
    if (!c) return {};
    std::string body;
    const std::string url = "https://discord.com/api/v9" + path;
    curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, ("Authorization: " + token).c_str());
    headers = curl_slist_append(headers, "Content-Type: application/json");
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(c, CURLOPT_USERAGENT, kUserAgent);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 15L);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, abortIfStopped);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, keepText);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &body);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, captureDateHeader);
    if (!post.empty()) curl_easy_setopt(c, CURLOPT_POSTFIELDS, post.c_str());
    const CURLcode rc = switchu::tls::perform(c, url, switchu::tls::kHomeCerts, [&body]() { body.clear(); });
    long status = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    plog("api %s: curl=%d http=%ld bytes=%zu", path.c_str(), static_cast<int>(rc), status, body.size());
    curl_slist_free_all(headers);
    curl_easy_cleanup(c);
    return rc == CURLE_OK && status >= 200 && status < 300 ? body : std::string();
}

// The Discord gateway, kept small: a WebSocket over curl that keeps only small messages.
class Gateway {
public:
    ~Gateway() { close(); }
    bool isOpen() const { return m_curl != nullptr; }

    bool open(const std::string& host = "gateway.discord.gg", const std::string& path = "/?v=10&encoding=json") {
        close();
        CURL* c = curl_easy_init();
        if (!c) return false;
        m_curl = c;
        const std::string target = "https://" + host + ":443/";
        curl_easy_setopt(c, CURLOPT_URL, target.c_str());
        curl_easy_setopt(c, CURLOPT_CONNECT_ONLY, 1L);
        curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT_MS, 12000L);
        curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, abortIfStopped);
        curl_easy_setopt(c, CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_1_1);
        curl_easy_setopt(c, CURLOPT_SSL_ENABLE_ALPN, 0L);
        if (!g_run.load(std::memory_order_acquire) ||
            switchu::tls::perform(c, target, switchu::tls::kHomeCerts) != CURLE_OK) {
            close();
            return false;
        }
        unsigned char key[16];
        randomGet(key, sizeof(key));
        const std::string req = "GET " + path + " HTTP/1.1\r\nHost: " + host + "\r\n"
                              + "Upgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\n"
                              + "Sec-WebSocket-Key: " + base64(key, sizeof(key)) + "\r\n"
                              + "Origin: https://" + (host == "gateway.discord.gg" ? std::string("discord.com") : host)
                              + "\r\nUser-Agent: " + kUserAgent + "\r\n\r\n";
        if (!sendAll(req.data(), req.size())) return false;
        std::string head;
        const u64 deadline = armGetSystemTick() + armNsToTicks(12'000'000'000ULL);
        char buf[1024];
        while (g_run.load(std::memory_order_acquire) && armGetSystemTick() < deadline) {
            size_t n = 0;
            const CURLcode rc = curl_easy_recv(c, buf, sizeof(buf), &n);
            if (rc == CURLE_OK && n > 0) {
                head.append(buf, n);
                const size_t end = head.find("\r\n\r\n");
                if (end == std::string::npos) {
                    if (head.size() > 16384) break;
                    continue;
                }
                if (head.compare(0, 12, "HTTP/1.1 101") != 0) break;
                feed(head.data() + end + 4, head.size() - end - 4); // (anything after it is already frames)
                return true;
            }
            if (rc != CURLE_AGAIN) break;
            svcSleepThread(5'000'000ULL);
        }
        close();
        return false;
    }

    void close() {
        if (!m_curl) return;
        if (g_run.load(std::memory_order_acquire)) {
            const unsigned char bye[2] = {0x03, 0xE8}; // 1000: done
            sendFrame(0x8, bye, 2);
        }
        curl_easy_cleanup(m_curl);
        m_curl = nullptr;
        m_have = 0;
        m_left = 0;
        m_skip = false;
        m_inCtrl = false;
        m_ctrlOp = 0;
        m_ctrlPayload.clear();
        m_message.clear();
        m_ready.clear();
    }

    bool sendText(const std::string& s) { return sendFrame(0x1, reinterpret_cast<const unsigned char*>(s.data()), s.size()); }
    bool sendText(const char* d, size_t n) { return sendFrame(0x1, reinterpret_cast<const unsigned char*>(d), n); }
    bool sendBinary(const void* d, size_t n) { return sendFrame(0x2, static_cast<const unsigned char*>(d), n); }

    // Reads what has arrived. Complete small messages go to `out`; false once the connection is gone.
    bool poll(std::vector<std::string>& out) {
        if (!m_curl) return false;
        char buf[4096];
        for (int i = 0; i < 64; ++i) {
            size_t n = 0;
            const CURLcode rc = curl_easy_recv(m_curl, buf, sizeof(buf), &n);
            if (rc == CURLE_AGAIN) break;
            if (rc != CURLE_OK || n == 0) {
                close();
                return false;
            }
            if (!feed(buf, n)) {
                close();
                return false;
            }
        }
        out.swap(m_ready);
        m_ready.clear();
        return m_curl != nullptr;
    }

private:
    bool sendAll(const char* d, size_t n) {
        const u64 deadline = armGetSystemTick() + armNsToTicks(10'000'000'000ULL);
        while (n > 0 && m_curl && g_run.load(std::memory_order_acquire)) {
            size_t sent = 0;
            const CURLcode rc = curl_easy_send(m_curl, d, n, &sent);
            if (rc == CURLE_OK) {
                d += sent;
                n -= sent;
            } else if (rc == CURLE_AGAIN && armGetSystemTick() < deadline) {
                svcSleepThread(2'000'000ULL);
            } else {
                curl_easy_cleanup(m_curl);
                m_curl = nullptr;
                return false;
            }
        }
        return n == 0 && m_curl != nullptr;
    }

    bool sendFrame(int opcode, const unsigned char* d, size_t n) {
        if (!m_curl) return false;
        // Built in newlib's heap: a picture's part is ~100 KB (the small heap is for little things).
        unsigned char* f = static_cast<unsigned char*>(nlMalloc(n + 14));
        if (!f) return false;
        size_t k = 0;
        f[k++] = static_cast<unsigned char>(0x80 | opcode);
        if (n < 126) {
            f[k++] = static_cast<unsigned char>(0x80 | n);
        } else if (n < 65536) {
            f[k++] = 0x80 | 126;
            f[k++] = static_cast<unsigned char>((n >> 8) & 0xFF);
            f[k++] = static_cast<unsigned char>(n & 0xFF);
        } else {
            f[k++] = 0x80 | 127;
            for (int i = 7; i >= 0; --i) f[k++] = static_cast<unsigned char>((static_cast<u64>(n) >> (i * 8)) & 0xFF);
        }
        unsigned char mask[4];
        randomGet(mask, sizeof(mask));
        std::memcpy(f + k, mask, 4);
        k += 4;
        for (size_t i = 0; i < n; ++i) f[k + i] = d[i] ^ mask[i & 3];
        const bool ok = sendAll(reinterpret_cast<const char*>(f), k + n);
        nlFree(f);
        return ok;
    }

    // The frame reader: a header, then its payload (kept if small, else skipped as it streams past).
    // Control frames (op >= 0x8) use separate state per RFC 6455 §5.4 so an interleaved Ping/Pong
    // never corrupts an in-progress fragmented data message.
    bool feed(const char* d, size_t n) {
        while (n > 0) {
            if (m_left == 0 && m_have < 14) { // collecting a header
                m_head[m_have++] = static_cast<unsigned char>(*d++);
                --n;
                if (m_have < 2) continue;
                const unsigned len7 = m_head[1] & 0x7F;
                const size_t need = 2 + (len7 == 126 ? 2 : len7 == 127 ? 8 : 0) + ((m_head[1] & 0x80) ? 4 : 0);
                if (m_have < need) continue;
                u64 len = len7;
                if (len7 == 126) len = (static_cast<u64>(m_head[2]) << 8) | m_head[3];
                if (len7 == 127) {
                    len = 0;
                    for (int i = 0; i < 8; ++i) len = (len << 8) | m_head[2 + i];
                }
                const int frameOp = m_head[0] & 0x0F;
                const bool frameFin = (m_head[0] & 0x80) != 0;
                m_have = 0;
                if (frameOp >= 0x8) {
                    m_inCtrl = true;
                    m_ctrlOp = frameOp;
                    m_ctrlPayload.clear();
                } else {
                    m_inCtrl = false;
                    m_fin = frameFin;
                    if (frameOp != 0x0) { // a new data message (not a continuation)
                        m_op = frameOp;
                        m_message.clear();
                        m_skip = false;
                    }
                    if (len > kKeep || m_message.size() > kKeep - len) m_skip = true;
                }
                m_left = len;
                if (len == 0 && !frameDone()) return false;
                continue;
            }
            const size_t take = static_cast<size_t>(std::min<u64>(m_left, n));
            if (m_inCtrl) {
                if (m_ctrlPayload.size() < 125)
                    m_ctrlPayload.append(d, std::min<size_t>(take, 125 - m_ctrlPayload.size()));
            } else if (!m_skip) {
                m_message.append(d, take);
            } else if (m_message.size() < 96) {
                m_message.append(d, std::min<size_t>(take, 96 - m_message.size())); // (its start: "s")
            }
            d += take;
            n -= take;
            m_left -= take;
            if (m_left == 0 && !frameDone()) return false;
        }
        return true;
    }

    bool frameDone() {
        if (m_inCtrl) {
            const int ctrlOp = m_ctrlOp;
            m_inCtrl = false;
            m_ctrlOp = 0;
            if (ctrlOp == 0x8) {
                m_ctrlPayload.clear();
                return false; // closed
            }
            if (ctrlOp == 0x9) { // ping: pong with the same
                const std::string ping = std::move(m_ctrlPayload);
                m_ctrlPayload.clear();
                return sendFrame(0xA, reinterpret_cast<const unsigned char*>(ping.data()), ping.size());
            }
            m_ctrlPayload.clear();
            return true;
        }
        if (m_fin) {
            if (m_skip) m_ready.push_back("{\"skipped\":1," + m_message.substr(1 < m_message.size() ? 1 : 0)); // (op and s only)
            else m_ready.push_back(m_message);
            m_message.clear();
            m_skip = false;
        }
        return true;
    }

    CURL* m_curl = nullptr;
    unsigned char m_head[14]{};
    size_t m_have = 0;
    u64 m_left = 0;
    int m_op = 0;
    bool m_fin = true, m_skip = false;
    bool m_inCtrl = false;
    int m_ctrlOp = 0;
    std::string m_ctrlPayload;
    std::string m_message;
    std::vector<std::string> m_ready;
};

// The game running now (0: none), from the process manager.
inline u64 runningGame() {
    u64 pid = 0, tid = 0;
    if (R_FAILED(pmdmntGetApplicationProcessId(&pid)) || R_FAILED(pminfoGetProgramId(&tid, pid))) return 0;
    return tid;
}

inline std::string gameName(u64 tid) {
    auto* data = static_cast<NsApplicationControlData*>(nlCalloc(1, sizeof(NsApplicationControlData))); // (147 KB)
    if (!data) return {};
    u64 size = 0;
    std::string name;
    if (R_SUCCEEDED(nsGetApplicationControlData(NsApplicationControlSource_Storage, tid & ~0xFFFULL, data, sizeof(*data), &size))) {
        switchu::control_cache::normalizeNacpTitles(data->nacp);
        NacpLanguageEntry* entry = nullptr;
        if (R_SUCCEEDED(nacpGetLanguageEntry(&data->nacp, &entry)) && entry) name = entry->name;
    }
    nlFree(data);
    return name;
}

// Homebrew: the .nro Chrysalis's loader handed over to (hbl_now.txt). It runs inside a borrowed
// game, so without this the status named that game. Older than the game: from before, not this.
inline std::string homebrewNow(long long gameStartSec) {
    if (g_sdRemoved.load(std::memory_order_acquire)) return {};
    for (const char* kNow : {
             "sdmc:/config/ChrysalisNX/hbl_now.txt"}) {
        struct stat st{};
        if (stat(kNow, &st) != 0) continue;
        if (gameStartSec > 0 && static_cast<long long>(st.st_mtime) + 10 < gameStartSec) continue;
        FILE* f = std::fopen(kNow, "r");
        if (!f) continue;
        char buf[512] = {};
        std::fgets(buf, sizeof(buf), f);
        std::fclose(f);
        std::string path(buf);
        while (!path.empty() && (path.back() == '\n' || path.back() == '\r')) path.pop_back();
        if (!path.empty()) return path;
    }
    return {};
}

// NRO forwarders' title IDs: 05 then random digits (0500...: an official app patched to a 05 ID).
inline bool isForwarder(u64 tid) { return (tid >> 56) == 0x05 && (tid >> 48) != 0x0500; }

// An .nro's own name (its NACP, after the code: the ASET header), else its file name.
inline std::string nroName(const std::string& path) {
    std::string name;
    if (FILE* f = std::fopen(path.c_str(), "rb")) {
        u32 magic = 0, size = 0;
        struct {
            u32 magic, version;
            u64 iconOffset, iconSize, nacpOffset, nacpSize;
        } aset{};
        if (std::fseek(f, 0x10, SEEK_SET) == 0 && std::fread(&magic, 4, 1, f) == 1 && magic == 0x304F524E // "NRO0"
            && std::fseek(f, 0x18, SEEK_SET) == 0 && std::fread(&size, 4, 1, f) == 1
            && std::fseek(f, size, SEEK_SET) == 0 && std::fread(&aset, sizeof(aset), 1, f) == 1
            && aset.magic == 0x54455341 && aset.nacpSize >= sizeof(NacpStruct)) { // "ASET"
            auto* nacp = static_cast<NacpStruct*>(nlCalloc(1, sizeof(NacpStruct)));
            if (nacp && std::fseek(f, static_cast<long>(size + aset.nacpOffset), SEEK_SET) == 0
                && std::fread(nacp, sizeof(NacpStruct), 1, f) == 1) {
                NacpLanguageEntry* entry = nullptr;
                if (R_SUCCEEDED(nacpGetLanguageEntry(nacp, &entry)) && entry) name = entry->name;
            }
            nlFree(nacp);
        }
        std::fclose(f);
    }
    if (name.empty()) {
        name = path.substr(path.find_last_of('/') + 1);
        if (name.size() > 4) name.resize(name.size() - 4);
    }
    return name;
}

// A picture uploaded to the Discord application (Rich Presence > Art Assets) under the game's or
// .nro's name ("ULTRAKILL - NX" is ultrakill_nx, "MagicMonkei" magicmonkei) comes first, for games
// too (an NSP the icon site doesn't know); homebrew without one gets the general "homebrew" one.
// The list of uploaded pictures is public; asked again every 5 minutes.
inline std::string assetKey(const std::string& name) {
    std::string key;
    for (unsigned char ch : name) {
        if (std::isalnum(ch)) key += static_cast<char>(std::tolower(ch));
        else if (!key.empty() && key.back() != '_') key += '_';
    }
    while (!key.empty() && key.back() == '_') key.pop_back();
    return key;
}
// It gives the picture's id: Discord's app pictures are found by id (by name it shows a "?").
inline std::string uploadedIcon(const Config& cfg, const std::string& name, bool homebrew) {
    static std::map<std::string, std::string> ids; // name -> id
    static u64 askedAt = 0;
    static u64 retryAfter = 0;
    if (cfg.appId.empty()) return {};
    const u64 now = armTicksToNs(armGetSystemTick()) / 1'000'000'000ULL;
    if ((ids.empty() && now >= retryAfter) || (!ids.empty() && now - askedAt > 300)) {
        const auto list = nlohmann::json::parse(api(cfg.token, "/oauth2/applications/" + cfg.appId + "/assets"), nullptr, false);
        if (list.is_array()) {
            ids.clear();
            for (const auto& a : list)
                if (a.is_object() && a.contains("id") && a["id"].is_string() && a.contains("name") && a["name"].is_string())
                    ids[a["name"].get<std::string>()] = a["id"].get<std::string>();
            askedAt = now;
            retryAfter = now;
        } else {
            // Transient network error: retry in 30s instead of caching empty for 5m
            retryAfter = now + 30;
        }
    }
    auto idOf = [&](const std::string& key) {
        const auto it = key.empty() ? ids.end() : ids.find(key);
        return it == ids.end() ? std::string() : it->second;
    };
    const std::string id = idOf(assetKey(name));
    return !id.empty() || !homebrew ? id : idOf("homebrew");
}

inline std::string presenceJson(const Config& cfg, const std::string& status, const std::string& name, const std::string& icon,
                                long long startMs) {
    std::string activity = "{\"name\":" + jsonText(name.empty() ? std::string("a game") : name) + ",\"type\":0"
                         + ",\"state\":\"on Nintendo Switch\"";
    if (startMs >= 1577836800000LL)
        activity += ",\"timestamps\":{\"start\":" + std::to_string(startMs) + "}";
    if (!cfg.appId.empty()) activity += ",\"application_id\":" + jsonText(cfg.appId);
    if (!icon.empty())
        activity += ",\"assets\":{\"large_image\":" + jsonText(icon) + ",\"large_text\":" + jsonText(name) + "}";
    activity += "}";
    return "{\"status\":" + jsonText(status) + ",\"since\":0,\"activities\":[" + activity + "],\"afk\":false}";
}

// The network and curl, started once for this process (the Discord status and the companion app).
inline bool ensureNet() {
    static std::mutex mu;
    static bool up = false;
    std::lock_guard<std::mutex> lk(mu);
    if (up) return true;
    SocketInitConfig net = *socketGetDefaultInitConfig(); // (small buffers: a few messages a minute)
    net.tcp_tx_buf_size = 0x8000;
    net.tcp_rx_buf_size = 0x4000;
    net.tcp_tx_buf_max_size = 0x20000; // (the companion app's screen: a game's video, a few Mbit/s)
    net.tcp_rx_buf_max_size = 0x8000;
    net.udp_tx_buf_size = 0x800;
    net.udp_rx_buf_size = 0x800;
    // Room for 4 connections at once: the companion app's stays open, and the Discord status needs
    // its gateway and an API call beside it (with room for 1, its sockets couldn't open: curl 7).
    net.sb_efficiency = 4;
    net.num_bsd_sessions = 2; // (two threads)
    up = R_SUCCEEDED(socketInitialize(&net));
    if (up) curl_global_init_mem(CURL_GLOBAL_DEFAULT, nlMalloc, nlFree, nlRealloc, nlStrdup, nlCalloc);
    return up;
}

inline void threadFunc(void*) {
    bool netUp = false, pmUp = false;
    Gateway gw;
    Config cfg;
    u64 retryAt = 0, beatAt = 0, beatEvery = 0, hbCheckAt = 0, tidCheckAt = 0;
    std::string hbPath; // the .nro running now (homebrew), else empty
    u64 tid = 0, shownTid = 0, startedTid = 0, startTickMs = 0;
    long long seq = -1, startMs = 0, hbStartSec = 0;
    int failures = 0;
    std::string status = "online", name, icon;
    auto now = []() { return monotonicMs(); }; // ms
    auto closePm = [&]() {
        if (pmUp) {
            pminfoExit();
            pmdmntExit();
            pmUp = false;
        }
    };
    auto openPm = [&]() -> bool {
        if (pmUp) return true;
        if (R_FAILED(pmdmntInitialize()))
            return false;
        if (R_FAILED(pminfoInitialize())) {
            // Never leak pm:dmnt if pm:info init fails.
            pmdmntExit();
            return false;
        }
        pmUp = true;
        return true;
    };
    std::vector<std::string> msgs;
    while (g_run.load(std::memory_order_acquire)) {
        try { // (nothing in here may take HOME down: anything unexpected waits and tries again)
        if (g_sdRemoved.load(std::memory_order_acquire)) {
            if (gw.isOpen()) gw.close();
            closePm();
            waitAbortableMs(UINT64_MAX);
            continue;
        }
        const u64 t = now();
        if (g_cfgDirty.exchange(false, std::memory_order_acq_rel)) {
            cfg = readConfig();
            tidCheckAt = 0;
        }
        if (!cfg.enabled || cfg.token.empty()) {
            // Strictly lazy IPC: never pin pm:dmnt or pm:info while Discord RPC
            // is disabled or unconfigured, and park at 0 Hz until woken.
            if (gw.isOpen()) {
                gw.close();
                switchu::FileLog::log("[presence] disabled: signed out");
                plog("disabled: signed out");
            }
            closePm();
            tid = 0;
            shownTid = 0;
            startedTid = 0;
            startTickMs = 0;
            startMs = 0;
            hbStartSec = 0;
            hbPath.clear();
            waitAbortableMs(UINT64_MAX);
            continue;
        }
        if (t >= tidCheckAt || tid == 0) {
            tid = openPm() ? runningGame() : 0;
            tidCheckAt = t + 2000;
        }
        if (tid == 0) { // nothing to show: signed out (the status goes)
            if (gw.isOpen()) {
                gw.close();
                switchu::FileLog::log("[presence] game closed: signed out");
                plog("game closed: signed out");
            }
            shownTid = 0;
            startedTid = 0;
            startTickMs = 0;
            startMs = 0;
            hbStartSec = 0;
            hbPath.clear();
            // Park until daemon notifies an app launch/state change (30s fallback).
            waitAbortableMs(30000);
            tidCheckAt = 0;
            continue;
        }
        if (tid != startedTid) { // a game started: its name, when, and the account's own status
            startedTid = tid;
            startTickMs = t;
            hbStartSec = horizonUtcSec();
            startMs = utcMsForTick(startTickMs);
            plog("game %016lX started (startMs=%lld)", static_cast<unsigned long>(tid), startMs);
            const u64 donorTid = g_activeDonorTid.load(std::memory_order_acquire);
            std::string fullRamName = (donorTid != 0 && tid == donorTid) ? readActiveFullRamTitle() : std::string();
            name = !fullRamName.empty() ? fullRamName : gameName(tid);
            plog("its name: %s", name.c_str());
            icon.clear();
            hbPath.clear();
            hbCheckAt = 0;
        }
        if (t >= hbCheckAt) { // homebrew: the .nro by its own name, not the game it borrowed
            hbCheckAt = t + 2000;
            const u64 donorTid = g_activeDonorTid.load(std::memory_order_acquire);
            const std::string fullRamName = (donorTid != 0 && tid == donorTid) ? readActiveFullRamTitle() : std::string();
            if (!fullRamName.empty()) {
                if (name != fullRamName) {
                    name = fullRamName;
                    icon.clear();
                    shownTid = 0;
                    plog("now: %s (chrysalis full-ram)", name.c_str());
                }
            } else {
                std::string nro = homebrewNow(hbStartSec);
                if (isForwarder(tid)) nro.clear(); // (a forwarder: its own title, with its picture)
                if (nro != hbPath) {
                    hbPath = nro;
                    startTickMs = t;
                    startMs = utcMsForTick(startTickMs);
                    const std::string own = nro.empty() ? std::string() : nroName(nro);
                    name = own.size() >= 2 ? own : gameName(tid);
                    icon.clear();
                    shownTid = 0; // (shown again, signed in already)
                    plog("now: %s%s", name.c_str(), nro.empty() ? "" : " (homebrew)");
                }
            }
        }
        if (!gw.isOpen() && t >= retryAt) {
            // Probe both newlib heap (2 MiB) and Stratosphere g_amsHeap (512 KiB);
            // compiler barriers prevent dead-store elision.
            void* nlProbe = nlMalloc(2u << 20);
            asm volatile("" : "+r"(nlProbe) :: "memory");
            const bool nlRoomy = nlProbe != nullptr;
            nlFree(nlProbe);

            void* amsProbe = std::malloc(512u << 10);
            asm volatile("" : "+r"(amsProbe) :: "memory");
            const bool amsRoomy = amsProbe != nullptr;
            std::free(amsProbe);

            if (!nlRoomy || !amsRoomy) {
                plog("heap low (nl=%d ams=%d): not connecting, trying again in 30 s",
                     nlRoomy ? 1 : 0, amsRoomy ? 1 : 0);
                retryAt = t + 30000;
                waitAbortableMs(2000);
                continue;
            }
        }
        if (!netUp) {
            plog("starting the network");
            netUp = ensureNet();
            plog(netUp ? "network up" : "network didn't start");
            if (!netUp) {
                waitAbortableMs(5000);
                continue;
            }
        }
        if (!gw.isOpen()) {
            if (t < retryAt) {
                waitAbortableMs(std::min<u64>(retryAt - t, 1000));
                continue;
            }
            // Invisible on Discord stays invisible: nothing is shown then.
            plog("asking Discord for your status");
            const auto settings = nlohmann::json::parse(api(cfg.token, "/users/@me/settings"), nullptr, false);
            if (!g_run.load(std::memory_order_acquire)) break;
            status = settings.is_object() && settings.contains("status") && settings["status"].is_string()
                ? settings["status"].get<std::string>() : std::string("online");
            if (status == "invisible") {
                retryAt = t + 60000;
                continue;
            }
            plog("status: %s", status.c_str());
            if (icon.empty()) icon = uploadedIcon(cfg, name, !hbPath.empty());
            plog("connecting to the gateway");
            if (!gw.open()) {
                plog("the gateway didn't open");
                ++failures;
                retryAt = t + (failures > 8 ? 600000ULL : std::min<u64>(60000, 5000ULL * static_cast<u64>(failures)));
                switchu::FileLog::log("[presence] couldn't reach Discord (try %d)", failures);
                continue;
            }
            seq = -1;
            beatEvery = 0;
            shownTid = 0;
        }
        if (beatEvery && shownTid != tid) { // signed in: another game now
            if (icon.empty()) icon = uploadedIcon(cfg, name, !hbPath.empty());
            startMs = utcMsForTick(startTickMs);
            gw.sendText("{\"op\":3,\"d\":" + presenceJson(cfg, status, name, icon, startMs) + "}");
            shownTid = tid;
        }
        msgs.clear();
        if (!gw.poll(msgs)) {
            ++failures;
            retryAt = now() + std::min<u64>(60000, 5000ULL * static_cast<u64>(failures));
            continue;
        }
        for (const std::string& m : msgs) {
            const long long s = numberAfter(m, "\"s\"", -1);
            if (s >= 0) seq = s;
            switch (numberAfter(m, "\"op\"", -1)) {
                case 10: { // hello: how often to beat; then sign in, with the game as the status
                    beatEvery = static_cast<u64>(numberAfter(m, "\"heartbeat_interval\"", 41250));
                    beatAt = now() + beatEvery / 2;
                    startMs = utcMsForTick(startTickMs);
                    gw.sendText("{\"op\":2,\"d\":{\"token\":" + jsonText(cfg.token) + ",\"capabilities\":51,\"properties\":"
                                + "{\"os\":\"Linux\",\"browser\":\"Chrome\",\"device\":\"\",\"system_locale\":\"en-US\","
                                + "\"browser_user_agent\":" + jsonText(kUserAgent) + ",\"browser_version\":\"134.0.0.0\","
                                + "\"os_version\":\"\",\"referrer\":\"\",\"referring_domain\":\"\",\"release_channel\":\"stable\"},"
                                + "\"presence\":" + presenceJson(cfg, status, name, icon, startMs) + ",\"compress\":false}}");
                    shownTid = tid;
                    failures = 0;
                    switchu::FileLog::log("[presence] signed in: showing %016lX (startMs=%lld)",
                                          static_cast<unsigned long>(tid), startMs);
                    plog("signed in, showing %016lX (startMs=%lld)", static_cast<unsigned long>(tid), startMs);
                    break;
                }
                case 1: beatAt = 0; break; // asked for a beat now
                case 7:
                case 9: // reconnect / the session isn't valid: sign in again, later each time
                    gw.close();
                    ++failures;
                    retryAt = now() + (failures > 8 ? 600000ULL : std::min<u64>(60000, 5000ULL * static_cast<u64>(failures)));
                    break;
                default: break;
            }
        }
        if (beatEvery && now() >= beatAt) {
            gw.sendText(seq >= 0 ? "{\"op\":1,\"d\":" + std::to_string(seq) + "}" : std::string("{\"op\":1,\"d\":null}"));
            beatAt = now() + beatEvery;
        }
        waitAbortableMs(500);
        } catch (...) {
            gw.close();
            retryAt = now() + 30000;
            switchu::FileLog::log("[presence] something went wrong: trying again in 30 s");
            plog("something went wrong: trying again in 30 s");
            waitAbortableMs(1000);
        }
    }
    gw.close(); // (the network stays: the companion app may still use it)
    closePm();
}

inline void recordConfigMtimes() {
    struct stat st{};
    const bool hasCfg = (stat("sdmc:/switch/ChrysalisNX/config.json", &st) == 0);
    g_lastCheckedCfgMtime = hasCfg ? st.st_mtime : 0;
    g_lastCheckedCfgSize = hasCfg ? st.st_size : -1;
    st = {};
    const bool hasDisc = (stat("sdmc:/switch/ChrysalisNX/discord.json", &st) == 0);
    g_lastCheckedDiscMtime = hasDisc ? st.st_mtime : 0;
    g_lastCheckedDiscSize = hasDisc ? st.st_size : -1;
    st = {};
    g_lastCheckedRecovery = (stat("sdmc:/config/ChrysalisNX/recovery.flag", &st) == 0);
    g_mtimeInitialized = true;
}

inline bool configFilesMtimeChanged() {
    if (g_sdRemoved.load(std::memory_order_acquire))
        return false;
    struct stat st{};
    const bool hasCfg = (stat("sdmc:/switch/ChrysalisNX/config.json", &st) == 0);
    const time_t cfgM = hasCfg ? st.st_mtime : 0;
    const off_t cfgS = hasCfg ? st.st_size : -1;
    st = {};
    const bool hasDisc = (stat("sdmc:/switch/ChrysalisNX/discord.json", &st) == 0);
    const time_t discM = hasDisc ? st.st_mtime : 0;
    const off_t discS = hasDisc ? st.st_size : -1;
    st = {};
    const bool hasRec = (stat("sdmc:/config/ChrysalisNX/recovery.flag", &st) == 0);
    if (!g_mtimeInitialized || cfgM != g_lastCheckedCfgMtime || cfgS != g_lastCheckedCfgSize
        || discM != g_lastCheckedDiscMtime || discS != g_lastCheckedDiscSize
        || hasRec != g_lastCheckedRecovery) {
        g_lastCheckedCfgMtime = cfgM;
        g_lastCheckedCfgSize = cfgS;
        g_lastCheckedDiscMtime = discM;
        g_lastCheckedDiscSize = discS;
        g_lastCheckedRecovery = hasRec;
        g_mtimeInitialized = true;
        return true;
    }
    return false;
}

} // namespace detail

inline void start() {
    if (detail::g_started) return;
    detail::ensureWakeEvent();
    detail::g_run.store(true, std::memory_order_release);
    detail::g_cfgDirty.store(true, std::memory_order_release);
    // Low priority, a roomy stack (TLS needs it).
    // Its stack from newlib's heap too (not the shared Stratosphere heap).
    static void* stack = nullptr;
    if (!stack)
        stack = _memalign_r(_REENT, 0x1000, 0x80000);
    if (stack && R_SUCCEEDED(threadCreate(&detail::g_thread, detail::threadFunc, nullptr, stack, 0x80000, 0x3F, -2))) {
        if (R_SUCCEEDED(threadStart(&detail::g_thread))) {
            detail::g_started = true;
            return;
        }
        threadClose(&detail::g_thread);
    }
    detail::g_run.store(false, std::memory_order_release);
}

// Lazy boot start: skips allocating the 512 KiB stack and spawning a thread
// altogether when Discord Rich Presence is disabled (the default).
inline void startIfEnabled() {
    if (detail::g_started || detail::g_sdRemoved.load(std::memory_order_acquire))
        return;
    detail::recordConfigMtimes();
    const detail::Config cfg = detail::readConfig();
    if (cfg.enabled && !cfg.token.empty()) {
        start();
    }
}

inline void notifyStateChanged(bool configMayHaveChanged = false) {
    if (detail::g_sdRemoved.load(std::memory_order_acquire))
        return;
    if (detail::g_started) {
        if (configMayHaveChanged)
            detail::g_cfgDirty.store(true, std::memory_order_release);
        ueventSignal(&detail::g_wakeEvent);
        return;
    }
    if (configMayHaveChanged && detail::configFilesMtimeChanged()) {
        const detail::Config cfg = detail::readConfig();
        if (cfg.enabled && !cfg.token.empty()) {
            start();
        }
    }
}

inline void onSdCardRemoved() {
    detail::g_sdRemoved.store(true, std::memory_order_release);
    if (detail::g_started)
        ueventSignal(&detail::g_wakeEvent);
}

inline void stop() {
    if (!detail::g_started) return;
    detail::g_run.store(false, std::memory_order_release);
    ueventSignal(&detail::g_wakeEvent);
    threadWaitForExit(&detail::g_thread);
    threadClose(&detail::g_thread);
    detail::g_started = false;
}

} // namespace switchu::daemon::presence
