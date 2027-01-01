#include "discord/gateway.h"

#include <nxui/core/ThreadPool.hpp>

#include "core/BackgroundThread.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <new>

#include <zlib.h>
#include <switch.h>

#include "discord/store.h"
#include "discord/types.h"
#include "net/websocket.h"
#include "platform/platform.h"
#include "util/log.h"
#include "util/strings.h"

namespace {

// LAZY_USER_NOTES | NO_AFFINE_USER_IDS | DEDUPE_USER_OBJECTS | PRIORITIZED_READY_PAYLOAD:
// a smaller READY with users deduplicated and only our own member per guild.
constexpr int kCapabilities = 1 | 2 | 16 | 32;
constexpr size_t kMaxInQueue = 256;

std::atomic<bool> g_bulkSubs{true};
std::atomic<int64_t> g_lastSubMs{0};

bool IsHandledDispatch(const std::string& t) {
    return t == "READY"
        || t == "READY_SUPPLEMENTAL"
        || t == "MESSAGE_CREATE"
        || t == "MESSAGE_UPDATE"
        || t == "MESSAGE_DELETE"
        || t == "MESSAGE_DELETE_BULK"
        || t == "MESSAGE_ACK"
        || t == "CHANNEL_CREATE"
        || t == "CHANNEL_UPDATE"
        || t == "CHANNEL_DELETE"
        || t == "CHANNEL_RECIPIENT_ADD"
        || t == "CHANNEL_RECIPIENT_REMOVE"
        || t == "CHANNEL_UNREAD_UPDATE"
        || t == "GUILD_CREATE"
        || t == "GUILD_UPDATE"
        || t == "GUILD_DELETE"
        || t == "GUILD_ROLE_CREATE"
        || t == "GUILD_ROLE_UPDATE"
        || t == "GUILD_ROLE_DELETE"
        || t == "GUILD_MEMBER_UPDATE"
        || t == "GUILD_MEMBERS_CHUNK"
        || t == "USER_UPDATE"
        || t == "PRESENCE_UPDATE"
        || t == "USER_GUILD_SETTINGS_UPDATE";
}

enum class FeedResult { NeedMore, Ready, Error };

class Inflater {
public:
    static constexpr size_t kMaxCompressedBytes = 16u * 1024u * 1024u;
    static constexpr size_t kMaxInflatedBytes   = 24u * 1024u * 1024u;

    Inflater() { Reset(); }
    ~Inflater() {
        if (init_) inflateEnd(&zs_);
    }
    void Reset() {
        if (init_) inflateEnd(&zs_);
        memset(&zs_, 0, sizeof(zs_));
        init_ = inflateInit(&zs_) == Z_OK;
        std::string().swap(buf_);
    }
    // Buffers until a Z_SYNC_FLUSH suffix, then inflates the whole message.
    FeedResult Feed(const std::string& in, std::string& out) {
        if (!init_) return FeedResult::Error;
        if (buf_.size() + in.size() > kMaxCompressedBytes) {
            LOG("gateway: compressed frame exceeds 16 MiB (%zu bytes)", buf_.size() + in.size());
            std::string().swap(buf_);
            return FeedResult::Error;
        }
        try {
            buf_ += in;
        } catch (const std::bad_alloc&) {
            LOG("gateway: OOM buffering compressed frame");
            std::string().swap(buf_);
            return FeedResult::Error;
        }
        if (buf_.size() < 4 || memcmp(buf_.data() + buf_.size() - 4, "\x00\x00\xff\xff", 4) != 0)
            return FeedResult::NeedMore;
        out.clear();
        zs_.next_in = reinterpret_cast<Bytef*>(buf_.data());
        zs_.avail_in = (uInt)buf_.size();
        try {
            if (chunk_.size() < 65536) chunk_.resize(65536);
            do {
                zs_.next_out = reinterpret_cast<Bytef*>(chunk_.data());
                zs_.avail_out = static_cast<uInt>(chunk_.size());
                int rc = inflate(&zs_, Z_SYNC_FLUSH);
                if (rc != Z_OK && rc != Z_BUF_ERROR && rc != Z_STREAM_END) {
                    LOG("gateway: inflate error %d", rc);
                    std::string().swap(buf_);
                    std::string().swap(out);
                    return FeedResult::Error;
                }
                const size_t produced = chunk_.size() - zs_.avail_out;
                if (out.size() + produced > kMaxInflatedBytes) {
                    LOG("gateway: inflated payload exceeds 24 MiB");
                    std::string().swap(buf_);
                    std::string().swap(out);
                    return FeedResult::Error;
                }
                out.append(chunk_.data(), produced);
                if (rc == Z_BUF_ERROR && zs_.avail_in == 0) break;
            } while (zs_.avail_in > 0 || zs_.avail_out == 0);
        } catch (const std::bad_alloc&) {
            LOG("gateway: OOM inflating payload");
            std::string().swap(buf_);
            std::string().swap(out);
            return FeedResult::Error;
        }
        buf_.clear();
        if (buf_.capacity() > 65536) std::string().swap(buf_);
        return FeedResult::Ready;
    }

private:
    z_stream zs_{};
    bool init_ = false;
    std::string buf_;
    std::vector<char> chunk_;
};

// For intervals (heartbeats, retries): the steady system tick, which a clock
// change can't move. (Times sent to Discord don't come from here.)
int64_t Now() { return (int64_t)(armTicksToNs(armGetSystemTick()) / 1000000ULL); }

// Longest wait for the socket: also how long a Send() or a stop can be left
// waiting (DiscordService::shutdown() gives the thread 250 ms).
constexpr int kMaxWaitMs = 200;

}  // namespace

Gateway::~Gateway() { Stop(); }

void Gateway::Start(const std::string& token) {
    Stop();
    token_ = token;
    sessionId_.clear();
    resumeUrl_.clear();
    seq_ = -1;
    stop_ = false;
    keepSession_ = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        in_.clear();
        out_.clear();
        error_.clear();
    }
    state_ = State::Connecting;
    Launch();
}

void Gateway::Resume() {
    if (thread_.joinable()) thread_.join(); // (already done: RequestPause() was long ago)
    stop_ = false;
    keepSession_ = false;
    state_ = State::Reconnecting;
    Launch();
}

void Gateway::Launch() {
    done_ = false;
    thread_ = std::thread([this] {
        nxui::moveToWorkerCores(); // HomeNX: keep core 0 for the menu's frames
        Run();
        done_ = true;
    });
}

bool Gateway::StopFor(int timeoutMs) {
    keepSession_ = false;
    stop_ = true;
    if (timeoutMs > 0 && !done_) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (!done_ && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    if (!thread_.joinable()) return true;
    if (!done_) {
        abandonThread(thread_); // libnx can't detach
        return false;
    }
    thread_.join();
    return true;
}

void Gateway::Stop() {
    keepSession_ = false;
    stop_ = true;
    if (thread_.joinable()) thread_.join();
    state_ = State::Idle;
}

void Gateway::Send(std::string payload) {
    std::lock_guard<std::mutex> lk(mu_);
    out_.push_back(std::move(payload));
}

std::vector<Gateway::Event> Gateway::Drain() {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<Event> out(std::make_move_iterator(in_.begin()), std::make_move_iterator(in_.end()));
    in_.clear();
    return out;
}

std::string Gateway::LastError() const {
    std::lock_guard<std::mutex> lk(mu_);
    return error_;
}

void Gateway::SetError(const std::string& e) {
    std::lock_guard<std::mutex> lk(mu_);
    error_ = e;
}

void Gateway::Subscribe(uint64_t guildId, uint64_t channelId) {
    if (!guildId) return;
    g_lastSubMs = Now();
    if (g_bulkSubs) {
        Send(Str::Format("{\"op\":37,\"d\":{\"subscriptions\":{\"%llu\":{\"typing\":true,\"threads\":true,"
                         "\"activities\":false,\"channels\":{\"%llu\":[[0,99]]}}}}}",
                         (unsigned long long)guildId, (unsigned long long)channelId));
    } else {
        Send(Str::Format("{\"op\":14,\"d\":{\"guild_id\":\"%llu\",\"typing\":true,\"threads\":true,"
                         "\"activities\":false,\"channels\":{\"%llu\":[[0,99]]}}}",
                         (unsigned long long)guildId, (unsigned long long)channelId));
    }
}

void Gateway::RequestMembers(uint64_t guildId, const std::vector<uint64_t>& userIds) {
    if (!guildId || userIds.empty()) return;
    for (size_t i = 0; i < userIds.size(); i += 100) {
        std::string ids;
        for (size_t j = i; j < userIds.size() && j < i + 100; j++) {
            if (!ids.empty()) ids += ",";
            ids += "\"" + std::to_string(userIds[j]) + "\"";
        }
        Send(Str::Format("{\"op\":8,\"d\":{\"guild_id\":[\"%llu\"],\"user_ids\":[%s],\"presences\":false}}",
                         (unsigned long long)guildId, ids.c_str()));
    }
}

bool Gateway::Sleep(int ms) {
    for (int t = 0; t < ms && !stop_; t += 50) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    return !stop_;
}

void Gateway::Run() {
    static const int kBackoff[] = {1000, 2000, 5000, 10000, 20000, 30000};
    int attempt = 0;
    while (!stop_) {
        state_ = (sessionId_.empty() && attempt == 0) ? State::Connecting : State::Reconnecting;
        if (!Platform::NetworkUp()) {
            SetError("Нет подключения к интернету");
            if (!Sleep(2000)) break;
            continue;
        }
        std::string base = (!sessionId_.empty() && !resumeUrl_.empty()) ? resumeUrl_ : "wss://gateway.discord.gg";
        if (!base.empty() && base.back() == '/') base.pop_back();
        reachedReady_ = false;
        After after = Session(base + "/?v=9&encoding=json&compress=zlib-stream");
        if (stop_) break;
        if (reachedReady_) attempt = 0;
        if (after == After::AuthFailed) {
            state_ = State::AuthFailed;
            break;
        }
        if (after == After::Fatal) {
            state_ = State::Failed;
            break;
        }
        if (after == After::ResetSession) {
            sessionId_.clear();
            seq_ = -1;
        }
        state_ = State::Reconnecting;
        int wait = kBackoff[attempt < 5 ? attempt : 5];
        uint32_t jitter = 0;
        Platform::Random(&jitter, sizeof(jitter));
        wait += (int)(jitter % 700);
        attempt++;
        LOG("gateway: reconnecting in %d ms", wait);
        if (!Sleep(wait)) break;
    }
}

Gateway::After Gateway::Session(const std::string& url) {
    WebSocket ws;
    std::string err;
    std::vector<std::string> headers = {std::string("User-Agent: ") + Client::kUserAgent,
                                        "Origin: https://discord.com"};
    LOG("gateway: connecting to %s", url.c_str());
    if (!ws.Connect(url, headers, err, &stop_)) {
        LOG("gateway: %s", err.c_str());
        SetError(err);
        // Never stay pinned to a dead/retired resume host across reconnects or sleep/wake!
        resumeUrl_.clear();
        return After::Retry;
    }

    Inflater z;
    int64_t hbInterval = 41250;
    int64_t nextHb = 0;
    int64_t identifyAt = 0;
    bool ackPending = false;
    bool ready = false;
    bool helloSeen = false;

    auto sendIdentify = [&] {
        std::string props = Client::SuperPropertiesJson();
        ws.SendText(Str::Format("{\"op\":2,\"d\":{\"token\":%s,\"capabilities\":%d,\"properties\":%s,"
                                "\"presence\":{\"status\":\"unknown\",\"since\":0,\"activities\":[],\"afk\":false},"
                                "\"compress\":false,\"client_state\":{\"guild_versions\":{}}}}",
                                Str::Json(token_).c_str(), kCapabilities, props.c_str()));
    };

    std::vector<WebSocket::Message> msgs;
    int quickWakes = 0;      // waits in a row that returned at once with nothing to read
    bool wokeAtOnce = false;
    while (!stop_) {
        msgs.clear();
        bool alive = ws.Poll(msgs);
        bool hadPartialTlsWake = false;
        if (wokeAtOnce && ws.LastRecvBytes() == 0) {
            hadPartialTlsWake = true;
            if (quickWakes < 16) ++quickWakes;
        } else if (ws.LastRecvBytes() > 0) {
            quickWakes = 0;
        }
        wokeAtOnce = false;
        for (auto& m : msgs) {
            std::string text;
            if (m.binary) {
                FeedResult fr = z.Feed(m.data, text);
                std::string().swap(m.data);
                if (fr == FeedResult::NeedMore) continue;
                if (fr == FeedResult::Error) {
                    // Rolling zlib-stream dictionary is corrupted — reconnect cleanly instead of stalling 41-82s!
                    LOG("gateway: zlib inflate error; reconnecting");
                    ws.Close();
                    return After::Retry;
                }
            } else {
                text = std::move(m.data);
            }
            const size_t rawSize = text.size();
            J::Doc doc = J::ParseInSitu(std::move(text));
            yyjson_val* root = J::Root(doc);
            if (!root) {
                LOG("gateway: unparseable payload (%zu bytes, ready=%d)", rawSize, ready ? 1 : 0);
                if (!ready) {
                    // Likely OOM parsing READY/HELLO — reconnect instead of staying stuck in Connecting (H-07).
                    SetError("Недостаточно памяти для данных Discord");
                    ws.Close();
                    return After::Retry;
                }
                continue;
            }
            int op = (int)J::I(root, "op", -1);
            yyjson_val* d = J::Get(root, "d");
            switch (op) {
                case 10: {  // HELLO
                    helloSeen = true;
                    hbInterval = J::I(d, "heartbeat_interval", 41250);
                    uint32_t r = 0;
                    Platform::Random(&r, sizeof(r));
                    nextHb = Now() + (int64_t)(hbInterval * ((r % 1000) / 1000.0));
                    if (!sessionId_.empty() && seq_ >= 0) {
                        LOG("gateway: resuming session");
                        ws.SendText(Str::Format("{\"op\":6,\"d\":{\"token\":%s,\"session_id\":%s,\"seq\":%lld}}",
                                                Str::Json(token_).c_str(), Str::Json(sessionId_).c_str(),
                                                (long long)seq_));
                    } else {
                        sendIdentify();
                    }
                    break;
                }
                case 11:  // HEARTBEAT ACK
                    ackPending = false;
                    break;
                case 1:  // server asks for a heartbeat now — send immediately without tripping ackPending (L-08)
                    ws.SendText(seq_ >= 0 ? Str::Format("{\"op\":1,\"d\":%lld}", (long long)seq_)
                                          : std::string("{\"op\":1,\"d\":null}"));
                    nextHb = Now() + hbInterval;
                    break;
                case 7:  // RECONNECT
                    LOG("gateway: server asked us to reconnect");
                    ws.SendCloseQuick(4000, 50);
                    return After::Retry;
                case 9: {  // INVALID SESSION
                    bool resumable = yyjson_is_true(d);
                    LOG("gateway: invalid session (resumable=%d)", resumable);
                    if (resumable) {
                        ws.SendCloseQuick(4000, 50);
                        return After::Retry;
                    }
                    sessionId_.clear();
                    seq_ = -1;
                    uint32_t r = 0;
                    Platform::Random(&r, sizeof(r));
                    identifyAt = Now() + 1000 + (r % 4000);
                    break;
                }
                case 0: {  // DISPATCH
                    yyjson_val* s = J::Get(root, "s");
                    if (yyjson_is_int(s)) seq_ = J::Int(s);
                    std::string t = J::S(root, "t");
                    if (t == "READY") {
                        sessionId_ = J::S(d, "session_id");
                        resumeUrl_ = J::S(d, "resume_gateway_url");
                        LOG("gateway: READY (%zu bytes)", rawSize);
                        std::shared_ptr<Store> prebuilt;
                        try {
                            prebuilt = Store::ParseReady(d);
                        } catch (const std::bad_alloc&) {
                            prebuilt.reset();
                        }
                        if (!prebuilt) {
                            LOG("gateway: READY parse OOM; reconnecting");
                            SetError("Недостаточно памяти для данных Discord");
                            ws.Close();
                            return After::Retry;
                        }
                        // Free the multi-MB in-situ yyjson doc immediately on the worker core (H-07).
                        doc.reset();
                        d = nullptr;
                        ready = true;
                        reachedReady_ = true;
                        state_ = State::Ready;
                        SetError("");
                        std::lock_guard<std::mutex> lk(mu_);
                        in_.clear();
                        in_.push_back(Event{std::move(t), nullptr, nullptr, std::move(prebuilt)});
                        break;
                    }
                    if (t == "RESUMED") {
                        ready = true;
                        reachedReady_ = true;
                        state_ = State::Ready;
                        SetError("");
                        LOG("gateway: resumed");
                        break;
                    }
                    if (!IsHandledDispatch(t)) break; // Drop unhandled traffic before enqueuing (H-09)
                    std::lock_guard<std::mutex> lk(mu_);
                    if (in_.size() >= kMaxInQueue) {
                        if (t == "PRESENCE_UPDATE") break;
                        auto dropIt = std::find_if(in_.begin(), in_.end(),
                                                   [](const Event& ev) { return ev.type == "PRESENCE_UPDATE"; });
                        if (dropIt != in_.end()) {
                            in_.erase(dropIt);
                        } else if (!in_.empty() && in_.front().type != "READY") {
                            in_.pop_front();
                        } else {
                            break;
                        }
                    }
                    in_.push_back(Event{std::move(t), std::move(doc), d, nullptr});
                    break;
                }
                default:
                    break;
            }
        }

        if (!alive) {
            int code = ws.CloseCode();
            LOG("gateway: closed with %d %s", code, ws.CloseReason().c_str());
            SetError(Str::Format("Связь прервана (%d)", code));
            if (code == 4004) {
                SetError("Токен аккаунта больше не действует. Войдите снова.");
                return After::AuthFailed;
            }
            if ((code == 4001 || code == 4002) && g_bulkSubs && Now() - g_lastSubMs.load() < 5000) {
                LOG("gateway: bulk subscriptions rejected, falling back to op 14");
                g_bulkSubs = false;
            }
            if (code >= 4010 && code <= 4014) return After::Fatal;
            if (code == 4007 || code == 4009 || !helloSeen) return After::ResetSession;
            return After::Retry;
        }

        const int64_t now = Now();
        if (identifyAt && now >= identifyAt) {
            identifyAt = 0;
            sendIdentify();
        }
        if (helloSeen && now >= nextHb) {
            if (ackPending) {
                LOG("gateway: no heartbeat ack, reconnecting");
                ws.SendCloseQuick(4000, 50);
                return After::Retry;
            }
            ws.SendText(seq_ >= 0 ? Str::Format("{\"op\":1,\"d\":%lld}", (long long)seq_)
                                  : std::string("{\"op\":1,\"d\":null}"));
            ackPending = true;
            nextHb = now + hbInterval;
        }
        if (ready) {
            std::deque<std::string> out;
            {
                std::lock_guard<std::mutex> lk(mu_);
                out.swap(out_);
            }
            for (auto& p : out) ws.SendText(p);
        }
        if (!msgs.empty()) continue; // more may have come meanwhile

        // Nothing to do: sleep until the socket has data, the next heartbeat or
        // identify is due, or kMaxWaitMs (it used to wake every 8 ms).
        int64_t wait = kMaxWaitMs;
        if (helloSeen) wait = std::min<int64_t>(wait, nextHb - now);
        if (identifyAt) wait = std::min<int64_t>(wait, identifyAt - now);
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!out_.empty()) wait = std::min<int64_t>(wait, 50); // queued until READY
        }
        if (wait <= 0) continue;
        if (quickWakes >= 16) { // the wait keeps answering at once with nothing to read: don't spin
            if (quickWakes == 16) { // (said once; data coming in tries the wait again)
                LOG("gateway: the socket wait returns at once, sleeping instead");
                quickWakes = 17;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(std::min<int64_t>(wait, 100)));
            continue;
        }
        if (hadPartialTlsWake) {
            // Partial TLS record returned readable from poll() but CURLE_AGAIN from curl_easy_recv():
            // yield briefly so the remainder arrives without tripping quickWakes (M-08).
            std::this_thread::sleep_for(std::chrono::milliseconds(std::min<int64_t>(wait, 5)));
            continue;
        }
        const int64_t before = Now();
        if (!ws.WaitReadable((int)wait))
            std::this_thread::sleep_for(std::chrono::milliseconds(std::min<int64_t>(wait, 100)));
        else
            wokeAtOnce = Now() - before < 1;
    }
    // Only send close 4000 during sleep pause; skip SendClose() completely during shutdown (C-06).
    if (keepSession_.load(std::memory_order_relaxed)) {
        ws.SendCloseQuick(4000, 50);
    }
    return After::Retry;
}
