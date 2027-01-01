#include <switchu/tls_roots.hpp>
#include "net/websocket.h"

#include <chrono>
#include <cstring>
#include <new>
#include <thread>

#include <curl/curl.h>
#include <poll.h>

#include "platform/platform.h"
#include "util/log.h"
#include "util/strings.h"

namespace {

using Clock = std::chrono::steady_clock;

void SleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

bool ParseUrl(const std::string& url, std::string& host, int& port, std::string& path) {
    std::string rest;
    if (Str::StartsWith(url, "wss://")) {
        rest = url.substr(6);
        port = 443;
    } else if (Str::StartsWith(url, "ws://")) {
        rest = url.substr(5);
        port = 80;
    } else {
        return false;
    }
    size_t slash = rest.find_first_of("/?");
    std::string hostport = slash == std::string::npos ? rest : rest.substr(0, slash);
    path = slash == std::string::npos ? "/" : rest.substr(slash);
    if (!path.empty() && path[0] == '?') path = "/" + path;
    size_t colon = hostport.find(':');
    if (colon != std::string::npos) {
        host = hostport.substr(0, colon);
        port = atoi(hostport.c_str() + colon + 1);
    } else {
        host = hostport;
    }
    return !host.empty();
}

}  // namespace

WebSocket::~WebSocket() { Close(); }

void WebSocket::Close() {
    if (curl_) {
        const bool stopping = (stopFlag_ && stopFlag_->load(std::memory_order_relaxed));
        if (open_ && !closeSent_ && !stopping) SendClose(1000);
        curl_easy_cleanup(static_cast<CURL*>(curl_));
        curl_ = nullptr;
    }
    open_ = false;
    std::string().swap(rbuf_);
    std::string().swap(frag_);
    std::vector<char>().swap(pollBuf_);
}

void WebSocket::ShrinkBuffersIfLarge() {
    constexpr size_t kMaxIdleBuf = 65536;
    if (rbuf_.capacity() > kMaxIdleBuf && rbuf_.size() <= kMaxIdleBuf) {
        if (rbuf_.empty()) {
            std::string().swap(rbuf_);
        } else {
            std::string tmp(rbuf_);
            rbuf_.swap(tmp);
        }
    }
    if (frag_.empty() && frag_.capacity() > kMaxIdleBuf) {
        std::string().swap(frag_);
    }
}

bool WebSocket::Connect(const std::string& url, const std::vector<std::string>& headers, std::string& err,
                        const std::atomic<bool>* stopFlag) {
    Close();
    stopFlag_ = stopFlag;
    closeCode_ = 0;
    closeReason_.clear();
    closeSent_ = false;

    if (stopFlag_ && stopFlag_->load(std::memory_order_relaxed)) {
        err = "aborted";
        return false;
    }

    std::string host, path;
    int port = 443;
    if (!ParseUrl(url, host, port, path)) {
        err = "Неверный адрес WebSocket";
        return false;
    }
    CURL* c = curl_easy_init();
    if (!c) {
        err = "Ошибка запуска curl";
        return false;
    }
    curl_ = c;
    std::string target = Str::Format("%s://%s:%d/", port == 80 ? "http" : "https", host.c_str(), port);
    curl_easy_setopt(c, CURLOPT_URL, target.c_str());
    curl_easy_setopt(c, CURLOPT_CONNECT_ONLY, 1L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT_MS, 12000L);
    // WebSockets need HTTP/1.1; never let ALPN pick HTTP/2.
    curl_easy_setopt(c, CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(c, CURLOPT_SSL_ENABLE_ALPN, 0L);
    if (stopFlag_) {
        curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(c, CURLOPT_XFERINFODATA, const_cast<std::atomic<bool>*>(stopFlag_));
        curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION,
            +[](void* p, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
                return (p && static_cast<const std::atomic<bool>*>(p)->load(std::memory_order_relaxed)) ? 1 : 0;
            });
    }
    CURLcode rc = switchu::tls::perform(
        c, target, switchu::tls::kHomeCerts, nullptr,
        [this]() { return stopFlag_ && stopFlag_->load(std::memory_order_relaxed); });
    if (rc != CURLE_OK) {
        // Which stage failed: ip=none means before any address was found (name lookup), errno is the socket's.
        const char* ip = nullptr;
        long osErr = 0;
        curl_easy_getinfo(c, CURLINFO_PRIMARY_IP, &ip);
        curl_easy_getinfo(c, CURLINFO_OS_ERRNO, &osErr);
        err = Str::Format("Соединение: %s (rc=%d ip=%s errno=%ld)", curl_easy_strerror(rc), static_cast<int>(rc),
                          ip && *ip ? ip : "none", osErr);
        Close();
        return false;
    }

    uint8_t key[16];
    Platform::Random(key, sizeof(key));
    std::string req = "GET " + path + " HTTP/1.1\r\n";
    req += "Host: " + host + "\r\n";
    req += "Upgrade: websocket\r\nConnection: Upgrade\r\n";
    req += "Sec-WebSocket-Key: " + Str::Base64(key, sizeof(key)) + "\r\n";
    req += "Sec-WebSocket-Version: 13\r\n";
    for (const auto& h : headers) req += h + "\r\n";
    req += "\r\n";
    if (!SendAll(reinterpret_cast<const uint8_t*>(req.data()), req.size())) {
        err = "Ошибка отправки запроса соединения";
        Close();
        return false;
    }

    // Read the HTTP response head; anything after it is already WebSocket data.
    auto deadline = Clock::now() + std::chrono::seconds(12);
    char buf[4096];
    while (!stopFlag_ || !stopFlag_->load(std::memory_order_relaxed)) {
        size_t n = 0;
        rc = curl_easy_recv(c, buf, sizeof(buf), &n);
        if (rc == CURLE_OK && n > 0) {
            rbuf_.append(buf, n);
            size_t end = rbuf_.find("\r\n\r\n");
            if (end != std::string::npos) {
                std::string head = rbuf_.substr(0, end);
                rbuf_.erase(0, end + 4);
                size_t sp = head.find(' ');
                int status = sp == std::string::npos ? 0 : atoi(head.c_str() + sp + 1);
                if (status != 101) {
                    err = Str::Format("Соединение отклонено (HTTP %d)", status);
                    LOG("ws: %s", head.substr(0, 300).c_str());
                    Close();
                    return false;
                }
                open_ = true; // Only open after HTTP 101 upgrade succeeds (C-06)
                return true;
            }
            if (rbuf_.size() > 65536) break;
            continue;
        }
        if (rc == CURLE_AGAIN) {
            if (Clock::now() > deadline) break;
            SleepMs(5);
            continue;
        }
        break;
    }
    err = (stopFlag_ && stopFlag_->load(std::memory_order_relaxed)) ? "aborted" : "Ошибка согласования";
    Close();
    return false;
}

bool WebSocket::SendAll(const uint8_t* d, size_t n, bool checkStop, int timeoutMs) {
    CURL* c = static_cast<CURL*>(curl_);
    if (!c) return false;
    auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
    while (n > 0) {
        if (checkStop && stopFlag_ && stopFlag_->load(std::memory_order_relaxed)) {
            open_ = false;
            return false;
        }
        size_t sent = 0;
        CURLcode rc = curl_easy_send(c, d, n, &sent);
        if (rc == CURLE_OK) {
            d += sent;
            n -= sent;
        } else if (rc == CURLE_AGAIN) {
            if (Clock::now() > deadline) return false;
            SleepMs(2);
        } else {
            LOG("ws send failed: %s", curl_easy_strerror(rc));
            open_ = false;
            return false;
        }
    }
    return true;
}

bool WebSocket::SendFrame(int opcode, const uint8_t* d, size_t n, bool checkStop, int timeoutMs) {
    if (!IsOpen()) return false;
    std::string f;
    f.reserve(n + 14);
    f += (char)(0x80 | opcode);
    if (n < 126) {
        f += (char)(0x80 | n);
    } else if (n < 65536) {
        f += (char)(0x80 | 126);
        f += (char)((n >> 8) & 0xFF);
        f += (char)(n & 0xFF);
    } else {
        f += (char)(0x80 | 127);
        for (int i = 7; i >= 0; i--) f += (char)(((uint64_t)n >> (i * 8)) & 0xFF);
    }
    uint8_t mask[4];
    Platform::Random(mask, 4);
    f.append(reinterpret_cast<char*>(mask), 4);
    size_t base = f.size();
    f.append(reinterpret_cast<const char*>(d), n);
    for (size_t i = 0; i < n; i++) f[base + i] = (char)(f[base + i] ^ mask[i & 3]);
    return SendAll(reinterpret_cast<const uint8_t*>(f.data()), f.size(), checkStop, timeoutMs);
}

bool WebSocket::SendText(std::string_view s) {
    return SendFrame(0x1, reinterpret_cast<const uint8_t*>(s.data()), s.size());
}

void WebSocket::SendClose(uint16_t code) {
    if (closeSent_ || !IsOpen()) return;
    closeSent_ = true;
    uint8_t p[2] = {(uint8_t)(code >> 8), (uint8_t)(code & 0xFF)};
    SendFrame(0x8, p, 2);
}

void WebSocket::SendCloseQuick(uint16_t code, int timeoutMs) {
    if (closeSent_ || !IsOpen()) return;
    closeSent_ = true;
    uint8_t p[2] = {(uint8_t)(code >> 8), (uint8_t)(code & 0xFF)};
    SendFrame(0x8, p, 2, false, timeoutMs);
}

bool WebSocket::ParseFrames(std::vector<Message>& out) {
    while (true) {
        if (rbuf_.size() < 2) {
            ShrinkBuffersIfLarge();
            return true;
        }
        const uint8_t* b = reinterpret_cast<const uint8_t*>(rbuf_.data());
        bool fin = b[0] & 0x80;
        int op = b[0] & 0x0F;
        bool masked = b[1] & 0x80;
        uint64_t len = b[1] & 0x7F;
        size_t pos = 2;
        if (len == 126) {
            if (rbuf_.size() < 4) return true;
            len = ((uint64_t)b[2] << 8) | b[3];
            pos = 4;
        } else if (len == 127) {
            if (rbuf_.size() < 10) return true;
            len = 0;
            for (int i = 0; i < 8; i++) len = (len << 8) | b[2 + i];
            pos = 10;
        }
        uint8_t mask[4] = {0, 0, 0, 0};
        if (masked) {
            if (rbuf_.size() < pos + 4) return true;
            memcpy(mask, b + pos, 4);
            pos += 4;
        }
        if (len > (16u << 20)) {
            LOG("ws: frame too large (%llu)", (unsigned long long)len);
            open_ = false;
            return false;
        }
        if (rbuf_.size() < pos + len) return true;
        std::string payload = rbuf_.substr(pos, (size_t)len);
        rbuf_.erase(0, pos + (size_t)len);
        if (masked)
            for (size_t i = 0; i < payload.size(); i++) payload[i] = (char)(payload[i] ^ mask[i & 3]);

        switch (op) {
            case 0x0:  // continuation
                if (frag_.size() + payload.size() > (16u << 20)) {
                    LOG("ws: fragmented message too large");
                    std::string().swap(frag_);
                    open_ = false;
                    return false;
                }
                frag_ += payload;
                if (fin) {
                    out.push_back({fragOp_ == 0x2, std::move(frag_)});
                    std::string().swap(frag_);
                }
                break;
            case 0x1:
            case 0x2:
                if (fin) {
                    out.push_back({op == 0x2, std::move(payload)});
                } else {
                    fragOp_ = op;
                    frag_ = std::move(payload);
                }
                break;
            case 0x8: {
                closeCode_ = payload.size() >= 2 ? (((uint8_t)payload[0] << 8) | (uint8_t)payload[1]) : 1005;
                closeReason_ = payload.size() > 2 ? payload.substr(2) : "";
                const bool stopping = (stopFlag_ && stopFlag_->load(std::memory_order_relaxed));
                if (!closeSent_ && !stopping) {
                    closeSent_ = true;
                    uint8_t p[2] = {(uint8_t)(closeCode_ >> 8), (uint8_t)(closeCode_ & 0xFF)};
                    SendFrame(0x8, p, 2);
                }
                open_ = false;
                ShrinkBuffersIfLarge();
                return false;
            }
            case 0x9:
                SendFrame(0xA, reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
                break;
            default:
                break;
        }
    }
}

bool WebSocket::Poll(std::vector<Message>& out) {
    CURL* c = static_cast<CURL*>(curl_);
    lastRecv_ = 0;
    if (!c || !open_) return false;
    try {
        if (pollBuf_.size() < 16384) pollBuf_.resize(16384);
        while (true) {
            size_t n = 0;
            CURLcode rc = curl_easy_recv(c, pollBuf_.data(), pollBuf_.size(), &n);
            if (rc == CURLE_OK) {
                if (n == 0) {  // orderly shutdown without a close frame
                    if (!closeCode_) closeCode_ = 1006;
                    open_ = false;
                    break;
                }
                rbuf_.append(pollBuf_.data(), n);
                lastRecv_ += n;
                continue;
            }
            if (rc == CURLE_AGAIN) break;
            LOG("ws recv failed: %s", curl_easy_strerror(rc));
            if (!closeCode_) closeCode_ = 1006;
            open_ = false;
            break;
        }
        bool alive = ParseFrames(out);
        ShrinkBuffersIfLarge();
        return alive && open_;
    } catch (const std::bad_alloc&) {
        LOG("ws: out of memory in Poll()");
        if (!closeCode_) closeCode_ = 1006;
        open_ = false;
        std::string().swap(rbuf_);
        std::string().swap(frag_);
        return false;
    }
}

bool WebSocket::Wait(std::vector<Message>& out, int timeoutMs) {
    auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
    while (true) {
        size_t before = out.size();
        if (!Poll(out)) return false;
        if (out.size() > before || Clock::now() >= deadline) return true;
        SleepMs(10);
    }
}

bool WebSocket::WaitReadable(int timeoutMs) {
    CURL* c = static_cast<CURL*>(curl_);
    if (!c || !open_) return false;
    curl_socket_t sock = CURL_SOCKET_BAD;
    if (curl_easy_getinfo(c, CURLINFO_ACTIVESOCKET, &sock) != CURLE_OK || sock == CURL_SOCKET_BAD) return false;
    pollfd p{};
    p.fd = sock;
    p.events = POLLIN;
    int pr = poll(&p, 1, timeoutMs);
    if (pr < 0) return false;
    if (pr > 0 && ((p.revents & (POLLERR | POLLNVAL)) || ((p.revents & POLLHUP) && !(p.revents & POLLIN)))) {
        if (!closeCode_) closeCode_ = 1006;
        open_ = false;
    }
    return true;
}
