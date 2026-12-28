#include "social/DiscordService.hpp"

#include "core/DebugLog.hpp"
#include "discord/api.h"
#include "discord/parse.h"
#include "net/async.h"
#include "net/http.h"
#include "platform/platform.h"
#include "themeshop/ThemeHttp.hpp"
#include "util/json.h"
#include "util/log.h"
#include "util/strings.h"

#include <switch.h>
#include <switchu/sd_commit.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace {

// {"current": id, "accounts": [{id, username, global_name, avatar, token}],
//  "signed_out": [ids]} — the same account shape as SwitchU / CardsNX / SwitchCord.
constexpr const char* kAccountsPath        = "sdmc:/switch/ChrysalisNX/discord.json";
constexpr const char* kAccountsTemp        = "sdmc:/switch/ChrysalisNX/discord.json.tmp";
constexpr const char* kAccountsBackup      = "sdmc:/switch/ChrysalisNX/discord.json.bak";
constexpr const char* kSwitchUAccounts     = "sdmc:/config/SwitchU/discord.json";
constexpr const char* kCardsNXAccounts     = "sdmc:/config/CardsNX/discord.json";
constexpr const char* kSwitchCordAccounts  = "sdmc:/switch/SwitchCord/accounts.json";

std::string readAll(const char* path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
}

// Deterministic FNV-1a tag so legacy empty-id tokens can still be blacklisted on sign-out / AuthFailed (M-09).
std::string tokenBlacklistTag(const std::string& token) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : token) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    char buf[24]{};
    std::snprintf(buf, sizeof(buf), "tok:%016llx", static_cast<unsigned long long>(h));
    return buf;
}

bool isBlacklistedAccount(const std::vector<std::string>& signedOut,
                          const std::string& id,
                          const std::string& token) {
    if (!id.empty() && std::find(signedOut.begin(), signedOut.end(), id) != signedOut.end())
        return true;
    if (!token.empty()) {
        const std::string tag = tokenBlacklistTag(token);
        if (std::find(signedOut.begin(), signedOut.end(), tag) != signedOut.end())
            return true;
    }
    return false;
}

extern "C" uint64_t chrysalis_clock_now_utc_sec(void);
extern "C" int32_t chrysalis_clock_tz_offset_sec(void);

// "Today at 18:04", "Yesterday at 09:30" or "12/10/2026", in the console's time zone (zero time:* IPC).
std::string when(int64_t ms) {
    const int64_t tz = static_cast<int64_t>(chrysalis_clock_tz_offset_sec());
    const int64_t atLocal = (ms / 1000) + tz;
    const int64_t nowLocal = static_cast<int64_t>(chrysalis_clock_now_utc_sec()) + tz;
    const std::time_t atTt = static_cast<std::time_t>(atLocal);
    std::tm at{};
    if (!gmtime_r(&atTt, &at)) return {};
    char hm[8];
    std::snprintf(hm, sizeof(hm), "%02d:%02d", at.tm_hour, at.tm_min);
    auto floorDay = [](int64_t sec) -> int64_t {
        int64_t q = sec / 86400;
        int64_t r = sec % 86400;
        return (r < 0) ? (q - 1) : q;
    };
    const int64_t atDay = floorDay(atLocal);
    const int64_t nowDay = floorDay(nowLocal);
    if (atDay == nowDay) return std::string("Today at ") + hm;
    if (atDay + 1 == nowDay) return std::string("Yesterday at ") + hm;
    char d[16];
    std::snprintf(d, sizeof(d), "%02d/%02d/%04d", at.tm_mday, at.tm_mon + 1, at.tm_year + 1900);
    return d;
}

}  // namespace

// Stops a connection without waiting: update() drops it once its thread is done.
template <class T>
static void retire(std::unique_ptr<T>& p, std::vector<std::unique_ptr<T>>& bin) {
    if (!p) return;
    p->RequestStop();
    bin.push_back(std::move(p));
}

std::string DiscordService::Account::avatarUrl() const {
    User u;
    u.id = Str::ParseU64(id);
    u.avatar = avatar;
    return u.AvatarUrl(64);
}

DiscordService::DiscordService() = default;

DiscordService::~DiscordService() { shutdown(); }

void DiscordService::beginShutdown() {
    if (!m_started || m_stopping) return;
    m_stopping = true;
    ++m_tokenLoginSeq;
    Http::AbortAll();
    if (m_auth) m_auth->RequestStop();
    if (m_gateway) m_gateway->RequestStop();
    for (auto& g : m_oldGateways) g->RequestStop();
    for (auto& a : m_oldAuths) a->RequestStop();
    Async::RequestStop();
}

// The gateway's thread stops (its socket and heartbeats kept the console
// busy); the session, the store and the account stay, and the wake resumes
// the session, so the open chat and the alerts of what came meanwhile stay.
void DiscordService::sleep() {
    m_viewedChannelId = 0;
    m_viewedChannelTick = 0;
    m_pendingAckChan = 0;
    m_pendingAckMsg = 0;
    if (m_store) m_store->TrimCaches(0);
    if (m_auth) {
        // Stop RemoteAuth during console sleep so it doesn't spin or drain battery (M-08).
        retire(m_auth, m_oldAuths);
        if (m_state == State::QrLogin) {
            m_state = m_gateway ? (m_store && m_store->ready ? State::Ready : State::Connecting) : State::SignedOut;
        }
    }
    if (m_pausedForSleep) return;
    m_pausedForSleep = started() && m_gateway;
    if (!m_pausedForSleep) return;
    DebugLog::log("[discord] pausing for the console's sleep");
    m_gateway->RequestPause();
}

void DiscordService::wake() {
    if (!m_pausedForSleep) return;
    m_pausedForSleep = false;
    if (!m_gateway || !started()) return; // stopped or replaced meanwhile
    if (m_gateway->Done()) {
        DebugLog::log("[discord] the console woke up: resuming");
        m_gateway->Resume();
    } else { // still stuck (connecting when the console slept): a new connection
        DebugLog::log("[discord] the console woke up: connecting again");
        retry();
    }
}

// Discord must never hold the menu up (closing for a game waited on it, and the
// old menu then never let go of HOME). All threads share ONE monotonic 250 ms
// deadline; any still busy is left to finish on its own, with what it uses kept
// alive, and lingering() tells the menu to leave the sockets up for it.
void DiscordService::shutdown() {
    m_stopping = false;
    ++m_tokenLoginSeq;
    m_viewedChannelId = 0;
    m_viewedChannelTick = 0;
    m_pendingAckChan = 0;
    m_pendingAckMsg = 0;
    if (!m_started) return;
    Http::AbortAll(); // transfers in flight fail fast
    // Signal every active/retired worker upfront so they unwind in parallel under one budget (C-06).
    if (m_auth) m_auth->RequestStop();
    if (m_gateway) m_gateway->RequestStop();
    for (auto& g : m_oldGateways) g->RequestStop();
    for (auto& a : m_oldAuths) a->RequestStop();
    Async::RequestStop();

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
    auto remMs = [&]() -> int {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                              deadline - std::chrono::steady_clock::now())
                              .count();
        return left > 0 ? static_cast<int>(left) : 0;
    };

    bool clean = true;
    if (m_auth && !m_auth->StopFor(remMs())) {
        (void)m_auth.release();
        clean = false;
    }
    if (m_gateway && !m_gateway->StopFor(remMs())) {
        (void)m_gateway.release();
        clean = false;
    }
    for (auto& g : m_oldGateways)
        if (!g->StopFor(remMs())) {
            (void)g.release();
            clean = false;
        }
    for (auto& a : m_oldAuths)
        if (!a->StopFor(remMs())) {
            (void)a.release();
            clean = false;
        }
    m_oldGateways.clear();
    m_oldAuths.clear();
    if (!Async::StopFor(remMs())) clean = false;
    if (!clean) (void)m_store.release(); // callbacks still running may touch it
    m_auth.reset();
    m_gateway.reset();
    m_lingering = m_lingering || !clean;
    m_started = false;
    // Log final stop line BEFORE closing discord.log (L-08).
    DebugLog::log("[discord] stopped clean=%d", clean ? 1 : 0);
    Log::Close();
}

void DiscordService::loadAccounts() {
    m_accounts.clear();
    m_current.clear();
    m_signedOut.clear();
    auto add = [this](Account a) {
        if (a.token.empty()) return;
        if (isBlacklistedAccount(m_signedOut, a.id, a.token)) return;
        for (const Account& x : m_accounts)
            if (x.token == a.token || (!a.id.empty() && x.id == a.id)) return;
        m_accounts.push_back(std::move(a));
    };
    bool haveLocalAccounts = false;
    for (const char* path : {kAccountsPath, kAccountsBackup, kAccountsTemp}) {
        if (haveLocalAccounts) break;
        const std::string text = readAll(path);
        if (text.empty()) continue;
        J::Doc doc = J::Parse(text);
        yyjson_val* root = J::Root(doc);
        if (!yyjson_is_obj(root)) continue;
        haveLocalAccounts = true;
        m_current = J::S(root, "current");
        for (yyjson_val* id : J::Arr(root, "signed_out"))
            if (yyjson_is_str(id)) m_signedOut.push_back(yyjson_get_str(id));
        add({"", "", "", "", J::S(root, "token")}); // HomeNX/SwitchU first format
        for (yyjson_val* a : J::Arr(root, "accounts"))
            add({J::S(a, "id"), J::S(a, "username"), J::S(a, "global_name"), J::S(a, "avatar"), J::S(a, "token")});
    }
    // Only fall back to external SwitchU/CardsNX/SwitchCord configs if Chrysalis has no local discord.json yet (M-09).
    if (!haveLocalAccounts) {
        for (const char* path : {kSwitchUAccounts, kCardsNXAccounts, kSwitchCordAccounts}) {
            const std::string text = readAll(path);
            if (text.empty()) continue;
            J::Doc doc = J::Parse(text);
            yyjson_val* root = J::Root(doc);
            if (!yyjson_is_obj(root)) continue;
            add({"", "", "", "", J::S(root, "token")});
            for (yyjson_val* a : J::Arr(root, "accounts"))
                add({J::S(a, "id"), J::S(a, "username"), J::S(a, "global_name"), J::S(a, "avatar"), J::S(a, "token")});
        }
    }
    ++m_accountsVersion;
}

void DiscordService::saveAccounts() const {
    std::string out = "{\"current\":" + Str::Json(m_current) + ",\"accounts\":[";
    for (size_t i = 0; i < m_accounts.size(); ++i) {
        const Account& a = m_accounts[i];
        out += (i ? ",\n  " : "\n  ");
        out += "{\"id\":" + Str::Json(a.id) + ",\"username\":" + Str::Json(a.username) +
               ",\"global_name\":" + Str::Json(a.globalName) + ",\"avatar\":" + Str::Json(a.avatar) +
               ",\"token\":" + Str::Json(a.token) + "}";
    }
    // Accounts signed out here stay out even though SwitchCord still lists them.
    out += "\n],\"signed_out\":[";
    bool first = true;
    for (const std::string& id : m_signedOut) {
        out += (first ? "" : ",") + Str::Json(id);
        first = false;
    }
    out += "]}\n";
    std::error_code ec;
    std::filesystem::create_directories("sdmc:/switch/ChrysalisNX", ec);
    ec.clear();
    std::ofstream file(kAccountsTemp, std::ios::trunc);
    file << out;
    file.close();
    if (!file || !switchu::commitSdCard("Discord account temp")) {
        DebugLog::log("[discord] could not stage account settings");
        return;
    }

    if (std::filesystem::exists(kAccountsPath, ec)) {
        ec.clear();
        const auto current = J::Parse(readAll(kAccountsPath));
        if (yyjson_is_obj(J::Root(current))) {
            std::filesystem::remove(kAccountsBackup, ec);
            ec.clear();
            std::filesystem::rename(kAccountsPath, kAccountsBackup, ec);
        } else {
            std::filesystem::remove(kAccountsPath, ec);
        }
    }
    ec.clear();
    std::filesystem::rename(kAccountsTemp, kAccountsPath, ec);
    if (ec || !switchu::commitSdCard("Discord accounts")) {
        DebugLog::log("[discord] could not commit account settings");
        return;
    }
    ec.clear();
    std::filesystem::remove(kAccountsBackup, ec);
    switchu::commitSdCard("Discord account backup cleanup");
}

void DiscordService::activate() {
    if (m_stopping) shutdown(); // stopped for a launch that didn't happen: start again
    if (m_started) return;
    m_started = true;
    Log::Init("sdmc:/switch/ChrysalisNX/discord.log");
    // Sockets, nifm and curl: shared with the Theme Shop (initialised once).
    if (!themeshop::http::initialize()) {
        m_state = State::Failed;
        m_error = "No internet connection.";
        return;
    }
    Http::ResetAbort();
    Async::Start();
    m_store = std::make_unique<Store>();
    loadAccounts();
    if (m_accounts.empty()) {
        m_state = State::SignedOut;
        return;
    }
    const Account* pick = &m_accounts.front();
    for (const Account& a : m_accounts)
        if (a.id == m_current) pick = &a;
    connect(*pick);
}

void DiscordService::connect(const Account& account) {
    // Retire any active QR login so retry()/connect() never stays pinned in State::QrLogin (V1-H24).
    retire(m_auth, m_oldAuths);
    retire(m_gateway, m_oldGateways);
    ++m_tokenLoginSeq;
    m_viewedChannelId = 0;
    m_viewedChannelTick = 0;
    m_pendingAckChan = 0;
    m_pendingAckMsg = 0;
    m_events.clear(); // the last account's
    m_store->Clear();
    m_token = account.token;
    m_current = account.id;
    m_rememberedMe = false;
    Api::SetToken(m_token);
    m_gateway = std::make_unique<Gateway>();
    m_gateway->Start(m_token);
    m_state = State::Connecting;
    m_error.clear();
    ++m_accountsVersion;
}

// Once Discord says who the token belongs to, keep the name and picture for the
// account switcher (and learn the id of a token saved before HomeNX kept ids).
void DiscordService::rememberMe() {
    m_rememberedMe = true;
    const User& me = m_store->me;
    const std::string id = Str::Id(me.id);
    m_accounts.erase(std::remove_if(m_accounts.begin(), m_accounts.end(),
                                    [&](const Account& a) { return a.id == id && a.token != m_token; }),
                     m_accounts.end());
    Account* mine = nullptr;
    for (Account& a : m_accounts)
        if (a.token == m_token) mine = &a;
    if (!mine) {
        m_accounts.push_back({});
        mine = &m_accounts.back();
    }
    *mine = {id, me.username, me.globalName, me.avatar, m_token};
    m_current = id;
    const std::string tokTag = tokenBlacklistTag(m_token);
    m_signedOut.erase(std::remove_if(m_signedOut.begin(), m_signedOut.end(),
                                     [&](const std::string& s) { return s == id || s == tokTag; }),
                      m_signedOut.end());
    saveAccounts();
    ++m_accountsVersion;
}

void DiscordService::update() {
    if (!m_started || m_stopping) return;
    Async::Pump();
    // Old connections (account switch, sign-in) close on their own threads.
    std::erase_if(m_oldGateways, [](const auto& g) { return g->Done(); });
    std::erase_if(m_oldAuths, [](const auto& a) { return a->Done(); });

    const uint64_t nowTick = armGetSystemTick();
    if (m_pendingAckChan != 0 && nowTick >= m_nextAckTick) {
        Api::Ack(m_pendingAckChan, m_pendingAckMsg);
        m_pendingAckChan = 0;
        m_pendingAckMsg = 0;
        m_nextAckTick = nowTick + armNsToTicks(3'000'000'000ULL);
    }

    if (m_auth) {
        const RemoteAuth::Snapshot s = m_auth->Get();
        if (s.phase == RemoteAuth::Phase::Done && !s.token.empty()) {
            retire(m_auth, m_oldAuths);
            Account added{s.userId, s.username, "", s.avatar, s.token};
            m_accounts.erase(std::remove_if(m_accounts.begin(), m_accounts.end(),
                                            [&](const Account& a) { return !a.id.empty() && a.id == added.id; }),
                             m_accounts.end());
            m_accounts.push_back(added);
            const std::string tokTag = tokenBlacklistTag(added.token);
            m_signedOut.erase(std::remove_if(m_signedOut.begin(), m_signedOut.end(),
                                             [&](const std::string& x) { return x == added.id || x == tokTag; }),
                              m_signedOut.end());
            connect(added);
            saveAccounts();
        } else if (s.phase == RemoteAuth::Phase::Failed) {
            m_error = s.error.empty() ? "The QR sign-in failed. Try again." : s.error;
        }
    }

    if (!m_gateway) return;
    // A burst (connecting: READY, member lists, presences) is applied over a
    // few frames, ~3 ms each, so HOME doesn't stutter while Discord connects.
    for (auto& e : m_gateway->Drain()) m_events.push_back(std::move(e));
    const uint64_t until = armGetSystemTick() + armNsToTicks(3'000'000ULL);
    while (!m_events.empty()) {
        Gateway::Event e = std::move(m_events.front());
        m_events.pop_front();
        const Store::Change ch = e.readyState
            ? m_store->ApplyReadyPrebuilt(std::move(e.readyState))
            : m_store->Apply(e.type, e.d);
        if (ch.kind == Store::Change::NewMessage && !ch.fromMe) {
            const uint64_t curTick = armGetSystemTick();
            const bool activeChat = (ch.channelId != 0 && ch.channelId == m_viewedChannelId &&
                                     (curTick - m_viewedChannelTick) < armNsToTicks(1'000'000'000ULL));
            if (activeChat) {
                // Live-read messages in the currently open chat and throttle REST ACKs (M-10).
                m_store->MarkRead(ch.channelId, ch.messageId);
                if (curTick >= m_nextAckTick) {
                    Api::Ack(ch.channelId, ch.messageId);
                    m_nextAckTick = curTick + armNsToTicks(3'000'000'000ULL);
                    m_pendingAckChan = 0;
                    m_pendingAckMsg = 0;
                } else {
                    m_pendingAckChan = ch.channelId;
                    m_pendingAckMsg = ch.messageId;
                }
            } else if (ch.mentionsMe) {
                noteAlert(ch, e.d);
            }
        }
        if (armGetSystemTick() >= until) break;
    }
    State next = m_state;
    switch (m_gateway->GetState()) {
        case Gateway::State::Ready:
            if (m_store->ready) {
                next = State::Ready;
                if (!m_rememberedMe) rememberMe();
            }
            break;
        case Gateway::State::AuthFailed: {
            // The token no longer works (signed out elsewhere): forget & blacklist it (including legacy empty-id tokens).
            retire(m_gateway, m_oldGateways);
            std::string who;
            std::string deadId;
            for (const Account& a : m_accounts) {
                if (a.token == m_token) { who = a.name(); deadId = a.id; }
            }
            if (!deadId.empty() && std::find(m_signedOut.begin(), m_signedOut.end(), deadId) == m_signedOut.end()) {
                m_signedOut.push_back(deadId);
            }
            if (!m_token.empty()) {
                const std::string tokTag = tokenBlacklistTag(m_token);
                if (std::find(m_signedOut.begin(), m_signedOut.end(), tokTag) == m_signedOut.end()) {
                    m_signedOut.push_back(tokTag);
                }
            }
            m_accounts.erase(std::remove_if(m_accounts.begin(), m_accounts.end(),
                                            [&](const Account& a) { return a.token == m_token; }),
                             m_accounts.end());
            m_current.clear();
            m_token.clear();
            Api::SetToken("");
            if (m_store) m_store->Clear();
            saveAccounts();
            ++m_accountsVersion;
            next = State::SignedOut;
            m_error = (who.empty() ? std::string("This account") : who)
                      + " was signed out by Discord. Sign in again.";
            break;
        }
        case Gateway::State::Failed:
            next = State::Failed;
            m_error = m_gateway->LastError();
            break;
        default:
            if (m_state != State::Ready) next = State::Connecting;
            break;
    }
    if (!m_auth && m_state != State::TokenLogin) m_state = next; // keep the active sign-in screen stable
}

std::string DiscordService::myName() const {
    return m_store ? m_store->me.DisplayName() : std::string();
}

std::string DiscordService::myUsername() const {
    return m_store ? m_store->me.username : std::string();
}

std::string DiscordService::myAvatarUrl() const {
    return m_store && m_store->me.id ? m_store->me.AvatarUrl(64) : std::string();
}

std::string DiscordService::myStatus() const {
    if (!m_store) return "offline";
    auto it = m_store->presence.find(m_store->me.id);
    return it != m_store->presence.end() && !it->second.empty() ? it->second : "online";
}

void DiscordService::switchAccount(const std::string& id) {
    for (const Account& a : m_accounts)
        if (a.id == id) {
            if (a.token == m_token && m_gateway) return;
            const Account pick = a;
            connect(pick);
            saveAccounts();
            return;
        }
}

void DiscordService::retry() {
    if (!m_store) { // the network never came up
        m_started = false;
        activate();
        return;
    }
    for (const Account& a : m_accounts)
        if (a.token == m_token) {
            const Account pick = a;
            connect(pick);
            return;
        }
    if (!m_accounts.empty()) {
        const Account pick = m_accounts.front();
        connect(pick);
        return;
    }
    startQrLogin();
}

void DiscordService::startQrLogin() {
    if (!m_started) activate();
    ++m_tokenLoginSeq;
    retire(m_auth, m_oldAuths);
    m_auth = std::make_unique<RemoteAuth>();
    m_auth->Start();
    m_state = State::QrLogin;
    m_error.clear();
}

void DiscordService::cancelQrLogin() {
    ++m_tokenLoginSeq;
    retire(m_auth, m_oldAuths);
    m_error.clear();
    // Back to whatever account was connected (update() works out its state).
    m_state = m_gateway ? (m_store && m_store->ready ? State::Ready : State::Connecting) : State::SignedOut;
}

void DiscordService::signInWithUserToken(const std::string& token) {
    if (token.empty()) {
        m_error = "Enter a Discord user session token.";
        m_state = State::SignedOut;
        return;
    }
    if (!m_started) activate();
    if (!m_started || (m_state == State::Failed && !m_store)) return;
    retire(m_auth, m_oldAuths);
    // Preserve prior non-TokenLogin state (never overwrite with TokenLogin or retired QrLogin) (M-10).
    if (m_state != State::TokenLogin) {
        if (m_state == State::QrLogin) {
            m_tokenLoginReturnState =
                m_gateway ? (m_store && m_store->ready ? State::Ready : State::Connecting) : State::SignedOut;
        } else {
            m_tokenLoginReturnState = m_state;
        }
    }
    const uint64_t seq = ++m_tokenLoginSeq;
    m_state = State::TokenLogin;
    m_error.clear();
    ++m_accountsVersion;
    Api::FetchMe(token, [this, token, seq](bool ok, User user, const std::string& err) {
        if (seq != m_tokenLoginSeq || m_state != State::TokenLogin) return;
        if (!ok || !user.id) {
            m_state = m_tokenLoginReturnState;
            m_error = err.empty() ? "Discord didn't accept that user session token." : err;
            ++m_accountsVersion;
            return;
        }
        Account account{Str::Id(user.id), user.username, user.globalName, user.avatar, token};
        m_accounts.erase(std::remove_if(m_accounts.begin(), m_accounts.end(),
                                        [&](const Account& a) { return a.id == account.id; }), m_accounts.end());
        m_accounts.push_back(account);
        const std::string tokTag = tokenBlacklistTag(token);
        m_signedOut.erase(std::remove_if(m_signedOut.begin(), m_signedOut.end(),
                                         [&](const std::string& s) { return s == account.id || s == tokTag; }),
                          m_signedOut.end());
        connect(account);
        saveAccounts();
    });
}

std::string DiscordService::qrUrl() const {
    return m_auth ? m_auth->Get().qrUrl : std::string();
}

std::string DiscordService::qrStatus() const {
    if (!m_auth) return {};
    const RemoteAuth::Snapshot s = m_auth->Get();
    switch (s.phase) {
        case RemoteAuth::Phase::Preparing: return "Getting a code...";
        case RemoteAuth::Phase::ShowQr:    return "Scan this with the Discord mobile app: Settings > Scan QR Code.";
        case RemoteAuth::Phase::Confirm:   return "Confirm on your phone" + (s.username.empty() ? std::string() : " (" + s.username + ")") + ".";
        case RemoteAuth::Phase::LoggingIn: return "Signing in...";
        case RemoteAuth::Phase::Failed:    return s.error.empty() ? "The sign-in failed. Press A to try again." : s.error;
        default:                           return {};
    }
}

void DiscordService::signOut() {
    cancelQrLogin();
    retire(m_gateway, m_oldGateways);
    m_viewedChannelId = 0;
    m_viewedChannelTick = 0;
    m_pendingAckChan = 0;
    m_pendingAckMsg = 0;
    if (m_store) m_store->Clear();
    Api::SetToken("");
    const std::string token = m_token;
    m_token.clear();
    for (const Account& a : m_accounts) {
        if (a.token == token && !a.id.empty() &&
            std::find(m_signedOut.begin(), m_signedOut.end(), a.id) == m_signedOut.end()) {
            m_signedOut.push_back(a.id);
        }
    }
    if (!token.empty()) {
        const std::string tokTag = tokenBlacklistTag(token);
        if (std::find(m_signedOut.begin(), m_signedOut.end(), tokTag) == m_signedOut.end()) {
            m_signedOut.push_back(tokTag);
        }
    }
    m_accounts.erase(std::remove_if(m_accounts.begin(), m_accounts.end(),
                                    [&](const Account& a) { return a.token == token; }),
                     m_accounts.end());
    m_current.clear();
    m_state = State::SignedOut;
    ++m_accountsVersion;
    if (!m_accounts.empty()) {
        const Account next = m_accounts.front();
        connect(next);
    }
    saveAccounts();
}

std::vector<DiscordService::Dm> DiscordService::dms(size_t max) const {
    std::vector<Dm> out;
    if (!m_store) return out;
    for (Snowflake id : m_store->dms) {
        const Channel* c = m_store->FindChannel(id);
        if (!c) continue;
        Dm d;
        d.channelId = id;
        d.name = m_store->ChannelName(*c);
        d.avatarUrl = m_store->DmAvatarUrl(*c);
        if (c->type == CH_DM && !c->recipients.empty()) {
            d.recipientId = c->recipients[0];
            auto it = m_store->presence.find(d.recipientId);
            d.status = it != m_store->presence.end() && !it->second.empty() && it->second != "invisible"
                           ? it->second : "offline";
            auto ait = m_store->activity.find(d.recipientId);
            if (ait != m_store->activity.end()) {
                d.activity = ait->second;
                auto git = m_store->activityIsGame.find(d.recipientId);
                d.activityIsGame = (git != m_store->activityIsGame.end() && git->second);
            }
        } else {
            d.members = (int)c->recipients.size() + 1;
        }
        d.unread = m_store->ChannelUnread(id);
        d.mentions = m_store->ChannelMentions(id);
        out.push_back(std::move(d));
        if (out.size() >= max) break;
    }
    return out;
}

std::vector<DiscordService::Dm> DiscordService::socialList(size_t max) const {
    std::vector<Dm> out;
    if (!m_store) return out;
    std::unordered_map<Snowflake, size_t> userIdx;
    // Start with all existing DMs (so group DMs + recent chats + unread badges stay right there)
    for (Snowflake cid : m_store->dms) {
        const Channel* c = m_store->FindChannel(cid);
        if (!c) continue;
        Dm d;
        d.channelId = cid;
        d.name = m_store->ChannelName(*c);
        d.avatarUrl = m_store->DmAvatarUrl(*c);
        if (c->type == CH_DM && !c->recipients.empty()) {
            d.recipientId = c->recipients[0];
            auto it = m_store->presence.find(d.recipientId);
            d.status = it != m_store->presence.end() && !it->second.empty() && it->second != "invisible"
                           ? it->second : "offline";
            auto ait = m_store->activity.find(d.recipientId);
            if (ait != m_store->activity.end()) {
                d.activity = ait->second;
                auto git = m_store->activityIsGame.find(d.recipientId);
                d.activityIsGame = (git != m_store->activityIsGame.end() && git->second);
            }
            userIdx[d.recipientId] = out.size();
        } else {
            d.members = (int)c->recipients.size() + 1;
        }
        d.unread = m_store->ChannelUnread(cid);
        d.mentions = m_store->ChannelMentions(cid);
        out.push_back(std::move(d));
    }
    // Add any remaining Discord friends who don't have a DM channel open yet
    for (Snowflake uid : m_store->friends) {
        if (userIdx.count(uid)) continue;
        const User* u = m_store->FindUser(uid);
        if (!u) continue;
        Dm d;
        d.recipientId = uid;
        d.name = u->DisplayName();
        d.avatarUrl = u->AvatarUrl(64);
        auto it = m_store->presence.find(uid);
        d.status = it != m_store->presence.end() && !it->second.empty() && it->second != "invisible"
                       ? it->second : "offline";
        auto ait = m_store->activity.find(uid);
        if (ait != m_store->activity.end()) {
            d.activity = ait->second;
            auto git = m_store->activityIsGame.find(uid);
            d.activityIsGame = (git != m_store->activityIsGame.end() && git->second);
        }
        userIdx[uid] = out.size();
        out.push_back(std::move(d));
    }
    // Sort just like Chrysalis's Social Drawer: Playing a real game -> Unread -> Online -> DND -> Idle -> Offline
    auto rankOf = [](const Dm& d) -> int {
        const bool online = (d.status == "online" || d.status == "idle" || d.status == "dnd");
        if (d.activityIsGame && !d.activity.empty() && online) return 0;
        if (d.unread || d.mentions > 0)                        return 1;
        if (d.status == "online")                              return 2;
        if (d.status == "dnd")                                 return 3;
        if (d.status == "idle")                                return 4;
        if (d.members > 0)                                     return 5;
        return 6;
    };
    std::stable_sort(out.begin(), out.end(), [&](const Dm& a, const Dm& b) {
        int ra = rankOf(a), rb = rankOf(b);
        if (ra != rb) return ra < rb;
        if (a.unread != b.unread) return a.unread && !b.unread;
        return Str::Lower(a.name) < Str::Lower(b.name);
    });
    if (out.size() > max) out.resize(max);
    return out;
}

void DiscordService::openDmWithUser(Snowflake userId, std::function<void(Snowflake)> cb) {
    if (!m_store || !userId) return;
    // Check if DM already exists
    for (Snowflake cid : m_store->dms) {
        const Channel* c = m_store->FindChannel(cid);
        if (c && c->type == CH_DM && !c->recipients.empty() && c->recipients[0] == userId) {
            openChannel(cid);
            if (cb) cb(cid);
            return;
        }
    }
    Store* store = m_store.get();
    Api::OpenDM(userId, [this, store, cb = std::move(cb)](bool ok, Channel ch) {
        if (!ok || store != m_store.get() || !ch.id) return;
        store->channels[ch.id] = ch;
        if (std::find(store->dms.begin(), store->dms.end(), ch.id) == store->dms.end()) {
            store->dms.insert(store->dms.begin(), ch.id);
        }
        store->version++;
        openChannel(ch.id);
        if (cb) cb(ch.id);
    });
}

int DiscordService::dmMentions() const {
    return m_store ? m_store->DmMentions() : 0;
}

std::vector<DiscordService::Server> DiscordService::servers() const {
    std::vector<Server> out;
    if (!m_store) return out;
    std::vector<Snowflake> seen;
    auto add = [&](Snowflake id) {
        if (std::find(seen.begin(), seen.end(), id) != seen.end()) return;
        const Guild* g = m_store->FindGuild(id);
        if (!g || g->unavailable) return;
        seen.push_back(id);
        Server s;
        s.id = id;
        s.name = g->name;
        s.iconUrl = g->IconUrl(64);
        s.initials = g->Initials();
        s.unread = m_store->GuildUnread(id) && !m_store->GuildMuted(id);
        s.mentions = m_store->GuildMentions(id);
        out.push_back(std::move(s));
    };
    for (const GuildFolder& f : m_store->folders)
        for (Snowflake id : f.guildIds) add(id);
    std::vector<const Guild*> rest; // not in a folder yet: by name
    for (const auto& [id, g] : m_store->guilds)
        if (std::find(seen.begin(), seen.end(), id) == seen.end()) rest.push_back(&g);
    std::sort(rest.begin(), rest.end(), [](const Guild* a, const Guild* b) { return Str::Lower(a->name) < Str::Lower(b->name); });
    for (const Guild* g : rest) add(g->id);
    return out;
}

std::vector<DiscordService::ChannelRow> DiscordService::channels(Snowflake guildId) const {
    std::vector<ChannelRow> out;
    if (!m_store) return out;
    for (const Store::Row& r : m_store->ChannelList(guildId)) {
        const Channel* c = m_store->FindChannel(r.id);
        if (!c) continue;
        ChannelRow row;
        row.id = r.id;
        row.name = CleanDiscordText(c->name);
        if (row.name.empty()) row.name = c->name;
        row.category = r.category;
        row.canSend = c->canSend;
        if (!r.category) {
            if (!c->HasMessages()) continue; // forums and directories
            row.voice = c->IsVoice();
            row.unread = m_store->ChannelUnread(r.id) && !m_store->ChannelMuted(*c);
            row.mentions = m_store->ChannelMentions(r.id);
        }
        out.push_back(std::move(row));
    }
    // A category with nothing left under it isn't shown.
    std::vector<ChannelRow> tidy;
    for (size_t i = 0; i < out.size(); ++i)
        if (!out[i].category || (i + 1 < out.size() && !out[i + 1].category)) tidy.push_back(std::move(out[i]));
    return tidy;
}

int DiscordService::friendsOnline() const {
    if (!m_store) return 0;
    int n = 0;
    for (Snowflake id : m_store->friends) {
        auto it = m_store->presence.find(id);
        if (it != m_store->presence.end() &&
            (it->second == "online" || it->second == "idle" || it->second == "dnd")) {
            ++n;
        }
    }
    return n;
}

int DiscordService::unreadDms() const {
    if (!m_store) return 0;
    int n = 0;
    for (Snowflake id : m_store->dms)
        if (m_store->ChannelUnread(id) || m_store->ChannelMentions(id) > 0) ++n;
    return n;
}

void DiscordService::openChannel(Snowflake channelId) {
    if (!m_store || !channelId) return;
    m_viewedChannelId = channelId;
    m_viewedChannelTick = armGetSystemTick();
    m_store->TrimCaches(channelId);
    const Channel* ch = m_store->FindChannel(channelId);
    const Snowflake guildId = ch ? ch->guildId : 0;
    // A server channel only sends live messages once it's subscribed to.
    if (guildId && m_gateway) m_gateway->Subscribe(guildId, channelId);
    ChannelMessages& cm = m_store->Messages(channelId);
    if (cm.loaded) {
        // Always mark read + ACK when re-opening a previously cached channel!
        if (!cm.list.empty() && (m_store->ChannelUnread(channelId) || m_store->ChannelMentions(channelId) > 0)) {
            m_store->MarkRead(channelId, cm.list.back().id);
            Api::Ack(channelId, cm.list.back().id);
            m_nextAckTick = armGetSystemTick() + armNsToTicks(3'000'000'000ULL);
        }
        return;
    }
    if (cm.loading) return;
    cm.loading = true;
    Store* store = m_store.get();
    Api::FetchMessages(channelId, 0, 40, [this, store, channelId, guildId](bool ok, std::vector<Message> msgs, const std::string&) {
        if (store != m_store.get()) return; // signed into another account meanwhile
        ChannelMessages& c = store->Messages(channelId);
        c.loading = false;
        if (!ok) { c.error = true; return; }
        // Server nicknames and role colours for the authors on this page.
        if (guildId && m_gateway) {
            const std::vector<Snowflake> unknown = store->UnknownMembers(guildId, msgs);
            if (!unknown.empty()) m_gateway->RequestMembers(guildId, unknown);
        }
        store->AddHistory(channelId, std::move(msgs), false, 40);
        const auto& list = store->Messages(channelId).list;
        if (!list.empty()) {
            store->MarkRead(channelId, list.back().id);
            Api::Ack(channelId, list.back().id);
            m_nextAckTick = armGetSystemTick() + armNsToTicks(3'000'000'000ULL);
        }
    });
}

// Mentions, channels and custom emoji as Discord shows them: @name, #channel, :emoji:.
namespace {

bool emojiStart(std::uint32_t c) {
    return (c >= 0x1F000 && c <= 0x1FAFF) || (c >= 0x2600 && c <= 0x27BF) || (c >= 0x2B05 && c <= 0x2B55)
        || c == 0x203C || c == 0x2049 || (c >= 0x2194 && c <= 0x21AA) || c == 0x231A || c == 0x231B
        || c == 0x2328 || c == 0x23CF || (c >= 0x23E9 && c <= 0x23FA) || c == 0x24C2 || c == 0x25AA
        || c == 0x25AB || c == 0x25B6 || c == 0x25C0 || (c >= 0x25FB && c <= 0x25FE) || c == 0x2934
        || c == 0x2935 || c == 0x3030 || c == 0x303D || c == 0x3297 || c == 0x3299;
}

// Allocation-free Unicode emoji detection (replaces Twemoji URL building that CleanDiscordText stripped) (L-08).
bool containsUnicodeEmoji(const std::string& text) {
    const char* p = text.data();
    const char* end = p + text.size();
    while (p < end) {
        const std::uint32_t c = Str::NextCp(p, end);
        if (emojiStart(c)) return true;
        if (c == 0x20E3) return true;
    }
    return false;
}

// Markdown Discord would style: the markers go, the words stay.
std::string stripMarkdown(const std::string& s) {
    std::string out;
    size_t i = 0;
    while (i < s.size()) {
        if (i == 0 || s[i - 1] == '\n') { // headings, small text and quotes at line starts
            for (const char* prefix : {"### ", "## ", "# ", "-# ", "> "})
                if (s.compare(i, std::strlen(prefix), prefix) == 0) {
                    i += std::strlen(prefix);
                    break;
                }
        }
        if (i + 1 < s.size() && ((s[i] == '*' && s[i + 1] == '*') || (s[i] == '_' && s[i + 1] == '_')
                                 || (s[i] == '~' && s[i + 1] == '~') || (s[i] == '|' && s[i + 1] == '|'))) {
            i += 2;
            continue;
        }
        if (s[i] == '`') {
            ++i;
            continue;
        }
        out += s[i++];
    }
    return out;
}

// Tenor and Giphy "GIFs" are MP4s; both also serve a real GIF.
std::string gifOf(const Embed& e) {
    const std::string& v = !e.videoUrl.empty() ? e.videoUrl : e.thumbOrig;
    if (v.find("giphy.com") != std::string::npos) {
        const size_t dot = v.rfind(".mp4");
        if (dot != std::string::npos) return v.substr(0, dot) + ".gif";
    }
    const size_t host = v.find("media.tenor.com/");
    if (host != std::string::npos) { // .../<id><5-letter format>/<name>.<ext>; AAAAC is the GIF
        const size_t slash = v.find('/', host + 16);
        const size_t dot = v.rfind('.');
        if (slash != std::string::npos && slash >= host + 21 && dot != std::string::npos && dot > slash)
            return v.substr(0, slash - 5) + "AAAAC" + v.substr(slash, dot - slash) + ".gif";
    }
    return {};
}

// Discord's media proxy resizes (and turns WebP into PNG) for us.
std::string sized(const std::string& url, int w, int h) {
    if (url.empty()) return url;
    int tw = w, th = h;
    if (tw > 0 && th > 0) {
        const float s = std::min(1.f, std::min(400.f / tw, 300.f / th));
        tw = std::max(1, static_cast<int>(tw * s));
        th = std::max(1, static_cast<int>(th * s));
    }
    std::string out = url + (url.find('?') == std::string::npos ? "?" : "&") + "format=png";
    if (tw > 0 && th > 0) out += "&width=" + std::to_string(tw) + "&height=" + std::to_string(th);
    return out;
}

// A Discord emoji or sticker link: how emoji and stickers from other servers
// are sent (without Nitro, or by "fake Nitro" plugins). Its id, and whether it moves.
bool discordPicture(const std::string& url, const char* kind, std::string& id, bool& animated) {
    for (const char* host : {"https://cdn.discordapp.com/", "https://media.discordapp.net/"}) {
        const std::string prefix = std::string(host) + kind + "/";
        if (url.compare(0, prefix.size(), prefix) != 0) continue;
        size_t q = prefix.size();
        while (q < url.size() && std::isdigit(static_cast<unsigned char>(url[q]))) ++q;
        if (q == prefix.size() || q - prefix.size() > 20) return false;
        id = url.substr(prefix.size(), q - prefix.size());
        animated = url.compare(q, 4, ".gif") == 0 || url.find("animated=true", q) != std::string::npos;
        return true;
    }
    return false;
}

bool isDiscordPicture(const std::string& url) {
    std::string id;
    bool animated = false;
    return discordPicture(url, "emojis", id, animated) || discordPicture(url, "stickers", id, animated);
}

// Emoji and sticker links ([name](link), <link> or the bare link) as the
// picture alone: emoji links mark hasEmoji, stickers render under the text.
std::string pictureLinks(const std::string& s, bool* hasEmoji,
                         std::vector<DiscordService::Line::Media>& stickers) {
    std::string out;
    auto take = [&](const std::string& url) {
        std::string id;
        bool animated = false;
        if (discordPicture(url, "emojis", id, animated)) {
            if (hasEmoji) *hasEmoji = true;
            return true;
        }
        if (!discordPicture(url, "stickers", id, animated)) return false;
        if (stickers.size() < 2) {
            DiscordService::Line::Media md;
            md.w = md.h = 160;
            md.animated = animated;
            md.fallback = "https://media.discordapp.net/stickers/" + id + ".png?size=160";
            md.url = animated ? "https://media.discordapp.net/stickers/" + id + ".gif?size=160" : md.fallback;
            stickers.push_back(std::move(md));
        }
        return true;
    };
    for (size_t i = 0; i < s.size();) {
        if (s[i] == '[') {
            const size_t mid = s.find("](", i);
            const size_t close = mid == std::string::npos ? mid : s.find(')', mid + 2);
            if (close != std::string::npos && mid - i < 80 && take(s.substr(mid + 2, close - mid - 2))) {
                i = close + 1;
                continue;
            }
        }
        const bool angled = s.compare(i, 9, "<https://") == 0;
        if (angled || s.compare(i, 8, "https://") == 0) {
            size_t end = angled ? s.find('>', i) : s.find_first_of(" \n\t", i);
            if (end == std::string::npos) end = s.size();
            const size_t from = i + (angled ? 1 : 0);
            if (take(s.substr(from, end - from))) {
                i = angled ? end + 1 : end;
                continue;
            }
        }
        out += s[i++];
    }
    return out;
}

} // namespace

std::string DiscordService::plainText(const std::string& s, bool* hasEmoji) const {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        const size_t close = s[i] == '<' ? s.find('>', i) : std::string::npos;
        if (close == std::string::npos || close - i > 80) {
            out += s[i++];
            continue;
        }
        const std::string tag = s.substr(i + 1, close - i - 1);
        std::string rep;
        if (tag.rfind("@&", 0) == 0) {
            rep = "@role";
        } else if (tag.rfind("@", 0) == 0) {
            const User* u = m_store->FindUser(Str::ParseU64(tag.substr(tag[1] == '!' ? 2 : 1)));
            rep = "@" + (u ? u->DisplayName() : std::string("unknown-user"));
        } else if (tag.rfind("#", 0) == 0) {
            rep = "#" + m_store->ChannelName(Str::ParseU64(tag.substr(1)));
        } else if (tag.rfind(":", 0) == 0 || tag.rfind("a:", 0) == 0) {
            const size_t a = tag.find(':'), b = tag.find(':', a + 1);
            if (b != std::string::npos && hasEmoji) {
                *hasEmoji = true;
                i = close + 1;
                continue;
            }
            if (b != std::string::npos) rep = tag.substr(a, b - a + 1);
        }
        if (rep.empty()) {
            out += s[i++];
            continue;
        }
        out += rep;
        i = close + 1;
    }
    return out;
}

std::vector<DiscordService::Line> DiscordService::lines(Snowflake channelId, size_t max) const {
    std::vector<Line> out;
    if (!m_store) return out;
    if (channelId) {
        m_viewedChannelId = channelId;
        m_viewedChannelTick = armGetSystemTick();
    }
    auto it = m_store->messages.find(channelId);
    if (it == m_store->messages.end()) return out;
    const auto& list = it->second.list;
    const size_t start = list.size() > max ? list.size() - max : 0;
    for (size_t i = start; i < list.size(); ++i) {
        const Message& m = list[i];
        Line l;
        std::vector<Line::Media> stickers;
        bool hasEmoji = false;
        std::string text = m.IsSystem() ? m.systemText
                                        : stripMarkdown(plainText(pictureLinks(m.content, &hasEmoji, stickers), &hasEmoji));
        if (!hasEmoji && containsUnicodeEmoji(text)) hasEmoji = true;
        l.hasEmoji = hasEmoji;
        if (hasEmoji) l.emojis.emplace_back(); // zero-alloc empty marker preserves UI `!ln.emojis.empty()` check
        if (text.size() > 1200) { // the panel shows a few lines of it at most
            size_t cut = 1200;
            while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) --cut;
            text = text.substr(0, cut) + "...";
        }
        l.media = std::move(stickers);
        for (const Attachment& a : m.attachments) {
            if (a.IsImage() && !a.Spoiler() && l.media.size() < 2) {
                Line::Media md;
                md.w = a.width;
                md.h = a.height;
                md.animated = Str::EndsWith(Str::Lower(a.filename), ".gif") || a.contentType == "image/gif";
                md.fallback = sized(a.proxyUrl.empty() ? a.url : a.proxyUrl, a.width, a.height);
                md.url = md.animated ? a.url : md.fallback;
                l.media.push_back(std::move(md));
            } else {
                text += (text.empty() ? "" : " ") + std::string("[file] ") + a.filename;
            }
        }
        for (const Embed& e : m.embeds) {
            if (l.media.size() >= 2) break;
            if (isDiscordPicture(e.url) || isDiscordPicture(e.imageOrig) || isDiscordPicture(e.thumbOrig))
                continue; // already shown from its link
            Line::Media md;
            if (e.type == "gifv") {
                md.w = e.thumbW;
                md.h = e.thumbH;
                md.fallback = sized(!e.thumbUrl.empty() ? e.thumbUrl : e.imageUrl, md.w, md.h);
                const std::string gif = gifOf(e);
                md.animated = !gif.empty();
                md.url = md.animated ? gif : md.fallback;
                // A message that's only the GIF's link shows just the GIF, like Discord.
                const std::string only = Str::Trim(m.content);
                if (only.rfind("http", 0) == 0 && only.find(' ') == std::string::npos) text.clear();
            } else if (!e.imageUrl.empty() || (e.type == "image" && !e.thumbUrl.empty())) {
                md.w = e.imageUrl.empty() ? e.thumbW : e.imageW;
                md.h = e.imageUrl.empty() ? e.thumbH : e.imageH;
                const std::string& orig = e.imageOrig.empty() ? e.thumbOrig : e.imageOrig;
                md.fallback = sized(e.imageUrl.empty() ? e.thumbUrl : e.imageUrl, md.w, md.h);
                md.animated = Str::EndsWith(Str::Lower(orig), ".gif");
                md.url = md.animated ? orig : md.fallback;
                if (e.type == "image" && Str::Trim(m.content) == e.url) text.clear();
            } else {
                if (text.empty() && !e.title.empty()) text = e.title;
                continue;
            }
            if (!md.url.empty()) l.media.push_back(std::move(md));
        }
        for (const StickerItem& st : m.stickers) {
            if (st.format == 3 || l.media.size() >= 2) { // Lottie stickers aren't pictures
                text += (text.empty() ? "" : " ") + std::string("[sticker] ") + st.name;
                continue;
            }
            Line::Media md;
            md.w = md.h = 160;
            md.animated = st.format == 4;
            md.fallback = "https://media.discordapp.net/stickers/" + Str::Id(st.id) + ".png?size=160";
            md.url = md.animated ? "https://media.discordapp.net/stickers/" + Str::Id(st.id) + ".gif?size=160"
                                 : md.fallback;
            l.media.push_back(std::move(md));
        }
        if (text.empty() && l.media.empty() && !m.embeds.empty()) text = "[embed]";
        l.color = m_store->AuthorColor(m);
        l.authorId = m.author.id;
        l.author = m_store->AuthorName(m);
        l.avatarUrl = m.author.AvatarUrl(64);
        l.text = CleanDiscordText(Str::OneLine(text));
        l.ms = m.TimeMs();
        l.time = when(l.ms);
        l.mine = m.author.id == m_store->me.id;
        l.pending = m.pending;
        l.failed = m.failed;
        out.push_back(std::move(l));
    }
    return out;
}

bool DiscordService::loading(Snowflake channelId) const {
    if (!m_store) return false;
    if (channelId) {
        m_viewedChannelId = channelId;
        m_viewedChannelTick = armGetSystemTick();
    }
    auto it = m_store->messages.find(channelId);
    return it != m_store->messages.end() && it->second.loading;
}

void DiscordService::send(Snowflake channelId, const std::string& raw) {
    const std::string text = Str::Trim(raw);
    if (!m_store || !channelId || text.empty()) return;
    Message m;
    m.id = Str::SnowflakeFromMs(Platform::NowMs()) | 0x3FFFFF;
    m.channelId = channelId;
    m.author = m_store->me;
    m.content = text;
    m.nonce = Api::NewNonce();
    const std::string nonce = m.nonce;
    m_store->AddLocalEcho(std::move(m));
    Store* store = m_store.get();
    Api::SendMessage(channelId, text, nonce, 0, false, [this, store, nonce, channelId](bool ok, Message sent, const std::string&) {
        if (store != m_store.get()) return;
        if (ok) store->ConfirmSent(nonce, std::move(sent));
        else store->MarkFailed(channelId, nonce);
    });
}

bool DiscordService::canSend(Snowflake channelId) const {
    if (!m_store || !channelId) return false;
    const Channel* c = m_store->FindChannel(channelId);
    return c ? c->canSend : true;
}

void DiscordService::noteAlert(const Store::Change& ch, yyjson_val* d) {
    const Channel* c = m_store->FindChannel(ch.channelId);
    if (myStatus() == "dnd" || !c || m_store->ChannelMuted(*c)) {
        DebugLog::log("[discord] alert skipped (%s)", !c ? "unknown chat" : myStatus() == "dnd" ? "do not disturb" : "muted");
        return;
    }
    DebugLog::log("[discord] alert for HOME");
    const Message m = Parse::MessageObj(d);
    Alert a;
    a.channelId = ch.channelId;
    a.guildId = c->IsDM() ? 0 : c->guildId;
    a.title = m_store->AuthorName(m);
    const std::string chName = m_store->ChannelName(*c);
    a.chat = chName;
    if (!c->IsDM()) a.title += " in #" + chName;
    else if (c->type == CH_GROUP_DM) a.title += " in " + a.chat;
    else a.chatAvatar = m_store->DmAvatarUrl(*c);
    a.avatarUrl = m.author.AvatarUrl(64);
    a.text = CleanDiscordText(Str::Trim(stripMarkdown(plainText(m.content))));
    if (a.text.empty()) a.text = !m.stickers.empty() ? "Sent a sticker" : !m.attachments.empty() ? "Sent a picture" : "Sent a message";
    m_alert = std::move(a);
    m_hasAlert = true;
}

bool DiscordService::takeAlert(Alert& out) {
    if (!m_hasAlert) return false;
    m_hasAlert = false;
    out = std::move(m_alert);
    return true;
}

bool DiscordService::hasSavedAccount() const {
    std::vector<std::string> signedOut;
    auto hasValidTokenInRoot = [&](yyjson_val* root) -> bool {
        const std::string legacyTok = J::S(root, "token");
        if (!legacyTok.empty() && !isBlacklistedAccount(signedOut, "", legacyTok)) return true;
        for (yyjson_val* a : J::Arr(root, "accounts")) {
            const std::string tok = J::S(a, "token");
            const std::string id = J::S(a, "id");
            if (!tok.empty() && !isBlacklistedAccount(signedOut, id, tok)) return true;
        }
        return false;
    };

    bool haveLocal = false;
    for (const char* path : {kAccountsPath, kAccountsBackup, kAccountsTemp}) {
        const std::string text = readAll(path);
        if (text.empty()) continue;
        J::Doc doc = J::Parse(text);
        yyjson_val* root = J::Root(doc);
        if (!yyjson_is_obj(root)) continue;
        haveLocal = true;
        for (yyjson_val* id : J::Arr(root, "signed_out"))
            if (yyjson_is_str(id)) signedOut.push_back(yyjson_get_str(id));
        return hasValidTokenInRoot(root);
    }
    if (!haveLocal) {
        for (const char* path : {kSwitchUAccounts, kCardsNXAccounts, kSwitchCordAccounts}) {
            const std::string text = readAll(path);
            if (text.empty()) continue;
            J::Doc doc = J::Parse(text);
            yyjson_val* root = J::Root(doc);
            if (!yyjson_is_obj(root)) continue;
            if (hasValidTokenInRoot(root)) return true;
        }
    }
    return false;
}
