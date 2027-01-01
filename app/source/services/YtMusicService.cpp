#include "core/RussianText.hpp"
#include "services/YtMusicService.hpp"
#include "core/BackgroundThread.hpp"
#include "core/DisplayFit.hpp"
#include "core/WorkerAffinity.hpp"
#include "discord/types.h" // CleanDiscordText so fancy YT titles never show tofu boxes!
#include "media_transfer.hpp"
#include "transport.hpp"
#include "yt_audio_player.hpp"
#include <switchu/sd_commit.hpp>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <random>

namespace fs = std::filesystem;

namespace chrysalis {

namespace {
constexpr const char* kRecentPath       = "sdmc:/switch/ChrysalisNX/yt_recent.json";
constexpr const char* kPlaylistsPath    = "sdmc:/switch/ChrysalisNX/yt_playlists.json";
constexpr const char* kAuthPath         = "sdmc:/switch/ChrysalisNX/yt_auth.json";
constexpr const char* kCookieImportPath = "sdmc:/switch/ChrysalisNX/yt_cookie.txt";
constexpr const char* kDownloadsDir     = "sdmc:/switch/ChrysalisNX/music/downloads";
constexpr size_t kMaxRecentTracks       = 40;
constexpr size_t kMaxPlaylistTracks     = 200;

struct CancelGuard {
    explicit CancelGuard(std::atomic<bool>* c) { switube::native::cancel = c; }
    ~CancelGuard() { switube::native::cancel = nullptr; }
    CancelGuard(const CancelGuard&) = delete;
    CancelGuard& operator=(const CancelGuard&) = delete;
};

bool validVideoId(const std::string& id) {
    if (id.size() != 11) return false;
    for (char c : id) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-')) {
            return false;
        }
    }
    return true;
}

switube::YtTrack cleanTrack(switube::YtTrack t) {
    t.title  = CleanDiscordText(t.title);
    t.artist = CleanDiscordText(t.artist);
    t.album  = CleanDiscordText(t.album);
    if (t.title.empty()) t.title = "Трек без названия";
    return t;
}

nlohmann::json trackToJson(const switube::YtTrack& t) {
    return {
        {"id", t.id},
        {"title", t.title},
        {"artist", t.artist},
        {"album", t.album},
        {"imageUrl", t.imageUrl},
        {"durationStr", t.durationStr},
        {"durationMs", t.durationMs}
    };
}

bool jsonToTrack(const nlohmann::json& it, switube::YtTrack& t) {
    if (!it.is_object()) return false;
    t.id          = it.value("id", "");
    t.title       = it.value("title", "");
    t.artist      = it.value("artist", "");
    t.album       = it.value("album", "");
    t.imageUrl    = it.value("imageUrl", "");
    t.durationStr = it.value("durationStr", "");
    t.durationMs  = it.value("durationMs", 0u);
    if (t.id.size() != 11 || t.title.empty()) return false;
    t = cleanTrack(std::move(t));
    return true;
}

std::string makePlaylistId() {
    auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    return "pl_" + std::to_string(static_cast<unsigned long long>(std::time(nullptr))) +
           "_" + std::to_string(static_cast<unsigned long long>(now & 0xFFFF));
}

// H-15: Safe atomic swap (.tmp -> flush/close/check -> dst to .bak -> .tmp to dst ->
// checked commitSdCard -> remove .bak -> commit), restoring .bak on any error.
bool writeTextSafeAtomic(const std::string& dst, const std::string& content, const char* commitTag) {
    std::error_code ec;
    const fs::path dstPath(dst);
    if (dstPath.has_parent_path()) {
        fs::create_directories(dstPath.parent_path(), ec);
    }
    const std::string tmp = dst + ".tmp";
    const std::string bak = dst + ".bak";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) return false;
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
        out.flush();
        out.close();
        if (!out) {
            fs::remove(tmp, ec);
            return false;
        }
    }
    bool hadExisting = false;
    ec.clear();
    if (fs::exists(dst, ec) && !ec) {
        fs::remove(bak, ec);
        ec.clear();
        fs::rename(dst, bak, ec);
        if (ec) {
            fs::remove(tmp, ec);
            return false;
        }
        hadExisting = true;
    }
    ec.clear();
    fs::rename(tmp, dst, ec);
    if (ec) {
        fs::remove(tmp, ec);
        if (hadExisting) {
            ec.clear();
            fs::rename(bak, dst, ec);
        }
        return false;
    }
    if (!switchu::commitSdCard(commitTag)) {
        if (hadExisting) {
            std::error_code rec;
            fs::remove(dst, rec);
            rec.clear();
            fs::rename(bak, dst, rec);
            switchu::commitSdCard(commitTag);
        }
        return false;
    }
    if (hadExisting) {
        ec.clear();
        fs::remove(bak, ec);
        switchu::commitSdCard(commitTag);
    }
    return true;
}

bool parseAuthJsonFile(const std::string& path, switube::YtAuthConfig& outCfg) {
    std::ifstream in(path);
    if (!in.is_open()) return false;
    try {
        nlohmann::json j;
        in >> j;
        if (!j.is_object()) return false;
        switube::YtAuthConfig parsed;
        const std::string modeStr = j.value("mode", "none");
        if (modeStr == "cookie")      parsed.mode = switube::YtAuthMode::Cookie;
        else if (modeStr == "oauth")  parsed.mode = switube::YtAuthMode::OAuth;
        else                          parsed.mode = switube::YtAuthMode::None;

        parsed.cookie            = j.value("cookie", "");
        parsed.sapisid           = j.value("sapisid", "");
        parsed.sapisid1p         = j.value("sapisid1p", "");
        parsed.authUser          = j.value("authUser", "0");
        parsed.oauthClientId     = j.value("oauthClientId", "");
        parsed.oauthClientSecret = j.value("oauthClientSecret", "");
        parsed.accessToken       = j.value("accessToken", "");
        parsed.refreshToken      = j.value("refreshToken", "");
        parsed.expiresAt         = j.value("expiresAt", static_cast<int64_t>(0));
        parsed.accountName       = CleanDiscordText(j.value("accountName", ""));
        parsed.accountHandle     = CleanDiscordText(j.value("accountHandle", ""));
        parsed.avatarUrl         = j.value("avatarUrl", "");

        if (parsed.mode == switube::YtAuthMode::Cookie && parsed.sapisid.empty() && !parsed.cookie.empty()) {
            parsed.sapisid = switube::YtMusicClient::extractCookieValue(parsed.cookie, "__Secure-3PAPISID");
            if (parsed.sapisid.empty()) {
                parsed.sapisid = switube::YtMusicClient::extractCookieValue(parsed.cookie, "SAPISID");
            }
        }
        outCfg = std::move(parsed);
        return true;
    } catch (...) {
        return false;
    }
}

bool parseRecentJsonFile(const std::string& path, std::vector<switube::YtTrack>& outList) {
    std::ifstream in(path);
    if (!in.is_open()) return false;
    try {
        nlohmann::json j;
        in >> j;
        if (!j.is_array()) return false;
        std::vector<switube::YtTrack> loaded;
        for (const auto& it : j) {
            switube::YtTrack t;
            if (jsonToTrack(it, t)) {
                loaded.push_back(std::move(t));
                if (loaded.size() >= kMaxRecentTracks) break;
            }
        }
        outList = std::move(loaded);
        return true;
    } catch (...) {
        return false;
    }
}

bool parsePlaylistsJsonFile(const std::string& path, std::vector<YtSavedPlaylist>& outLists) {
    std::ifstream in(path);
    if (!in.is_open()) return false;
    try {
        nlohmann::json j;
        in >> j;
        if (!j.is_array()) return false;
        std::vector<YtSavedPlaylist> loaded;
        for (const auto& po : j) {
            if (!po.is_object()) continue;
            YtSavedPlaylist pl;
            pl.id               = po.value("id", "");
            pl.name             = CleanDiscordText(po.value("name", ""));
            pl.browseId         = po.value("browseId", "");
            pl.coverUrl         = po.value("coverUrl", "");
            pl.remoteTrackCount = po.value("remoteTrackCount", 0);
            if (pl.name.empty()) continue;
            if (pl.id.empty()) pl.id = makePlaylistId();
            if (po.contains("tracks") && po["tracks"].is_array()) {
                for (const auto& to : po["tracks"]) {
                    switube::YtTrack t;
                    if (jsonToTrack(to, t)) {
                        pl.tracks.push_back(std::move(t));
                        if (pl.tracks.size() >= kMaxPlaylistTracks) break;
                    }
                }
            }
            if (pl.coverUrl.empty() && !pl.tracks.empty()) {
                pl.coverUrl = pl.tracks[0].imageUrl;
            }
            loaded.push_back(std::move(pl));
        }
        outLists = std::move(loaded);
        return true;
    } catch (...) {
        return false;
    }
}

#ifdef __SWITCH__
bool spawnNxThread(Thread& outThread, void (*fn)(void*), void* arg, size_t stackSize) {
    Result rc = threadCreate(&outThread, fn, arg, nullptr, stackSize, 0x31, -2);
    if (R_FAILED(rc)) {
        outThread = {};
        return false;
    }
    rc = threadStart(&outThread);
    if (R_FAILED(rc)) {
        threadClose(&outThread);
        outThread = {};
        return false;
    }
    return true;
}
#endif

} // namespace

YtMusicService::YtMusicService() : m_state(std::make_shared<State>()) {
    YtSavedPlaylist liked;
    liked.id = "liked";
    liked.name = "Понравившиеся";
    m_state->playlists.push_back(std::move(liked));
}

uint64_t YtMusicService::revision() const {
    return m_state->revision.load(std::memory_order_acquire);
}

void YtMusicService::scheduleSaveAuthLocked(State& st, const switube::YtAuthConfig& cfg) {
    st.dirtyAuth = true;
    st.pendingAuth = cfg;
}

void YtMusicService::scheduleSaveRecentLocked(State& st) {
    st.dirtyRecent = true;
    st.pendingRecent = st.recent;
}

void YtMusicService::scheduleSavePlaylistsLocked(State& st) {
    st.dirtyPlaylists = true;
    st.pendingPlaylists = st.playlists;
}

void YtMusicService::initialize() {
    if (m_started.exchange(true)) return;
    auto st = m_state;
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        st->stop.store(false, std::memory_order_release);
        st->trackFinished.store(false, std::memory_order_release);
    }
    switube::YtAudioPlayer::getInstance().setShuttingDown(false);

    // C-02 + H-17: weak_ptr breaks reference cycles; only save auth when mode & refreshToken still match!
    st->client.setTokenRefreshCallback([weak = std::weak_ptr<State>(st)](const switube::YtAuthConfig& updated) {
        auto s = weak.lock();
        if (!s) return;
        bool shouldSave = false;
        {
            WriteGuard lk(s->mutex, s->revision);
            if (s->auth.mode == switube::YtAuthMode::OAuth &&
                !updated.refreshToken.empty() &&
                s->auth.refreshToken == updated.refreshToken) {
                s->auth.accessToken = updated.accessToken;
                s->auth.expiresAt = updated.expiresAt;
                scheduleSaveAuthLocked(*s, s->auth);
                shouldSave = true;
            }
        }
        if (shouldSave) {
            s->saveCv.notify_one();
        }
    });
    switube::YtAudioPlayer::getInstance().setCompletionCallback([weak = std::weak_ptr<State>(st)]() {
        if (auto s = weak.lock()) {
            s->trackFinished.store(true, std::memory_order_release);
        }
    });

    // Main InnerTube / playback-resolution worker (512 KiB stack on Switch)
    st->workerDone.store(false, std::memory_order_release);
#ifdef __SWITCH__
    auto* workerArg = new std::shared_ptr<State>(st);
    if (spawnNxThread(m_workerNx, [](void* arg) {
            std::unique_ptr<std::shared_ptr<State>> holder(static_cast<std::shared_ptr<State>*>(arg));
            auto s = *holder;
            holder.reset();
            while (!s->stop.load(std::memory_order_acquire)) {
                try {
                    workerLoop(s);
                    break;
                } catch (...) {
                    svcSleepThread(50'000'000ULL);
                }
            }
            s->workerDone.store(true, std::memory_order_release);
        }, workerArg, 512 * 1024)) {
        m_workerNxActive = true;
    } else {
        delete workerArg;
        st->workerDone.store(true, std::memory_order_release);
    }
#else
    m_worker = std::thread([st]() {
        workerLoop(st);
        st->workerDone.store(true, std::memory_order_release);
    });
#endif

    // Offline download worker (M-12: 256 KiB libnx stack on Switch)
    st->dlDone.store(false, std::memory_order_release);
#ifdef __SWITCH__
    auto* dlArg = new std::shared_ptr<State>(st);
    if (spawnNxThread(m_dlNx, [](void* arg) {
            std::unique_ptr<std::shared_ptr<State>> holder(static_cast<std::shared_ptr<State>*>(arg));
            auto s = *holder;
            holder.reset();
            while (!s->stop.load(std::memory_order_acquire)) {
                try {
                    downloadWorkerLoop(s);
                    break;
                } catch (...) {
                    svcSleepThread(50'000'000ULL);
                }
            }
            s->dlDone.store(true, std::memory_order_release);
        }, dlArg, 256 * 1024)) {
        m_dlNxActive = true;
    } else {
        delete dlArg;
        st->dlDone.store(true, std::memory_order_release);
    }
#else
    m_dlThread = std::thread([st]() {
        downloadWorkerLoop(st);
        st->dlDone.store(true, std::memory_order_release);
    });
#endif

    // H-16: Dedicated background disk-save worker (256 KiB stack on Switch, offloads SD commits off Core 0!)
    st->saveDone.store(false, std::memory_order_release);
#ifdef __SWITCH__
    auto* saveArg = new std::shared_ptr<State>(st);
    if (spawnNxThread(m_saveNx, [](void* arg) {
            std::unique_ptr<std::shared_ptr<State>> holder(static_cast<std::shared_ptr<State>*>(arg));
            auto s = *holder;
            holder.reset();
            try {
                saveWorkerLoop(s);
            } catch (...) {}
            s->saveDone.store(true, std::memory_order_release);
        }, saveArg, 256 * 1024)) {
        m_saveNxActive = true;
    } else {
        delete saveArg;
        st->saveDone.store(true, std::memory_order_release);
    }
#else
    m_saveThread = std::thread([st]() {
        saveWorkerLoop(st);
        st->saveDone.store(true, std::memory_order_release);
    });
#endif
}

void YtMusicService::requestStop() {
    std::shared_ptr<std::atomic<bool>> oauthTok;
    {
        // C-05: Lock CV mutex around stop flag mutation before notify_all().
        std::lock_guard<std::mutex> lk(m_state->mutex);
        m_state->stop.store(true, std::memory_order_release);
        ++m_state->oauthGen;
        oauthTok = m_state->oauthCancelToken;
        m_state->oauthCancelToken.reset();
    }
    if (oauthTok) oauthTok->store(true, std::memory_order_release);
    m_state->jobCv.notify_all();
    m_state->dlCv.notify_all();
    m_state->saveCv.notify_all();

    auto& player = switube::YtAudioPlayer::getInstance();
    player.setShuttingDown(true);
    player.setCompletionCallback(nullptr);
    player.requestStopNonBlocking();
}

void YtMusicService::reapFinishedOAuthWorkers() {
    for (auto it = m_oauthWorkers.begin(); it != m_oauthWorkers.end(); ) {
        if (it->done && it->done->load(std::memory_order_acquire)) {
#ifdef __SWITCH__
            if (it->active) {
                threadWaitForExit(&it->th);
                threadClose(&it->th);
                it->th = {};
                it->active = false;
            }
#else
            if (it->th.joinable()) it->th.join();
#endif
            it = m_oauthWorkers.erase(it);
        } else {
            ++it;
        }
    }
}

void YtMusicService::shutdown() {
    if (!m_started.exchange(false)) return;
    requestStop();
    // H-11: Bounded audio player stop (never blocks exit indefinitely on stuck DNS).
    switube::YtAudioPlayer::getInstance().stop(250);

    // Share one 350 ms monotonic deadline across all network workers (workerNx, dl, oauth).
    const auto netDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(350);
    auto allNetDone = [&]() {
        if (!m_state->workerDone.load(std::memory_order_acquire)) return false;
        if (!m_state->dlDone.load(std::memory_order_acquire)) return false;
        for (const auto& w : m_oauthWorkers) {
            if (w.done && !w.done->load(std::memory_order_acquire)) return false;
        }
        return true;
    };
    while (!allNetDone() && std::chrono::steady_clock::now() < netDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    for (auto& w : m_oauthWorkers) {
        const bool finished = !w.done || w.done->load(std::memory_order_acquire);
#ifdef __SWITCH__
        if (w.active) {
            if (finished) {
                threadWaitForExit(&w.th);
                threadClose(&w.th);
            } else {
                chrysalis::display::setLingeringNetworkThreads(true);
            }
            w.th = {};
            w.active = false;
        }
#else
        if (w.th.joinable()) {
            if (finished) w.th.join();
            else {
                chrysalis::display::setLingeringNetworkThreads(true);
                abandonThread(w.th);
            }
        }
#endif
    }
    m_oauthWorkers.clear();

#ifdef __SWITCH__
    if (m_dlNxActive) {
        if (m_state->dlDone.load(std::memory_order_acquire)) {
            threadWaitForExit(&m_dlNx);
            threadClose(&m_dlNx);
        } else {
            chrysalis::display::setLingeringNetworkThreads(true);
        }
        m_dlNx = {};
        m_dlNxActive = false;
    }
    if (m_workerNxActive) {
        if (m_state->workerDone.load(std::memory_order_acquire)) {
            threadWaitForExit(&m_workerNx);
            threadClose(&m_workerNx);
        } else {
            chrysalis::display::setLingeringNetworkThreads(true);
        }
        m_workerNx = {};
        m_workerNxActive = false;
    }
#else
    if (m_dlThread.joinable()) {
        if (m_state->dlDone.load(std::memory_order_acquire)) m_dlThread.join();
        else {
            chrysalis::display::setLingeringNetworkThreads(true);
            abandonThread(m_dlThread);
        }
    }
    if (m_worker.joinable()) {
        if (m_state->workerDone.load(std::memory_order_acquire)) m_worker.join();
        else {
            chrysalis::display::setLingeringNetworkThreads(true);
            abandonThread(m_worker);
        }
    }
#endif

    // Flush pure-SD background save worker cleanly (no network I/O; must complete pending commits).
    m_state->saveCv.notify_all();
    const auto saveDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
    while (!m_state->saveDone.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < saveDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
#ifdef __SWITCH__
    if (m_saveNxActive) {
        if (m_state->saveDone.load(std::memory_order_acquire)) {
            threadWaitForExit(&m_saveNx);
            threadClose(&m_saveNx);
        } else {
            chrysalis::display::setLingeringNetworkThreads(true);
        }
        m_saveNx = {};
        m_saveNxActive = false;
    }
#else
    if (m_saveThread.joinable()) {
        if (m_state->saveDone.load(std::memory_order_acquire)) m_saveThread.join();
        else {
            chrysalis::display::setLingeringNetworkThreads(true);
            abandonThread(m_saveThread);
        }
    }
#endif

    switube::YtAudioPlayer::getInstance().stop(150);
}

void YtMusicService::loadDiskInitialState(const std::shared_ptr<State>& st) {
    loadAuthFromDisk(st);
    loadRecentFromDisk(st);
    loadPlaylistsFromDisk(st);

    std::unordered_set<std::string> foundIds;
    std::error_code ec;
    if (fs::is_directory(kDownloadsDir, ec) && !ec) {
        auto it = fs::directory_iterator(kDownloadsDir, ec);
        auto end = fs::directory_iterator();
        for (; !ec && it != end; it.increment(ec)) {
            if (st->stop.load(std::memory_order_acquire)) break;
            std::error_code fec;
            if (!it->is_regular_file(fec) || fec) continue;
            if (it->path().extension() != ".aac") continue;
            const auto fsz = it->file_size(fec);
            if (!fec && fsz > 4096) {
                std::string stem = it->path().stem().string();
                if (validVideoId(stem)) foundIds.insert(std::move(stem));
            }
        }
    }

    bool shouldAutoSync = false;
    {
        WriteGuard lk(st->mutex, st->revision);
        for (const auto& id : foundIds) {
            if (st->deletedDownloadIds.find(id) == st->deletedDownloadIds.end()) {
                st->downloadedIds.insert(id);
            }
        }
        st->diskLoaded = true;
        rebuildSpeedDialLocked(*st, {});
        if (st->auth.isSignedIn() && !st->stop.load(std::memory_order_acquire)) {
            bool alreadyQueued = false;
            for (const auto& j : st->jobs) {
                if (j.kind == JobKind::AutoSyncAccount) {
                    alreadyQueued = true;
                    break;
                }
            }
            if (!alreadyQueued) {
                st->authBusy = true;
                st->authStatus = "Синхронизация отметок, плейлистов и быстрого доступа...";
                st->authError.clear();
                Job j;
                j.kind = JobKind::AutoSyncAccount;
                st->jobs.push_back(std::move(j));
                shouldAutoSync = true;
            }
        }
    }
    if (shouldAutoSync) {
        st->jobCv.notify_one();
    }
}

void YtMusicService::loadAuthFromDisk(const std::shared_ptr<State>& st) {
    switube::YtAuthConfig cfg;
    bool loadedOk = false;
    {
        std::lock_guard<std::mutex> dlk(st->diskMutex);
        // H-15: Fall back to .bak if primary file is missing or corrupt.
        loadedOk = parseAuthJsonFile(kAuthPath, cfg) ||
                   parseAuthJsonFile(std::string(kAuthPath) + ".bak", cfg);
    }
    if (!loadedOk) return;
    bool applyClient = false;
    {
        WriteGuard lk(st->mutex, st->revision);
        if (!st->authTouchedByUser) {
            st->auth = cfg;
            applyClient = true;
        }
    }
    if (applyClient) {
        st->client.setAuth(cfg);
    }
}

void YtMusicService::saveAuthToDisk(const std::shared_ptr<State>& st, const switube::YtAuthConfig& cfg) {
    std::lock_guard<std::mutex> dlk(st->diskMutex);
    const char* modeStr = (cfg.mode == switube::YtAuthMode::Cookie) ? "cookie"
                        : (cfg.mode == switube::YtAuthMode::OAuth ? "oauth" : "none");
    nlohmann::json j = {
        {"mode", modeStr},
        {"cookie", cfg.cookie},
        {"sapisid", cfg.sapisid},
        {"sapisid1p", cfg.sapisid1p},
        {"authUser", cfg.authUser},
        {"oauthClientId", cfg.oauthClientId},
        {"oauthClientSecret", cfg.oauthClientSecret},
        {"accessToken", cfg.accessToken},
        {"refreshToken", cfg.refreshToken},
        {"expiresAt", cfg.expiresAt},
        {"accountName", cfg.accountName},
        {"accountHandle", cfg.accountHandle},
        {"avatarUrl", cfg.avatarUrl}
    };
    writeTextSafeAtomic(kAuthPath, j.dump(2) + "\n", "yt_auth");
}

void YtMusicService::signInWithCookie(const std::string& rawCookieOrHeaders) {
    signInWithCookieInternal(rawCookieOrHeaders, "");
}

void YtMusicService::signInWithCookieInternal(const std::string& rawCookieOrHeaders,
                                              const std::string& importedFilePath) {
    initialize();
    cancelOAuthQrLogin();
    switube::YtAuthConfig parsed;
    std::string err;
    {
        WriteGuard lk(m_state->mutex, m_state->revision);
        parsed.oauthClientId = m_state->auth.oauthClientId;
        parsed.oauthClientSecret = m_state->auth.oauthClientSecret;
    }
    if (!switube::YtMusicClient::parseRawCookieOrHeaders(rawCookieOrHeaders, parsed, err)) {
        WriteGuard lk(m_state->mutex, m_state->revision);
        m_state->authBusy = false;
        m_state->authError = err;
        m_state->authStatus.clear();
        return;
    }
    {
        WriteGuard lk(m_state->mutex, m_state->revision);
        m_state->authBusy = true;
        m_state->authStatus = "Проверка cookie YouTube Music...";
        m_state->authError.clear();
    }
    Job j;
    j.kind = JobKind::VerifyCookieAuth;
    j.arg = rawCookieOrHeaders;
    j.importedFilePath = importedFilePath;
    enqueueJob(std::move(j));
}

bool YtMusicService::importCookieFromFile(std::string& outMsg) {
    const char* candidates[] = {
        kCookieImportPath,
        "sdmc:/switch/ChrysalisNX/browser.json",
        "sdmc:/yt_cookie.txt"
    };
    for (const char* path : candidates) {
        std::ifstream f(path, std::ios::binary);
        if (!f.is_open()) continue;
        std::string content((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        if (content.size() < 16) continue;
        signInWithCookieInternal(content, path);
        outMsg = std::string("Загружено: ") + path + " — проверка...";
        return true;
    }
    outMsg = "Скопируйте cookie music.youtube.com в sdmc:/switch/ChrysalisNX/yt_cookie.txt через MTP";
    WriteGuard lk(m_state->mutex, m_state->revision);
    m_state->authError = outMsg;
    return false;
}

void YtMusicService::setOAuthCredentials(const std::string& clientId, const std::string& clientSecret) {
    initialize();
    switube::YtAuthConfig copy;
    {
        WriteGuard lk(m_state->mutex, m_state->revision);
        m_state->authTouchedByUser = true;
        m_state->auth.oauthClientId = clientId;
        m_state->auth.oauthClientSecret = clientSecret;
        m_state->authError.clear();
        m_state->authStatus = clientId.empty() ? "Данные Google OAuth удалены" : "Данные Google Cloud TV OAuth сохранены";
        copy = m_state->auth;
        scheduleSaveAuthLocked(*m_state, copy);
    }
    m_state->client.setAuth(copy);
    m_state->saveCv.notify_one();
}

void YtMusicService::cancelOAuthQrLogin() {
    // H-16: Non-blocking cancel via generation counter + per-attempt cancel token (never joins on UI thread!).
    std::shared_ptr<std::atomic<bool>> tok;
    {
        WriteGuard lk(m_state->mutex, m_state->revision);
        ++m_state->oauthGen;
        tok = m_state->oauthCancelToken;
        m_state->oauthCancelToken.reset();
        m_state->oauthPolling = false;
        m_state->authBusy = false;
        m_state->qrUrl.clear();
        m_state->qrUserCode.clear();
    }
    if (tok) tok->store(true, std::memory_order_release);
    reapFinishedOAuthWorkers();
}

void YtMusicService::startOAuthQrLogin() {
    initialize();
    cancelOAuthQrLogin();
    std::string cid, csec;
    uint64_t myGen = 0;
    auto cancelTok = std::make_shared<std::atomic<bool>>(false);
    auto doneFlag = std::make_shared<std::atomic<bool>>(false);
    {
        WriteGuard lk(m_state->mutex, m_state->revision);
        cid = m_state->auth.oauthClientId;
        csec = m_state->auth.oauthClientSecret;
        if (cid.empty()) {
            m_state->authError = "Укажите Client ID Google Cloud TV OAuth (строка 2) или войдите по cookie";
            return;
        }
        myGen = ++m_state->oauthGen;
        m_state->oauthCancelToken = cancelTok;
        m_state->oauthPolling = true;
        m_state->authBusy = true;
        m_state->qrUrl.clear();
        m_state->qrUserCode.clear();
        m_state->authStatus = "Запрос кода устройства Google...";
        m_state->authError.clear();
    }

    auto st = m_state;
    WorkerHandle wh;
    wh.done = doneFlag;
#ifdef __SWITCH__
    struct OAuthStartArg {
        std::shared_ptr<State> st;
        uint64_t gen;
        std::shared_ptr<std::atomic<bool>> cancelTok;
        std::shared_ptr<std::atomic<bool>> doneFlag;
        std::string cid;
        std::string csec;
    };
    auto* arg = new OAuthStartArg{st, myGen, cancelTok, doneFlag, cid, csec};
    // M-12: 256 KiB libnx stack for JSON + mbedTLS
    if (spawnNxThread(wh.th, [](void* raw) {
            std::unique_ptr<OAuthStartArg> a(static_cast<OAuthStartArg*>(raw));
            try {
                oauthPollLoop(a->st, a->gen, a->cancelTok, std::move(a->cid), std::move(a->csec));
            } catch (...) {}
            a->doneFlag->store(true, std::memory_order_release);
        }, arg, 256 * 1024)) {
        wh.active = true;
        m_oauthWorkers.push_back(std::move(wh));
    } else {
        delete arg;
        doneFlag->store(true, std::memory_order_release);
        WriteGuard lk(m_state->mutex, m_state->revision);
        if (m_state->oauthGen == myGen) {
            m_state->oauthPolling = false;
            m_state->authBusy = false;
            m_state->authError = "Не удалось запустить обработчик входа Google по QR-коду";
            m_state->authStatus.clear();
        }
    }
#else
    wh.th = std::thread([st, myGen, cancelTok, doneFlag, cid, csec]() {
        try {
            oauthPollLoop(st, myGen, cancelTok, cid, csec);
        } catch (...) {}
        doneFlag->store(true, std::memory_order_release);
    });
    m_oauthWorkers.push_back(std::move(wh));
#endif
}

void YtMusicService::oauthPollLoop(std::shared_ptr<State> st, uint64_t myGen,
                                   std::shared_ptr<std::atomic<bool>> cancelTok,
                                   std::string clientId, std::string clientSecret) {
    moveToWorkerCores();
    CancelGuard cancelGuard(cancelTok.get());

    auto isAborted = [&]() {
        return st->stop.load(std::memory_order_acquire) ||
               cancelTok->load(std::memory_order_acquire);
    };

    switube::YtDeviceCodeInfo info;
    if (!st->client.requestDeviceCode(clientId, clientSecret, info)) {
        if (isAborted()) return;
        WriteGuard lk(st->mutex, st->revision);
        if (st->oauthGen != myGen || isAborted()) return;
        st->oauthPolling = false;
        st->authBusy = false;
        st->authError = info.error.empty() ? "Не удалось начать вход в Google по QR-коду" : info.error;
        st->authStatus.clear();
        return;
    }
    {
        WriteGuard lk(st->mutex, st->revision);
        if (st->oauthGen != myGen || isAborted()) return;
        st->authBusy = false;
        st->qrUrl = info.verificationUrl;
        st->qrUserCode = info.userCode;
        st->authStatus = "Сканируйте QR-код или введите код на google.com/device";
        st->authError.clear();
    }

    int intervalSec = std::max(4, info.intervalSec);
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(std::min(info.expiresInSec, 600));

    while (!isAborted() && std::chrono::steady_clock::now() < deadline) {
        for (int i = 0; i < intervalSec * 10; ++i) {
            if (isAborted()) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (isAborted()) return;

        switube::YtAuthConfig nextAuth;
        std::string err;
        int res = st->client.pollDeviceToken(clientId, clientSecret, info.deviceCode, nextAuth, err);
        if (isAborted()) return;
        if (res == 1) {
            std::string verifyErr;
            st->client.verifyAndFetchAccountInfo(nextAuth, verifyErr);
            if (isAborted()) return;
            nextAuth.accountName = CleanDiscordText(nextAuth.accountName);
            nextAuth.accountHandle = CleanDiscordText(nextAuth.accountHandle);
            if (nextAuth.accountName.empty()) nextAuth.accountName = "Аккаунт YouTube";

            bool applied = false;
            {
                WriteGuard lk(st->mutex, st->revision);
                if (st->oauthGen != myGen || isAborted()) return;
                st->authTouchedByUser = true;
                st->auth = nextAuth;
                st->oauthPolling = false;
                st->authBusy = true;
                st->qrUrl.clear();
                st->qrUserCode.clear();
                st->authStatus = "Вы вошли как " + nextAuth.accountName + "!";
                st->authError.clear();
                st->loadingFeed = true;
                st->browseTitle = "Home Feed";
                st->browsePlaylistId.clear();
                st->browsePlaylistCover.clear();
                st->errorText.clear();
                scheduleSaveAuthLocked(*st, nextAuth);
                applied = true;
            }
            if (applied) {
                st->client.setAuth(nextAuth);
                st->saveCv.notify_one();
                Job hf;
                hf.kind = JobKind::HomeFeed;
                hf.title = "Home Feed";
                enqueueJobToState(st, std::move(hf));
                Job as;
                as.kind = JobKind::AutoSyncAccount;
                enqueueJobToState(st, std::move(as));
            }
            return;
        } else if (res == 2) {
            intervalSec = std::min(15, intervalSec + 3);
        } else if (res < 0) {
            WriteGuard lk(st->mutex, st->revision);
            if (st->oauthGen != myGen || isAborted()) return;
            st->oauthPolling = false;
            st->authBusy = false;
            st->qrUrl.clear();
            st->qrUserCode.clear();
            st->authError = err.empty() ? "Вход в Google отменён или время истекло" : err;
            st->authStatus.clear();
            return;
        }
    }

    if (!isAborted()) {
        WriteGuard lk(st->mutex, st->revision);
        if (st->oauthGen != myGen) return;
        st->oauthPolling = false;
        st->authBusy = false;
        st->qrUrl.clear();
        st->qrUserCode.clear();
        st->authError = "Код устройства истёк. Повторите вход по QR-коду";
        st->authStatus.clear();
    }
}

void YtMusicService::signOut() {
    initialize();
    cancelOAuthQrLogin();
    switube::YtAuthConfig cleared;
    {
        WriteGuard lk(m_state->mutex, m_state->revision);
        m_state->authTouchedByUser = true;
        // Preserve user's saved OAuth client ID/secret so re-login via QR is 1 tap!
        cleared.oauthClientId = m_state->auth.oauthClientId;
        cleared.oauthClientSecret = m_state->auth.oauthClientSecret;
        m_state->auth = cleared;
        m_state->authBusy = false;
        m_state->authStatus = "Вы вышли из YouTube Music";
        m_state->authError.clear();
        scheduleSaveAuthLocked(*m_state, cleared);
    }
    m_state->client.setAuth(cleared);
    m_state->saveCv.notify_one();
    requestHomeFeed();
}

void YtMusicService::requestAutoSyncAccount() {
    initialize();
    {
        WriteGuard lk(m_state->mutex, m_state->revision);
        if (!m_state->auth.isSignedIn()) return;
        m_state->authBusy = true;
        m_state->authStatus = "Синхронизация отметок, плейлистов и быстрого доступа...";
        m_state->authError.clear();
    }
    Job j;
    j.kind = JobKind::AutoSyncAccount;
    enqueueJob(std::move(j));
}

void YtMusicService::requestLikedSongs() {
    {
        WriteGuard lk(m_state->mutex, m_state->revision);
        m_state->loadingFeed = true;
        m_state->browseTitle = "Понравившиеся (YT)";
        m_state->browsePlaylistId = "VLLM";
        m_state->browsePlaylistCover.clear();
        m_state->errorText.clear();
        m_state->authStatus = "Загрузка понравившихся треков YouTube Music...";
    }
    Job j;
    j.kind = JobKind::FetchLikedSongs;
    enqueueJob(std::move(j));
}

void YtMusicService::requestSyncAccountPlaylists() {
    {
        WriteGuard lk(m_state->mutex, m_state->revision);
        m_state->authBusy = true;
        m_state->loadingFeed = true;
        m_state->browseTitle = "Плейлисты YT";
        m_state->browsePlaylistId.clear();
        m_state->browsePlaylistCover.clear();
        m_state->errorText.clear();
        m_state->authStatus = "Синхронизация плейлистов YouTube Music...";
        m_state->authError.clear();
    }
    Job j;
    j.kind = JobKind::SyncAccountPlaylists;
    enqueueJob(std::move(j));
}

void YtMusicService::requestImportPlaylistByUrl(const std::string& urlOrId) {
    const std::string bid = switube::YtMusicClient::extractPlaylistIdFromInput(urlOrId);
    if (bid.empty()) {
        WriteGuard lk(m_state->mutex, m_state->revision);
        m_state->authError = "Введите ссылку на плейлист YouTube или ID вида PL...";
        return;
    }
    requestPlaylist(bid, "Импортированный плейлист");
}

void YtMusicService::loadRecentFromDisk(const std::shared_ptr<State>& st) {
    std::vector<switube::YtTrack> loaded;
    bool ok = false;
    {
        std::lock_guard<std::mutex> dlk(st->diskMutex);
        // H-15: Fall back to .bak if primary file is missing or corrupt.
        ok = parseRecentJsonFile(kRecentPath, loaded) ||
             parseRecentJsonFile(std::string(kRecentPath) + ".bak", loaded);
    }
    if (!ok) return;
    WriteGuard lk(st->mutex, st->revision);
    if (!st->recentTouchedByUser) {
        st->recent = std::move(loaded);
    }
}

void YtMusicService::saveRecentToDisk(const std::shared_ptr<State>& st, const std::vector<switube::YtTrack>& list) {
    std::lock_guard<std::mutex> dlk(st->diskMutex);
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& t : list) arr.push_back(trackToJson(t));
    writeTextSafeAtomic(kRecentPath, arr.dump(2) + "\n", "yt_recent");
}

void YtMusicService::loadPlaylistsFromDisk(const std::shared_ptr<State>& st) {
    std::vector<YtSavedPlaylist> loaded;
    {
        std::lock_guard<std::mutex> dlk(st->diskMutex);
        // H-15: Fall back to .bak if primary file is missing or corrupt.
        if (!parsePlaylistsJsonFile(kPlaylistsPath, loaded)) {
            parsePlaylistsJsonFile(std::string(kPlaylistsPath) + ".bak", loaded);
        }
    }

    // Always provide a starter "Liked Songs" playlist on first launch!
    if (loaded.empty()) {
        YtSavedPlaylist liked;
        liked.id = "liked";
        liked.name = "Понравившиеся";
        loaded.push_back(std::move(liked));
    }

    WriteGuard lk(st->mutex, st->revision);
    if (!st->playlistsTouchedByUser) {
        st->playlists = std::move(loaded);
    }
}

void YtMusicService::savePlaylistsToDisk(const std::shared_ptr<State>& st, const std::vector<YtSavedPlaylist>& lists) {
    std::lock_guard<std::mutex> dlk(st->diskMutex);
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& pl : lists) {
        nlohmann::json tArr = nlohmann::json::array();
        for (const auto& t : pl.tracks) tArr.push_back(trackToJson(t));
        arr.push_back({
            {"id", pl.id},
            {"name", pl.name},
            {"browseId", pl.browseId},
            {"coverUrl", pl.coverUrl},
            {"remoteTrackCount", pl.remoteTrackCount},
            {"tracks", std::move(tArr)}
        });
    }
    writeTextSafeAtomic(kPlaylistsPath, arr.dump(2) + "\n", "yt_playlists");
}

void YtMusicService::saveWorkerLoop(std::shared_ptr<State> st) {
    moveToWorkerCores();
    while (true) {
        bool doAuth = false;
        switube::YtAuthConfig authCopy;
        bool doRecent = false;
        std::vector<switube::YtTrack> recentCopy;
        bool doPlaylists = false;
        std::vector<YtSavedPlaylist> playlistsCopy;
        std::deque<std::string> deletesCopy;
        {
            std::unique_lock<std::mutex> lk(st->mutex);
            st->saveCv.wait(lk, [&]() {
                return st->stop.load(std::memory_order_acquire) ||
                       st->dirtyAuth || st->dirtyRecent || st->dirtyPlaylists ||
                       !st->pendingDeletes.empty();
            });
            if (st->dirtyAuth) {
                doAuth = true;
                authCopy = st->pendingAuth;
                st->dirtyAuth = false;
            }
            if (st->dirtyRecent) {
                doRecent = true;
                recentCopy = std::move(st->pendingRecent);
                st->dirtyRecent = false;
            }
            if (st->dirtyPlaylists) {
                doPlaylists = true;
                playlistsCopy = std::move(st->pendingPlaylists);
                st->dirtyPlaylists = false;
            }
            if (!st->pendingDeletes.empty()) {
                deletesCopy.swap(st->pendingDeletes);
            }
            if (!doAuth && !doRecent && !doPlaylists && deletesCopy.empty() &&
                st->stop.load(std::memory_order_acquire)) {
                break;
            }
        }
        if (doAuth)      saveAuthToDisk(st, authCopy);
        if (doRecent)    saveRecentToDisk(st, recentCopy);
        if (doPlaylists) savePlaylistsToDisk(st, playlistsCopy);
        if (!deletesCopy.empty()) {
            std::lock_guard<std::mutex> dlk(st->diskMutex);
            bool removedAny = false;
            for (const auto& p : deletesCopy) {
                std::error_code ec;
                if (fs::remove(p, ec) && !ec) removedAny = true;
                ec.clear();
                fs::remove(p + ".bak", ec);
                ec.clear();
                fs::remove(p + ".tmp", ec);
            }
            if (removedAny) {
                switchu::commitSdCard("yt_delete");
            }
        }
    }
}

std::string YtMusicService::offlineFilePath(const std::string& videoId) {
    if (!validVideoId(videoId)) return {};
    return std::string(kDownloadsDir) + "/" + videoId + ".aac";
}

bool YtMusicService::isTrackDownloaded(const std::string& videoId) const {
    if (!validVideoId(videoId)) return false;
    std::lock_guard<std::mutex> lk(m_state->mutex);
    return m_state->downloadedIds.find(videoId) != m_state->downloadedIds.end();
}

bool YtMusicService::deleteDownloadedTrack(const std::string& videoId) {
    const std::string p = offlineFilePath(videoId);
    if (p.empty()) return false;
    initialize();
    bool erased = false;
    {
        WriteGuard lk(m_state->mutex, m_state->revision);
        erased = (m_state->downloadedIds.erase(videoId) > 0);
        m_state->deletedDownloadIds.insert(videoId);
        // H-16: Offload SD delete + commitSdCard() onto save worker (zero UI-thread hitch!).
        m_state->pendingDeletes.push_back(p);
    }
    m_state->saveCv.notify_one();
    return erased;
}

void YtMusicService::downloadTrack(const switube::YtTrack& track) {
    if (!validVideoId(track.id) || track.isPlaylist || track.isArtist) return;
    if (isTrackDownloaded(track.id)) {
        WriteGuard lk(m_state->mutex, m_state->revision);
        m_state->statusText = "Уже скачано: " + track.title;
        return;
    }
    initialize();
    {
        WriteGuard lk(m_state->mutex, m_state->revision);
        m_state->deletedDownloadIds.erase(track.id);
        m_state->downloading = true;
        m_state->downloadingTitle = track.title;
        m_state->statusText = "Скачивание: " + track.title + "...";
        m_state->errorText.clear();
        m_state->dlJobs.push_back(cleanTrack(track));
    }
    m_state->dlCv.notify_one();
}

void YtMusicService::recordRecentLocked(State& st, const switube::YtTrack& track) {
    if (track.id.size() != 11 || track.isPlaylist || track.isArtist) return;
    st.recentTouchedByUser = true;
    st.recent.erase(std::remove_if(st.recent.begin(), st.recent.end(),
                                   [&](const switube::YtTrack& x) { return x.id == track.id; }),
                    st.recent.end());
    st.recent.insert(st.recent.begin(), track);
    if (st.recent.size() > kMaxRecentTracks) st.recent.resize(kMaxRecentTracks);
}

void YtMusicService::enqueueJobToState(const std::shared_ptr<State>& st, Job j) {
    {
        WriteGuard lk(st->mutex, st->revision);
        if (j.kind == JobKind::ResolveAndPlay) {
            st->jobs.erase(std::remove_if(st->jobs.begin(), st->jobs.end(),
                                          [](const Job& x) {
                                              return x.kind == JobKind::ResolveAndPlay ||
                                                     x.kind == JobKind::StopPlayback;
                                          }),
                           st->jobs.end());
            st->jobs.push_front(std::move(j));
        } else if (j.kind == JobKind::StopPlayback) {
            st->jobs.erase(std::remove_if(st->jobs.begin(), st->jobs.end(),
                                          [](const Job& x) {
                                              return x.kind == JobKind::ResolveAndPlay ||
                                                     x.kind == JobKind::StopPlayback;
                                          }),
                           st->jobs.end());
            st->jobs.push_front(std::move(j));
        } else {
            st->jobs.push_back(std::move(j));
        }
    }
    st->jobCv.notify_one();
}

void YtMusicService::enqueueJob(Job j) {
    initialize();
    enqueueJobToState(m_state, std::move(j));
}

void YtMusicService::requestHomeFeed() {
    {
        WriteGuard lk(m_state->mutex, m_state->revision);
        m_state->loadingFeed = true;
        m_state->browseTitle = "Home Feed";
        m_state->browsePlaylistId.clear();
        m_state->browsePlaylistCover.clear();
        m_state->errorText.clear();
    }
    Job j;
    j.kind = JobKind::HomeFeed;
    j.title = "Home Feed";
    enqueueJob(std::move(j));
}

void YtMusicService::requestSearch(const std::string& query, switube::YtSearchFilter filter) {
    if (query.empty()) return;
    {
        WriteGuard lk(m_state->mutex, m_state->revision);
        m_state->loadingFeed = true;
        m_state->browseTitle = "Search: " + query;
        m_state->browsePlaylistId.clear();
        m_state->browsePlaylistCover.clear();
        m_state->errorText.clear();
    }
    Job j;
    j.kind = JobKind::Search;
    j.arg = query;
    j.title = "Search: " + query;
    j.filter = filter;
    enqueueJob(std::move(j));
}

void YtMusicService::requestPlaylist(const std::string& browseId, const std::string& title,
                                     const std::string& coverUrl) {
    if (browseId.empty()) return;
    {
        WriteGuard lk(m_state->mutex, m_state->revision);
        m_state->loadingFeed = true;
        m_state->browseTitle = title.empty() ? "Плейлист" : title;
        m_state->browsePlaylistId = browseId;
        m_state->browsePlaylistCover = coverUrl;
        m_state->errorText.clear();
    }
    Job j;
    j.kind = JobKind::Playlist;
    j.arg = browseId;
    j.title = title.empty() ? "Плейлист" : title;
    j.coverUrl = coverUrl;
    enqueueJob(std::move(j));
}

void YtMusicService::playFromBrowse(int index) {
    switube::YtTrack picked;
    int qIdx = -1;
    uint64_t myGen = 0;
    {
        WriteGuard lk(m_state->mutex, m_state->revision);
        if (index < 0 || index >= static_cast<int>(m_state->browseItems.size())) return;
        const auto& item = m_state->browseItems[index];
        if (item.isPlaylist || item.isArtist) return;

        m_state->queue.clear();
        for (size_t i = 0; i < m_state->browseItems.size(); ++i) {
            if (m_state->browseItems[i].isPlaylist || m_state->browseItems[i].isArtist) continue;
            if (static_cast<int>(i) == index) qIdx = static_cast<int>(m_state->queue.size());
            m_state->queue.push_back(m_state->browseItems[i]);
        }
        if (qIdx < 0 || qIdx >= static_cast<int>(m_state->queue.size())) return;
        m_state->queueIndex = qIdx;
        m_state->current = m_state->queue[qIdx];
        picked = m_state->current;
        recordRecentLocked(*m_state, picked);
        scheduleSaveRecentLocked(*m_state);
        m_state->streamRetryCount = 0;
        m_state->streamRetryCountAtomic.store(0, std::memory_order_relaxed);
        m_state->loadingPlay = true;
        m_state->statusText = "Загрузка потока...";
        m_state->errorText.clear();
        myGen = ++m_state->playGen;
    }
    Job j;
    j.kind = JobKind::ResolveAndPlay;
    j.track = picked;
    j.queueIdx = qIdx;
    j.playGen = myGen;
    enqueueJob(std::move(j));
    m_state->saveCv.notify_one();
}

void YtMusicService::playFromSpeedDial(int index) {
    switube::YtTrack picked;
    int qIdx = -1;
    uint64_t myGen = 0;
    {
        WriteGuard lk(m_state->mutex, m_state->revision);
        if (index < 0 || index >= static_cast<int>(m_state->speedDial.size())) return;
        picked = m_state->speedDial[index];
        if (picked.isPlaylist) {
            // Release lock before requesting playlist
        } else if (!picked.isArtist && picked.id.size() == 11) {
            m_state->queue.clear();
            for (const auto& t : m_state->speedDial) {
                if (!t.isPlaylist && !t.isArtist && t.id.size() == 11) {
                    if (t.id == picked.id && qIdx < 0) qIdx = static_cast<int>(m_state->queue.size());
                    m_state->queue.push_back(t);
                }
            }
            for (const auto& t : m_state->browseItems) {
                if (t.isPlaylist || t.isArtist || t.id.size() != 11) continue;
                bool dup = false;
                for (const auto& ex : m_state->queue) if (ex.id == t.id) { dup = true; break; }
                if (!dup) m_state->queue.push_back(t);
                if (m_state->queue.size() >= 45) break;
            }
            if (qIdx < 0) {
                m_state->queue.insert(m_state->queue.begin(), picked);
                qIdx = 0;
            }
            m_state->queueIndex = qIdx;
            m_state->current = picked;
            m_state->streamRetryCount = 0;
            m_state->streamRetryCountAtomic.store(0, std::memory_order_relaxed);
            m_state->loadingPlay = true;
            m_state->currentOffline = (m_state->downloadedIds.find(picked.id) != m_state->downloadedIds.end());
            m_state->statusText = m_state->currentOffline ? ("С SD: " + picked.title) : ("Загрузка: " + picked.title + "...");
            m_state->errorText.clear();
            myGen = ++m_state->playGen;
            recordRecentLocked(*m_state, picked);
            scheduleSaveRecentLocked(*m_state);
        }
    }
    if (picked.isPlaylist) {
        if (picked.id == "VLLM") requestLikedSongs();
        else requestPlaylist(picked.id, picked.title, picked.imageUrl);
        return;
    }
    if (qIdx >= 0) {
        Job j;
        j.kind = JobKind::ResolveAndPlay;
        j.track = picked;
        j.queueIdx = qIdx;
        j.playGen = myGen;
        enqueueJob(std::move(j));
        m_state->saveCv.notify_one();
    }
}

void YtMusicService::mergeRemotePlaylistsIntoLibrary(const std::shared_ptr<State>& st,
                                                     const std::vector<switube::YtTrack>& remotePls) {
    if (remotePls.empty()) return;
    {
        WriteGuard lk(st->mutex, st->revision);
        st->playlistsTouchedByUser = true;
        for (const auto& rpl : remotePls) {
            if (rpl.id.empty() || rpl.title.empty()) continue;
            int parsedCount = 0;
            if (!rpl.artist.empty()) {
                std::sscanf(rpl.artist.c_str(), "%d", &parsedCount);
            }
            bool matched = false;
            for (auto& existing : st->playlists) {
                if ((!existing.browseId.empty() && existing.browseId == rpl.id) ||
                    (rpl.id == "VLLM" && existing.id == "liked")) {
                    existing.name = rpl.title;
                    existing.browseId = rpl.id;
                    if (!rpl.imageUrl.empty()) existing.coverUrl = rpl.imageUrl;
                    if (parsedCount > 0) existing.remoteTrackCount = parsedCount;
                    matched = true;
                    break;
                }
            }
            if (!matched) {
                YtSavedPlaylist pl;
                pl.id = makePlaylistId();
                pl.name = rpl.title;
                pl.browseId = rpl.id;
                pl.coverUrl = rpl.imageUrl;
                pl.remoteTrackCount = parsedCount;
                st->playlists.push_back(std::move(pl));
            }
        }
        scheduleSavePlaylistsLocked(*st);
    }
    st->saveCv.notify_one();
}

void YtMusicService::rebuildSpeedDialLocked(State& st, const std::vector<switube::YtTrack>& preferred) {
    std::vector<switube::YtTrack> dial;
    auto pushUnique = [&](const switube::YtTrack& t) {
        if (t.id.empty() || t.title.empty() || t.isArtist) return;
        for (const auto& ex : dial) {
            if (ex.id == t.id) return;
        }
        dial.push_back(t);
    };
    for (const auto& t : preferred) {
        pushUnique(t);
        if (dial.size() >= 5) break;
    }
    for (const auto& t : st.recent) {
        if (dial.size() >= 5) break;
        pushUnique(t);
    }
    for (const auto& pl : st.playlists) {
        if (dial.size() >= 5) break;
        if (pl.browseId.empty() && pl.tracks.empty()) continue;
        switube::YtTrack card;
        card.id = pl.browseId.empty() ? pl.id : pl.browseId;
        card.title = pl.name;
        card.artist = std::to_string(std::max<int>(static_cast<int>(pl.tracks.size()), pl.remoteTrackCount)) + " тр.";
        card.imageUrl = !pl.coverUrl.empty() ? pl.coverUrl : (!pl.tracks.empty() ? pl.tracks[0].imageUrl : "");
        card.isPlaylist = true;
        if (!pl.browseId.empty()) pushUnique(card);
    }
    for (const auto& t : st.browseItems) {
        if (dial.size() >= 5) break;
        pushUnique(t);
    }
    st.speedDial = std::move(dial);
}

void YtMusicService::playFromQueue(int index) {
    playFromQueueInternal(index, /*isRetry=*/false);
}

void YtMusicService::playFromQueueInternal(int index, bool isRetry) {
    switube::YtTrack picked;
    uint64_t myGen = 0;
    {
        WriteGuard lk(m_state->mutex, m_state->revision);
        if (index < 0 || index >= static_cast<int>(m_state->queue.size())) return;
        m_state->queueIndex = index;
        m_state->current = m_state->queue[index];
        picked = m_state->current;
        recordRecentLocked(*m_state, picked);
        scheduleSaveRecentLocked(*m_state);
        // M-14: Reset retry budget ONLY on a new track, NEVER on a 403/410 retry (prevents infinite loop!).
        if (!isRetry) {
            m_state->streamRetryCount = 0;
            m_state->streamRetryCountAtomic.store(0, std::memory_order_relaxed);
        }
        m_state->loadingPlay = true;
        m_state->statusText = isRetry ? "Обновление адреса аудиопотока..." : "Загрузка потока...";
        m_state->errorText.clear();
        myGen = ++m_state->playGen;
    }
    Job j;
    j.kind = JobKind::ResolveAndPlay;
    j.track = picked;
    j.queueIdx = index;
    j.playGen = myGen;
    enqueueJob(std::move(j));
    m_state->saveCv.notify_one();
}

void YtMusicService::playFromRecent(int index) {
    switube::YtTrack picked;
    int qIdx = -1;
    uint64_t myGen = 0;
    {
        WriteGuard lk(m_state->mutex, m_state->revision);
        if (index < 0 || index >= static_cast<int>(m_state->recent.size())) return;
        m_state->queue = m_state->recent;
        qIdx = index;
        m_state->queueIndex = qIdx;
        m_state->current = m_state->queue[qIdx];
        picked = m_state->current;
        recordRecentLocked(*m_state, picked);
        scheduleSaveRecentLocked(*m_state);
        m_state->streamRetryCount = 0;
        m_state->streamRetryCountAtomic.store(0, std::memory_order_relaxed);
        m_state->loadingPlay = true;
        m_state->statusText = "Загрузка потока...";
        m_state->errorText.clear();
        myGen = ++m_state->playGen;
    }
    Job j;
    j.kind = JobKind::ResolveAndPlay;
    j.track = picked;
    j.queueIdx = qIdx;
    j.playGen = myGen;
    enqueueJob(std::move(j));
    m_state->saveCv.notify_one();
}

void YtMusicService::playFromPlaylist(int playlistIdx, int trackIdx) {
    switube::YtTrack picked;
    int qIdx = -1;
    uint64_t myGen = 0;
    {
        WriteGuard lk(m_state->mutex, m_state->revision);
        if (playlistIdx < 0 || playlistIdx >= static_cast<int>(m_state->playlists.size())) return;
        const auto& pl = m_state->playlists[playlistIdx];
        if (pl.tracks.empty()) return;
        qIdx = std::clamp(trackIdx, 0, static_cast<int>(pl.tracks.size()) - 1);
        m_state->queue = pl.tracks;
        m_state->queueIndex = qIdx;
        m_state->current = m_state->queue[qIdx];
        picked = m_state->current;
        recordRecentLocked(*m_state, picked);
        scheduleSaveRecentLocked(*m_state);
        m_state->streamRetryCount = 0;
        m_state->streamRetryCountAtomic.store(0, std::memory_order_relaxed);
        m_state->loadingPlay = true;
        m_state->statusText = "Загрузка потока...";
        m_state->errorText.clear();
        myGen = ++m_state->playGen;
    }
    Job j;
    j.kind = JobKind::ResolveAndPlay;
    j.track = picked;
    j.queueIdx = qIdx;
    j.playGen = myGen;
    enqueueJob(std::move(j));
    m_state->saveCv.notify_one();
}

void YtMusicService::addToQueue(const switube::YtTrack& track) {
    if (track.isPlaylist || track.isArtist || track.id.empty()) return;
    WriteGuard lk(m_state->mutex, m_state->revision);
    m_state->queue.push_back(track);
}

// ── Saved Playlists CRUD ─────────────────────────────────────────────────────

int YtMusicService::createPlaylist(const std::string& name, const std::string& browseId,
                                   const std::string& coverUrl) {
    initialize();
    std::string cleanName = CleanDiscordText(name);
    if (cleanName.empty()) return -1;
    std::string createdId;
    bool shouldPush = false;
    int idx = -1;
    {
        WriteGuard lk(m_state->mutex, m_state->revision);
        m_state->playlistsTouchedByUser = true;
        YtSavedPlaylist pl;
        pl.id = makePlaylistId();
        createdId = pl.id;
        pl.name = cleanName;
        pl.browseId = browseId;
        pl.coverUrl = coverUrl;
        m_state->playlists.push_back(std::move(pl));
        idx = static_cast<int>(m_state->playlists.size()) - 1;
        shouldPush = browseId.empty() && m_state->auth.isSignedIn();
        scheduleSavePlaylistsLocked(*m_state);
    }
    m_state->saveCv.notify_one();
    if (shouldPush) {
        Job j;
        j.kind = JobKind::PushCreatePlaylist;
        j.arg = createdId;
        j.title = cleanName;
        enqueueJob(std::move(j));
    }
    return idx;
}

bool YtMusicService::deletePlaylist(int playlistIdx) {
    initialize();
    std::string localPlId;
    std::string remoteBrowseId;
    std::string delName;
    bool shouldPush = false;
    {
        WriteGuard lk(m_state->mutex, m_state->revision);
        if (playlistIdx < 0 || playlistIdx >= static_cast<int>(m_state->playlists.size())) return false;
        const auto& target = m_state->playlists[playlistIdx];
        if (target.id == "liked" || target.browseId == "VLLM") return false;
        m_state->playlistsTouchedByUser = true;
        localPlId = target.id;
        remoteBrowseId = target.browseId;
        delName = target.name;
        shouldPush = m_state->auth.isSignedIn();
        m_state->playlists.erase(m_state->playlists.begin() + playlistIdx);
        scheduleSavePlaylistsLocked(*m_state);
    }
    m_state->saveCv.notify_one();
    if (shouldPush) {
        Job j;
        j.kind = JobKind::PushDeletePlaylist;
        j.arg = remoteBrowseId;
        j.localPlId = localPlId;
        j.title = delName;
        enqueueJob(std::move(j));
    }
    return true;
}

bool YtMusicService::renamePlaylist(int playlistIdx, const std::string& newName) {
    initialize();
    std::string cleanName = CleanDiscordText(newName);
    if (cleanName.empty()) return false;
    {
        WriteGuard lk(m_state->mutex, m_state->revision);
        if (playlistIdx < 0 || playlistIdx >= static_cast<int>(m_state->playlists.size())) return false;
        m_state->playlistsTouchedByUser = true;
        m_state->playlists[playlistIdx].name = cleanName;
        scheduleSavePlaylistsLocked(*m_state);
    }
    m_state->saveCv.notify_one();
    return true;
}

bool YtMusicService::addTrackToPlaylist(int playlistIdx, const switube::YtTrack& track) {
    if (track.id.size() != 11 || track.isPlaylist || track.isArtist) return false;
    initialize();
    std::string localPlId;
    std::string plName;
    bool shouldPush = false;
    {
        WriteGuard lk(m_state->mutex, m_state->revision);
        if (playlistIdx < 0 || playlistIdx >= static_cast<int>(m_state->playlists.size())) return false;
        auto& pl = m_state->playlists[playlistIdx];
        for (const auto& t : pl.tracks) {
            if (t.id == track.id) return false;
        }
        if (pl.tracks.size() >= kMaxPlaylistTracks) return false;
        m_state->playlistsTouchedByUser = true;
        pl.tracks.push_back(cleanTrack(track));
        pl.remoteTrackCount = std::max<int>(pl.remoteTrackCount, static_cast<int>(pl.tracks.size()));
        if (pl.coverUrl.empty() && !track.imageUrl.empty()) {
            pl.coverUrl = track.imageUrl;
        }
        localPlId = pl.id;
        plName = pl.name;
        shouldPush = m_state->auth.isSignedIn();
        scheduleSavePlaylistsLocked(*m_state);
    }
    m_state->saveCv.notify_one();
    if (shouldPush) {
        Job j;
        j.kind = JobKind::PushAddTrack;
        j.arg = localPlId;
        j.title = plName;
        j.track = track;
        enqueueJob(std::move(j));
    }
    return true;
}

bool YtMusicService::removeTrackFromPlaylist(int playlistIdx, int trackIdx) {
    initialize();
    std::string localPlId;
    std::string remoteBrowseId;
    std::string plName;
    switube::YtTrack removedTrack;
    bool shouldPush = false;
    {
        WriteGuard lk(m_state->mutex, m_state->revision);
        if (playlistIdx < 0 || playlistIdx >= static_cast<int>(m_state->playlists.size())) return false;
        auto& pl = m_state->playlists[playlistIdx];
        if (trackIdx < 0 || trackIdx >= static_cast<int>(pl.tracks.size())) return false;
        m_state->playlistsTouchedByUser = true;
        removedTrack = pl.tracks[trackIdx];
        localPlId = pl.id;
        remoteBrowseId = (pl.id == "liked") ? "VLLM" : pl.browseId;
        plName = pl.name;
        shouldPush = m_state->auth.isSignedIn();
        pl.tracks.erase(pl.tracks.begin() + trackIdx);
        pl.remoteTrackCount = static_cast<int>(pl.tracks.size());
        scheduleSavePlaylistsLocked(*m_state);
    }
    m_state->saveCv.notify_one();
    if (shouldPush) {
        Job j;
        j.kind = JobKind::PushRemoveTrack;
        j.arg = remoteBrowseId;
        j.localPlId = localPlId;
        j.title = plName;
        j.track = removedTrack;
        enqueueJob(std::move(j));
    }
    return true;
}

int YtMusicService::saveTracksAsPlaylistState(const std::shared_ptr<State>& st,
                                              const std::string& name,
                                              const std::vector<switube::YtTrack>& tracks,
                                              const std::string& browseId,
                                              const std::string& coverUrl,
                                              std::vector<Job>& outPushJobs) {
    std::string cleanName = CleanDiscordText(name);
    if (cleanName.empty()) cleanName = "Сохранённый плейлист";

    std::vector<switube::YtTrack> filtered;
    filtered.reserve(tracks.size());
    for (const auto& t : tracks) {
        if (t.isPlaylist || t.isArtist || t.id.size() != 11) continue;
        bool dup = false;
        for (const auto& ex : filtered) {
            if (ex.id == t.id) { dup = true; break; }
        }
        if (!dup) {
            filtered.push_back(cleanTrack(t));
            if (filtered.size() >= kMaxPlaylistTracks) break;
        }
    }
    if (filtered.empty()) return -1;

    std::string createdLocalId;
    std::vector<switube::YtTrack> pushTracks;
    bool shouldPushNew = false;
    int idx = -1;
    {
        WriteGuard lk(st->mutex, st->revision);
        st->playlistsTouchedByUser = true;
        if (!browseId.empty()) {
            for (size_t i = 0; i < st->playlists.size(); ++i) {
                if (st->playlists[i].browseId == browseId ||
                    (browseId == "VLLM" && st->playlists[i].id == "liked")) {
                    st->playlists[i].name = cleanName;
                    st->playlists[i].browseId = browseId;
                    st->playlists[i].tracks = std::move(filtered);
                    st->playlists[i].remoteTrackCount = std::max<int>(
                        st->playlists[i].remoteTrackCount, static_cast<int>(st->playlists[i].tracks.size()));
                    if (!coverUrl.empty()) st->playlists[i].coverUrl = coverUrl;
                    else if (st->playlists[i].coverUrl.empty() && !st->playlists[i].tracks.empty())
                        st->playlists[i].coverUrl = st->playlists[i].tracks[0].imageUrl;
                    idx = static_cast<int>(i);
                    break;
                }
            }
        }
        if (idx < 0) {
            YtSavedPlaylist pl;
            pl.id = (browseId == "VLLM") ? "liked" : makePlaylistId();
            createdLocalId = pl.id;
            pl.name = cleanName;
            pl.browseId = browseId;
            pl.coverUrl = !coverUrl.empty() ? coverUrl : filtered[0].imageUrl;
            pl.tracks = std::move(filtered);
            pl.remoteTrackCount = static_cast<int>(pl.tracks.size());
            if (browseId.empty() && st->auth.isSignedIn()) {
                shouldPushNew = true;
                pushTracks = pl.tracks;
            }
            st->playlists.push_back(std::move(pl));
            idx = static_cast<int>(st->playlists.size()) - 1;
        }
        scheduleSavePlaylistsLocked(*st);
    }
    st->saveCv.notify_one();
    if (shouldPushNew && !createdLocalId.empty()) {
        Job cj;
        cj.kind = JobKind::PushCreatePlaylist;
        cj.arg = createdLocalId;
        cj.title = cleanName;
        outPushJobs.push_back(std::move(cj));
        for (size_t i = 0; i < pushTracks.size() && i < 25; ++i) {
            Job aj;
            aj.kind = JobKind::PushAddTrack;
            aj.arg = createdLocalId;
            aj.title = cleanName;
            aj.track = pushTracks[i];
            outPushJobs.push_back(std::move(aj));
        }
    }
    return idx;
}

int YtMusicService::saveTracksAsPlaylist(const std::string& name,
                                         const std::vector<switube::YtTrack>& tracks,
                                         const std::string& browseId,
                                         const std::string& coverUrl) {
    initialize();
    std::vector<Job> pushJobs;
    int idx = saveTracksAsPlaylistState(m_state, name, tracks, browseId, coverUrl, pushJobs);
    for (auto& j : pushJobs) {
        enqueueJob(std::move(j));
    }
    return idx;
}

void YtMusicService::saveRemotePlaylist(const std::string& browseId, const std::string& title,
                                        const std::string& coverUrl) {
    if (browseId.empty()) return;
    {
        WriteGuard lk(m_state->mutex, m_state->revision);
        m_state->syncingPlaylist = true;
        m_state->statusText = "Загрузка плейлиста \"" + (title.empty() ? "Плейлист" : title) + "\"...";
    }
    Job j;
    j.kind = JobKind::SaveRemotePlaylist;
    j.arg = browseId;
    j.title = title.empty() ? "Сохранённый плейлист" : title;
    j.coverUrl = coverUrl;
    enqueueJob(std::move(j));
}

void YtMusicService::togglePause() {
    auto& player = switube::YtAudioPlayer::getInstance();
    if (!player.isPlaying() && !player.isPaused()) return;
    if (player.isPaused()) player.resume();
    else player.pause();
}

YtRepeatMode YtMusicService::cycleRepeatMode() {
    WriteGuard lk(m_state->mutex, m_state->revision);
    int nextMode = (static_cast<int>(m_state->repeatMode) + 1) % 3;
    m_state->repeatMode = static_cast<YtRepeatMode>(nextMode);
    return m_state->repeatMode;
}

bool YtMusicService::toggleShuffle() {
    WriteGuard lk(m_state->mutex, m_state->revision);
    m_state->shuffle = !m_state->shuffle;
    return m_state->shuffle;
}

bool YtMusicService::removeFromQueue(int index) {
    WriteGuard lk(m_state->mutex, m_state->revision);
    if (index < 0 || index >= static_cast<int>(m_state->queue.size())) return false;
    m_state->queue.erase(m_state->queue.begin() + index);
    if (m_state->queue.empty()) {
        m_state->queueIndex = -1;
    } else if (index < m_state->queueIndex) {
        --m_state->queueIndex;
    } else if (index == m_state->queueIndex) {
        m_state->queueIndex = index - 1;
    }
    return true;
}

void YtMusicService::seekTo(uint32_t positionMs) {
    auto& player = switube::YtAudioPlayer::getInstance();
    if (!player.isPlaying()) return;
    player.seekTo(positionMs);
}

void YtMusicService::next() {
    int target = -1;
    {
        WriteGuard lk(m_state->mutex, m_state->revision);
        if (m_state->queue.empty()) return;
        const int sz = static_cast<int>(m_state->queue.size());
        if (m_state->shuffle && sz > 1) {
            static std::mt19937 rng{static_cast<uint32_t>(std::time(nullptr))};
            std::uniform_int_distribution<int> dist(0, sz - 2);
            int pick = dist(rng);
            if (pick >= m_state->queueIndex) ++pick;
            target = pick;
        } else {
            target = (m_state->queueIndex + 1) % sz;
        }
    }
    playFromQueue(target);
}

void YtMusicService::prev() {
    int target = -1;
    {
        WriteGuard lk(m_state->mutex, m_state->revision);
        if (m_state->queue.empty()) return;
        target = (m_state->queueIndex <= 0) ? (static_cast<int>(m_state->queue.size()) - 1) : (m_state->queueIndex - 1);
    }
    playFromQueue(target);
}

void YtMusicService::stop() {
    uint64_t myGen = 0;
    const bool workerRunning = m_started.load(std::memory_order_acquire);
    {
        WriteGuard lk(m_state->mutex, m_state->revision);
        m_state->loadingPlay = false;
        m_state->currentOffline = false;
        m_state->statusText.clear();
        m_state->streamRetryCount = 0;
        m_state->streamRetryCountAtomic.store(0, std::memory_order_relaxed);
        myGen = ++m_state->playGen;
    }
    // H-11/H-16: Immediately stop audio & clear playing state without blocking the UI thread on DNS/join!
    switube::YtAudioPlayer::getInstance().requestStopNonBlocking();
    if (workerRunning) {
        Job j;
        j.kind = JobKind::StopPlayback;
        j.playGen = myGen;
        enqueueJobToState(m_state, std::move(j));
    }
}

void YtMusicService::setPaused(bool paused) {
    auto& player = switube::YtAudioPlayer::getInstance();
    if (!player.isPlaying() && !player.isPaused()) return;
    if (paused) player.pause();
    else player.resume();
}

void YtMusicService::setVolume(float vol) {
    switube::YtAudioPlayer::getInstance().setVolume(std::clamp(vol, 0.f, 1.f));
}

bool YtMusicService::isActive() const {
    auto& player = switube::YtAudioPlayer::getInstance();
    if (player.isPlaying() || player.isPaused()) return true;
    std::lock_guard<std::mutex> lk(m_state->mutex);
    return m_state->loadingPlay;
}

YtNowPlayingSummary YtMusicService::nowPlayingSummary() const {
    YtNowPlayingSummary out;
    auto& player = switube::YtAudioPlayer::getInstance();
    out.playing    = player.isPlaying();
    out.paused     = player.isPaused();
    out.positionMs = player.getPositionMs();
    out.durationMs = player.getDurationMs();
    std::lock_guard<std::mutex> lk(m_state->mutex);
    out.loadingPlay = m_state->loadingPlay;
    out.shuffle     = m_state->shuffle;
    out.offline     = m_state->currentOffline;
    out.repeatMode  = m_state->repeatMode;
    out.id          = m_state->current.id;
    out.title       = m_state->current.title;
    out.artist      = m_state->current.artist;
    if (out.durationMs == 0) out.durationMs = m_state->current.durationMs;
    return out;
}

void YtMusicService::update() {
    if (!m_oauthWorkers.empty()) {
        reapFinishedOAuthWorkers();
    }

    auto& player = switube::YtAudioPlayer::getInstance();
    // M-14: Reset 403/410 stream retry budget once playback runs healthily past 3 seconds!
    if (m_state->streamRetryCountAtomic.load(std::memory_order_relaxed) != 0 &&
        player.isPlaying() && player.getPositionMs() > 3000) {
        std::lock_guard<std::mutex> lk(m_state->mutex);
        m_state->streamRetryCount = 0;
        m_state->streamRetryCountAtomic.store(0, std::memory_order_relaxed);
    }

    if (m_state->trackFinished.exchange(false, std::memory_order_acq_rel)) {
        YtRepeatMode mode = YtRepeatMode::Off;
        bool shuffle = false;
        int curIdx = -1;
        int qSize = 0;
        {
            WriteGuard lk(m_state->mutex, m_state->revision);
            mode = m_state->repeatMode;
            shuffle = m_state->shuffle;
            curIdx = m_state->queueIndex;
            qSize = static_cast<int>(m_state->queue.size());
        }
        if (qSize > 0) {
            if (mode == YtRepeatMode::One && curIdx >= 0 && curIdx < qSize) {
                playFromQueue(curIdx);
            } else if (shuffle && qSize > 1) {
                next();
            } else if (mode == YtRepeatMode::All) {
                playFromQueue((curIdx + 1) % qSize);
            } else if (curIdx + 1 < qSize) {
                playFromQueue(curIdx + 1);
            }
        }
    }
    std::string err = player.takeError();
    if (!err.empty()) {
        bool retryNow = false;
        int retryIdx = -1;
        {
            WriteGuard lk(m_state->mutex, m_state->revision);
            if ((err.find("403") != std::string::npos || err.find("410") != std::string::npos) &&
                m_state->streamRetryCount == 0 && !m_state->currentOffline &&
                m_state->queueIndex >= 0 && m_state->queueIndex < static_cast<int>(m_state->queue.size())) {
                m_state->streamRetryCount = 1;
                m_state->streamRetryCountAtomic.store(1, std::memory_order_relaxed);
                retryIdx = m_state->queueIndex;
                retryNow = true;
                m_state->statusText = "Обновление адреса аудиопотока...";
            } else {
                m_state->errorText = err;
                m_state->loadingPlay = false;
                m_state->streamRetryCount = 0;
                m_state->streamRetryCountAtomic.store(0, std::memory_order_relaxed);
            }
        }
        if (retryNow && retryIdx >= 0) {
            // M-14: Pass isRetry=true so streamRetryCount stays 1 and cannot loop forever!
            playFromQueueInternal(retryIdx, /*isRetry=*/true);
        }
    }
}

YtMusicSnapshot YtMusicService::snapshot() const {
    YtMusicSnapshot out;
    auto& player = switube::YtAudioPlayer::getInstance();
    out.playing    = player.isPlaying();
    out.paused     = player.isPaused();
    out.positionMs = player.getPositionMs();
    out.durationMs = player.getDurationMs();

    std::lock_guard<std::mutex> lk(m_state->mutex);
    out.initialized            = m_state->clientReady;
    out.loadingFeed            = m_state->loadingFeed;
    out.loadingPlay            = m_state->loadingPlay;
    out.syncingPlaylist        = m_state->syncingPlaylist;
    out.shuffle                = m_state->shuffle;
    out.offline                = m_state->currentOffline;
    out.downloading            = m_state->downloading;
    out.downloadingTitle       = m_state->downloadingTitle;
    out.repeatMode             = m_state->repeatMode;
    out.queueIndex             = m_state->queueIndex;
    out.browseTitle            = m_state->browseTitle;
    out.browsePlaylistId       = m_state->browsePlaylistId;
    out.browsePlaylistCover    = m_state->browsePlaylistCover;
    out.statusText             = m_state->statusText;
    out.errorText              = m_state->errorText;
    out.current                = m_state->current;
    out.speedDial              = m_state->speedDial;
    out.browseItems            = m_state->browseItems;
    out.queue                  = m_state->queue;
    out.recent                 = m_state->recent;
    out.playlists              = m_state->playlists;
    out.account.signedIn       = m_state->auth.isSignedIn();
    out.account.mode           = m_state->auth.mode;
    out.account.busy           = m_state->authBusy;
    out.account.oauthPolling   = m_state->oauthPolling;
    out.account.accountName    = m_state->auth.accountName;
    out.account.accountHandle  = m_state->auth.accountHandle;
    out.account.avatarUrl      = m_state->auth.avatarUrl;
    out.account.oauthClientId  = m_state->auth.oauthClientId;
    out.account.hasOAuthSecret = !m_state->auth.oauthClientSecret.empty();
    out.account.qrUrl          = m_state->qrUrl;
    out.account.qrUserCode     = m_state->qrUserCode;
    out.account.authStatus     = m_state->authStatus;
    out.account.authError      = m_state->authError;
    if (out.durationMs == 0) out.durationMs = out.current.durationMs;
    return out;
}

void YtMusicService::refreshSnapshot(YtMusicSnapshot& cache, uint64_t& lastRev) const {
    const uint64_t curRev = m_state->revision.load(std::memory_order_acquire);
    if (curRev != lastRev) {
        cache = snapshot();
        lastRev = curRev;
        return;
    }
    // Fast path (60 FPS): zero mutex locks and zero heap allocations — only refresh atomic playback counters!
    auto& player = switube::YtAudioPlayer::getInstance();
    cache.playing    = player.isPlaying();
    cache.paused     = player.isPaused();
    cache.positionMs = player.getPositionMs();
    const uint32_t pdur = player.getDurationMs();
    cache.durationMs = (pdur > 0) ? pdur : cache.current.durationMs;
}

std::string YtMusicService::downloadTrackToDisk(const std::shared_ptr<State>& st, const switube::YtTrack& track) {
    const std::string dst = offlineFilePath(track.id);
    if (dst.empty()) return "Неверный ID трека.";

    switube::AudioStreamUrl stream;
    if (!st->client.resolveAudioStream(track.id, stream) || stream.url.empty()) {
        return "Не удалось найти аудиопоток для загрузки.";
    }
    if (st->stop.load(std::memory_order_acquire)) return "Загрузка отменена.";

    std::error_code ec;
    fs::create_directories(kDownloadsDir, ec);
    const std::string tmp = dst + ".tmp";
    const std::string bak = dst + ".bak";
    FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) return "Не удалось создать файл на microSD.";

    size_t totalWritten = 0;
    std::string errMsg = switube::native::transferAudio(
        stream.url, stream.contentLength, st->stop,
        [&](std::span<const std::uint8_t> bytes) {
            if (bytes.empty()) return true;
            size_t n = std::fwrite(bytes.data(), 1, bytes.size(), f);
            totalWritten += n;
            return n == bytes.size();
        });
    const int flushRc = std::fflush(f);
    const int fErr = std::ferror(f);
    const int closeRc = std::fclose(f);
    if (flushRc != 0 || fErr != 0 || closeRc != 0) {
        if (errMsg.empty()) errMsg = "Ошибка записи файла на microSD.";
    }

    if (errMsg.empty() && !st->stop.load(std::memory_order_acquire) && totalWritten > 4096) {
        // H-15: Safe .tmp -> .bak -> dst -> checked commitSdCard -> remove .bak swap.
        std::lock_guard<std::mutex> dlk(st->diskMutex);
        bool hadExisting = false;
        ec.clear();
        if (fs::exists(dst, ec) && !ec) {
            fs::remove(bak, ec);
            ec.clear();
            fs::rename(dst, bak, ec);
            if (ec) {
                fs::remove(tmp, ec);
                return "Не удалось подготовить замену файла.";
            }
            hadExisting = true;
        }
        ec.clear();
        fs::rename(tmp, dst, ec);
        if (ec) {
            fs::remove(tmp, ec);
            if (hadExisting) {
                ec.clear();
                fs::rename(bak, dst, ec);
            }
            return "Не удалось сохранить файл.";
        }
        if (!switchu::commitSdCard("yt_download")) {
            if (hadExisting) {
                std::error_code rec;
                fs::remove(dst, rec);
                rec.clear();
                fs::rename(bak, dst, rec);
                switchu::commitSdCard("yt_download");
            }
            return "Не удалось завершить запись на microSD.";
        }
        if (hadExisting) {
            ec.clear();
            fs::remove(bak, ec);
            switchu::commitSdCard("yt_download");
        }
        return {};
    }

    fs::remove(tmp, ec);
    if (errMsg.empty()) errMsg = "Трек скачан не полностью.";
    return errMsg;
}

void YtMusicService::downloadWorkerLoop(std::shared_ptr<State> st) {
    moveToWorkerCores();
    // H-10: Bind thread-local curl cancel flag so resolveAudioStream() aborts cleanly on shutdown!
    CancelGuard cancelGuard(&st->stop);

    while (!st->stop.load(std::memory_order_acquire)) {
        switube::YtTrack track;
        {
            std::unique_lock<std::mutex> lk(st->mutex);
            st->dlCv.wait(lk, [&]() {
                return st->stop.load(std::memory_order_acquire) || !st->dlJobs.empty();
            });
            if (st->stop.load(std::memory_order_acquire)) break;
            track = std::move(st->dlJobs.front());
            st->dlJobs.pop_front();
            st->downloading = true;
            st->downloadingTitle = track.title;
            st->revision.fetch_add(1, std::memory_order_release);
        }

        std::string errMsg = downloadTrackToDisk(st, track);
        WriteGuard lk(st->mutex, st->revision);
        st->downloading = !st->dlJobs.empty();
        if (!st->downloading) st->downloadingTitle.clear();
        if (errMsg.empty()) {
            st->downloadedIds.insert(track.id);
            st->deletedDownloadIds.erase(track.id);
            st->statusText = "Скачано: " + track.title;
            st->errorText.clear();
        } else if (!st->stop.load(std::memory_order_acquire)) {
            st->errorText = errMsg;
        }
    }
}

void YtMusicService::workerLoop(std::shared_ptr<State> st) {
    moveToWorkerCores();
    CancelGuard cancelGuard(&st->stop);

    // H-16: Offload initial SD JSON loads & downloads directory scan off Core 0 UI thread!
    if (!st->stop.load(std::memory_order_acquire)) {
        loadDiskInitialState(st);
    }

    while (!st->stop.load(std::memory_order_acquire)) {
        Job job;
        {
            std::unique_lock<std::mutex> lk(st->mutex);
            st->jobCv.wait(lk, [&]() {
                return st->stop.load(std::memory_order_acquire) || !st->jobs.empty();
            });
            if (st->stop.load(std::memory_order_acquire)) break;
            job = std::move(st->jobs.front());
            st->jobs.pop_front();
        }

        if (job.kind == JobKind::StopPlayback) {
            bool stillStop = false;
            {
                std::lock_guard<std::mutex> lk(st->mutex);
                stillStop = (st->playGen == job.playGen);
            }
            if (stillStop) {
                switube::YtAudioPlayer::getInstance().stop(250);
            }
            continue;
        }

        if (!st->clientReady) {
            st->client.init();
            if (st->stop.load(std::memory_order_acquire)) break;
            WriteGuard lk(st->mutex, st->revision);
            st->clientReady = true;
        }

        if (job.kind == JobKind::HomeFeed) {
            std::vector<switube::YtShelf> shelves;
            bool ok = st->client.getHomeFeed(shelves);
            if (st->stop.load(std::memory_order_acquire)) break;
            std::vector<switube::YtTrack> speedDialCands;
            std::vector<switube::YtTrack> flat;
            auto toLow = [](std::string s) {
                std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                return s;
            };
            for (const auto& sh : shelves) {
                std::string tl = toLow(sh.title);
                if (tl.find("speed dial") != std::string::npos ||
                    tl.find("listen again") != std::string::npos ||
                    tl.find("quick picks") != std::string::npos) {
                    for (const auto& t : sh.tracks) {
                        if (t.id.empty() || t.isArtist) continue;
                        speedDialCands.push_back(cleanTrack(t));
                        if (speedDialCands.size() >= 8) break;
                    }
                    if (speedDialCands.size() >= 5) break;
                }
            }
            const auto curAuth = st->client.auth();
            if (curAuth.mode == switube::YtAuthMode::OAuth && curAuth.isSignedIn()) {
                std::vector<switube::YtTrack> personalDial;
                std::lock_guard<std::mutex> lk(st->mutex);
                for (const auto& pl : st->playlists) {
                    if (pl.browseId == "VLLM" || pl.id == "liked") {
                        for (size_t i = 0; i < pl.tracks.size() && i < 12; ++i) {
                            flat.push_back(pl.tracks[i]);
                            if (personalDial.size() < 3) personalDial.push_back(pl.tracks[i]);
                        }
                    } else if (!pl.browseId.empty()) {
                        switube::YtTrack card;
                        card.id = pl.browseId;
                        card.title = pl.name;
                        card.artist = std::to_string(std::max<int>(static_cast<int>(pl.tracks.size()), pl.remoteTrackCount)) + " тр.";
                        card.imageUrl = !pl.coverUrl.empty() ? pl.coverUrl : (!pl.tracks.empty() ? pl.tracks[0].imageUrl : "");
                        card.isPlaylist = true;
                        if (personalDial.size() < 5) personalDial.push_back(card);
                    }
                }
                if (!personalDial.empty()) speedDialCands = std::move(personalDial);
            }
            for (auto& sh : shelves) {
                for (auto& t : sh.tracks) {
                    if (t.id.empty()) continue;
                    switube::YtTrack ct = cleanTrack(std::move(t));
                    bool dup = false;
                    for (const auto& ex : flat) if (ex.id == ct.id) { dup = true; break; }
                    if (!dup) flat.push_back(std::move(ct));
                    if (flat.size() >= 45) break;
                }
                if (flat.size() >= 45) break;
            }
            WriteGuard lk(st->mutex, st->revision);
            st->loadingFeed = false;
            if (!flat.empty() || ok) {
                st->browseItems = std::move(flat);
                rebuildSpeedDialLocked(*st, speedDialCands);
                st->errorText.clear();
            } else {
                st->errorText = "Не удалось загрузить ленту YouTube Music. Проверьте Wi-Fi.";
            }
        } else if (job.kind == JobKind::Search) {
            std::vector<switube::YtTrack> res;
            std::string cont;
            bool ok = st->client.searchTracks(job.arg, job.filter, res, cont, "", 25);
            // H-10: Check st->stop before issuing fallback search request!
            if (!st->stop.load(std::memory_order_acquire) &&
                (!ok || res.empty()) && job.filter != switube::YtSearchFilter::All) {
                ok = st->client.searchTracks(job.arg, switube::YtSearchFilter::All, res, cont, "", 25);
            }
            if (st->stop.load(std::memory_order_acquire)) break;
            for (auto& t : res) t = cleanTrack(std::move(t));
            WriteGuard lk(st->mutex, st->revision);
            st->loadingFeed = false;
            if (ok && !res.empty()) {
                st->browseItems = std::move(res);
                st->errorText.clear();
            } else {
                st->browseItems.clear();
                st->errorText = "Нет результатов YouTube Music для \"" + job.arg + "\".";
            }
        } else if (job.kind == JobKind::Playlist) {
            std::vector<switube::YtTrack> res;
            bool ok = st->client.getPlaylistTracks(job.arg, res);
            if (st->stop.load(std::memory_order_acquire)) break;
            for (auto& t : res) t = cleanTrack(std::move(t));
            WriteGuard lk(st->mutex, st->revision);
            st->loadingFeed = false;
            if (ok && !res.empty()) {
                st->browseItems = std::move(res);
                if (st->browsePlaylistCover.empty() && !st->browseItems.empty()) {
                    st->browsePlaylistCover = st->browseItems[0].imageUrl;
                }
                st->errorText.clear();
            } else {
                st->errorText = "Не удалось открыть плейлист.";
            }
        } else if (job.kind == JobKind::SaveRemotePlaylist) {
            std::vector<switube::YtTrack> res;
            bool ok = st->client.getPlaylistTracks(job.arg, res);
            if (st->stop.load(std::memory_order_acquire)) break;
            for (auto& t : res) t = cleanTrack(std::move(t));
            if (ok && !res.empty()) {
                std::vector<Job> pushJobs;
                int idx = saveTracksAsPlaylistState(st, job.title, res, job.arg, job.coverUrl, pushJobs);
                for (auto& pj : pushJobs) enqueueJobToState(st, std::move(pj));
                WriteGuard lk(st->mutex, st->revision);
                st->syncingPlaylist = false;
                if (idx >= 0) {
                    st->statusText = "Синхронизация: \"" + job.title + "\" (" +
                                     std::to_string(res.size()) + " тр.)";
                    st->errorText.clear();
                } else {
                    st->errorText = "В плейлисте нет доступных треков.";
                }
            } else {
                WriteGuard lk(st->mutex, st->revision);
                st->syncingPlaylist = false;
                st->errorText = "Не удалось загрузить треки плейлиста \"" + job.title + "\".";
            }
        } else if (job.kind == JobKind::ResolveAndPlay) {
            uint64_t myGen = job.playGen;
            if (myGen == 0) {
                std::lock_guard<std::mutex> lk(st->mutex);
                myGen = st->playGen;
            }
            const std::string localPath = offlineFilePath(job.track.id);
            bool downloaded = false;
            if (!localPath.empty()) {
                std::lock_guard<std::mutex> lk(st->mutex);
                downloaded = (st->downloadedIds.find(job.track.id) != st->downloadedIds.end());
            }
            if (downloaded) {
                if (st->stop.load(std::memory_order_acquire)) break;
                bool stillCurrent = false;
                {
                    std::lock_guard<std::mutex> lk(st->mutex);
                    stillCurrent = (st->playGen == myGen);
                }
                if (!stillCurrent) continue;
                switube::YtAudioPlayer::getInstance().play(localPath, job.track.durationMs, 0);
                WriteGuard lk(st->mutex, st->revision);
                if (st->playGen == myGen) {
                    st->loadingPlay = false;
                    st->currentOffline = true;
                    st->statusText = "Воспроизведение с microSD";
                    st->errorText.clear();
                }
                continue;
            }

            switube::AudioStreamUrl stream;
            bool ok = st->client.resolveAudioStream(job.track.id, stream);
            if (st->stop.load(std::memory_order_acquire)) break;

            bool stillCurrent = false;
            {
                std::lock_guard<std::mutex> lk(st->mutex);
                stillCurrent = (st->playGen == myGen);
            }
            if (!stillCurrent) continue;

            if (ok && !stream.url.empty()) {
                uint32_t dur = stream.approxDurationMs ? stream.approxDurationMs : job.track.durationMs;
                switube::YtAudioPlayer::getInstance().play(stream.url, dur, stream.contentLength);
                WriteGuard lk(st->mutex, st->revision);
                if (st->playGen == myGen) {
                    st->loadingPlay = false;
                    st->currentOffline = false;
                    st->statusText = "Поток: " + (stream.codec.empty() ? "Аудио" : stream.codec);
                    st->errorText.clear();
                }
            } else {
                WriteGuard lk(st->mutex, st->revision);
                if (st->playGen == myGen) {
                    st->loadingPlay = false;
                    st->currentOffline = false;
                    st->statusText.clear();
                    st->errorText = "Не удалось найти аудиопоток трека.";
                }
            }
        } else if (job.kind == JobKind::DownloadTrack) {
            std::string errMsg = downloadTrackToDisk(st, job.track);
            WriteGuard lk(st->mutex, st->revision);
            st->downloading = false;
            st->downloadingTitle.clear();
            if (errMsg.empty()) {
                st->downloadedIds.insert(job.track.id);
                st->deletedDownloadIds.erase(job.track.id);
                st->statusText = "Скачано: " + job.track.title;
                st->errorText.clear();
            } else if (!st->stop.load(std::memory_order_acquire)) {
                st->errorText = errMsg;
            }
        } else if (job.kind == JobKind::VerifyCookieAuth) {
            switube::YtAuthConfig parsed;
            {
                std::lock_guard<std::mutex> lk(st->mutex);
                parsed.oauthClientId = st->auth.oauthClientId;
                parsed.oauthClientSecret = st->auth.oauthClientSecret;
            }
            std::string err;
            bool ok = switube::YtMusicClient::parseRawCookieOrHeaders(job.arg, parsed, err);
            if (ok && !st->stop.load(std::memory_order_acquire)) {
                ok = st->client.verifyAndFetchAccountInfo(parsed, err);
            }
            if (st->stop.load(std::memory_order_acquire)) break;
            if (ok) {
                parsed.accountName = CleanDiscordText(parsed.accountName);
                parsed.accountHandle = CleanDiscordText(parsed.accountHandle);
                if (parsed.accountName.empty()) parsed.accountName = "Пользователь YouTube Music";
                {
                    WriteGuard lk(st->mutex, st->revision);
                    st->authTouchedByUser = true;
                    st->auth = parsed;
                    st->authBusy = true;
                    st->authStatus = "Вы вошли как " + parsed.accountName + "!";
                    st->authError.clear();
                    st->loadingFeed = true;
                    st->browseTitle = "Home Feed";
                    st->browsePlaylistId.clear();
                    st->browsePlaylistCover.clear();
                    st->errorText.clear();
                    scheduleSaveAuthLocked(*st, parsed);
                    // M-09: Delete raw imported cookie file from microSD once verified!
                    if (!job.importedFilePath.empty()) {
                        st->pendingDeletes.push_back(job.importedFilePath);
                    }
                }
                st->saveCv.notify_one();
                Job hf;
                hf.kind = JobKind::HomeFeed;
                hf.title = "Home Feed";
                enqueueJobToState(st, std::move(hf));
                Job as;
                as.kind = JobKind::AutoSyncAccount;
                enqueueJobToState(st, std::move(as));
            } else {
                switube::YtAuthConfig prev;
                {
                    WriteGuard lk(st->mutex, st->revision);
                    prev = st->auth;
                    st->authBusy = false;
                    st->authError = err.empty() ? "Не удалось проверить cookie YouTube Music" : err;
                    st->authStatus.clear();
                }
                st->client.setAuth(prev);
            }
        } else if (job.kind == JobKind::FetchLikedSongs) {
            std::vector<switube::YtTrack> liked;
            std::string err;
            bool ok = st->client.getLikedTracks(liked, err);
            if (st->stop.load(std::memory_order_acquire)) break;
            for (auto& t : liked) t = cleanTrack(std::move(t));
            if (ok && !liked.empty()) {
                std::vector<Job> pushJobs;
                saveTracksAsPlaylistState(st, "Понравившиеся", liked, "VLLM", liked[0].imageUrl, pushJobs);
                for (auto& pj : pushJobs) enqueueJobToState(st, std::move(pj));
                WriteGuard lk(st->mutex, st->revision);
                st->loadingFeed = false;
                st->browseItems = std::move(liked);
                st->browseTitle = "Понравившиеся (YT)";
                st->browsePlaylistId = "VLLM";
                if (!st->browseItems.empty()) st->browsePlaylistCover = st->browseItems[0].imageUrl;
                st->authStatus = "Загружено: " + std::to_string(st->browseItems.size()) + countForm(st->browseItems.size(), " понравившийся трек", " понравившихся трека", " понравившихся треков");
                st->authError.clear();
                st->errorText.clear();
            } else {
                WriteGuard lk(st->mutex, st->revision);
                st->loadingFeed = false;
                st->authError = err.empty() ? "Не удалось загрузить понравившиеся треки" : err;
                st->errorText = st->authError;
            }
        } else if (job.kind == JobKind::SyncAccountPlaylists) {
            std::vector<switube::YtTrack> pls;
            std::string err;
            bool ok = st->client.getAccountPlaylists(pls, err);
            if (st->stop.load(std::memory_order_acquire)) break;
            for (auto& p : pls) p = cleanTrack(std::move(p));
            if (ok && !pls.empty()) {
                mergeRemotePlaylistsIntoLibrary(st, pls);
            }
            WriteGuard lk(st->mutex, st->revision);
            st->authBusy = false;
            st->loadingFeed = false;
            if (ok && !pls.empty()) {
                rebuildSpeedDialLocked(*st, pls);
                st->authStatus = "Синхронизировано: " + std::to_string(pls.size()) + countForm(pls.size(), " плейлист", " плейлиста", " плейлистов") + " YouTube на вкладке «Плейлисты»";
                st->authError.clear();
                st->errorText.clear();
            } else {
                st->authError = err.empty() ? "Плейлисты YouTube не найдены" : err;
                st->errorText = st->authError;
            }
        } else if (job.kind == JobKind::AutoSyncAccount) {
            std::vector<switube::YtTrack> liked;
            std::string likedErr;
            if (st->client.getLikedTracks(liked, likedErr) && !liked.empty()) {
                for (auto& t : liked) t = cleanTrack(std::move(t));
                std::vector<Job> pushJobs;
                saveTracksAsPlaylistState(st, "Понравившиеся", liked, "VLLM", liked[0].imageUrl, pushJobs);
                for (auto& pj : pushJobs) enqueueJobToState(st, std::move(pj));
            }
            if (st->stop.load(std::memory_order_acquire)) break;

            std::vector<switube::YtTrack> pls;
            std::string plErr;
            if (st->client.getAccountPlaylists(pls, plErr) && !pls.empty()) {
                for (auto& p : pls) p = cleanTrack(std::move(p));
                mergeRemotePlaylistsIntoLibrary(st, pls);
                int prefetched = 0;
                for (const auto& pl : pls) {
                    if (st->stop.load(std::memory_order_acquire) || prefetched >= 3) break;
                    if (pl.id.empty() || pl.id == "VLLM") continue;
                    std::vector<switube::YtTrack> trks;
                    if (st->client.getPlaylistTracks(pl.id, trks) && !trks.empty()) {
                        for (auto& t : trks) t = cleanTrack(std::move(t));
                        std::vector<Job> pushJobs;
                        saveTracksAsPlaylistState(st, pl.title, trks, pl.id, pl.imageUrl, pushJobs);
                        for (auto& pj : pushJobs) enqueueJobToState(st, std::move(pj));
                        ++prefetched;
                    }
                }
            }
            if (st->stop.load(std::memory_order_acquire)) break;

            std::vector<switube::YtTrack> dialSeed;
            for (size_t i = 0; i < liked.size() && i < 3; ++i) dialSeed.push_back(liked[i]);
            for (size_t i = 0; i < pls.size() && dialSeed.size() < 5; ++i) dialSeed.push_back(pls[i]);

            {
                WriteGuard lk(st->mutex, st->revision);
                st->authBusy = false;
                rebuildSpeedDialLocked(*st, dialSeed);
                if (st->auth.mode == switube::YtAuthMode::OAuth && st->browsePlaylistId.empty() &&
                    (st->browseTitle == "Home Feed" || st->browseTitle == "YouTube Music") && !liked.empty()) {
                    std::vector<switube::YtTrack> merged;
                    merged.reserve(liked.size() + st->browseItems.size());
                    for (size_t i = 0; i < liked.size() && i < 15; ++i) merged.push_back(liked[i]);
                    for (const auto& t : st->browseItems) {
                        bool dup = false;
                        for (const auto& ex : merged) if (ex.id == t.id) { dup = true; break; }
                        if (!dup) merged.push_back(t);
                        if (merged.size() >= 45) break;
                    }
                    st->browseItems = std::move(merged);
                }
                std::string msg = "Синхронизировано: ";
                if (!liked.empty()) msg += std::to_string(liked.size()) + countForm(liked.size(), " понравившийся трек", " понравившихся трека", " понравившихся треков");
                if (!pls.empty()) {
                    if (!liked.empty()) msg += " & ";
                    msg += std::to_string(pls.size()) + countForm(pls.size(), " плейлист", " плейлиста", " плейлистов") + " YouTube";
                }
                if (!liked.empty() || !pls.empty()) {
                    st->authStatus = msg + "!";
                    st->authError.clear();
                } else if (!likedErr.empty() || !plErr.empty()) {
                    st->authError = !plErr.empty() ? plErr : likedErr;
                }
            }
        } else if (job.kind == JobKind::PushCreatePlaylist) {
            std::string remoteBrowseId, err;
            if (st->client.createRemotePlaylist(job.title, remoteBrowseId, err) && !remoteBrowseId.empty()) {
                bool updated = false;
                {
                    WriteGuard lk(st->mutex, st->revision);
                    st->createdRemoteIdByLocal[job.arg] = remoteBrowseId;
                    for (auto& pl : st->playlists) {
                        if (pl.id == job.arg) {
                            pl.browseId = remoteBrowseId;
                            updated = true;
                            break;
                        }
                    }
                    if (updated) scheduleSavePlaylistsLocked(*st);
                    st->statusText = "Создан плейлист \"" + job.title + "\" на YouTube!";
                    st->authStatus = st->statusText;
                    st->authError.clear();
                }
                if (updated) st->saveCv.notify_one();
            } else if (!st->stop.load(std::memory_order_acquire)) {
                WriteGuard lk(st->mutex, st->revision);
                st->authError = err;
                if (!err.empty()) st->statusText = err;
            }
        } else if (job.kind == JobKind::PushAddTrack) {
            std::string targetBrowseId;
            {
                std::lock_guard<std::mutex> lk(st->mutex);
                for (const auto& pl : st->playlists) {
                    if (pl.id == job.arg) {
                        targetBrowseId = (pl.id == "liked") ? "VLLM" : pl.browseId;
                        break;
                    }
                }
                if (targetBrowseId.empty()) {
                    auto it = st->createdRemoteIdByLocal.find(job.arg);
                    if (it != st->createdRemoteIdByLocal.end()) targetBrowseId = it->second;
                }
            }
            if (!targetBrowseId.empty()) {
                std::string err;
                if (st->client.addTrackToRemotePlaylist(targetBrowseId, job.track.id, err)) {
                    WriteGuard lk(st->mutex, st->revision);
                    st->statusText = (targetBrowseId == "VLLM")
                        ? ("Нравится: \"" + job.track.title + "\" на YouTube!")
                        : ("Синхронизация: \"" + job.track.title + "\" в плейлист YouTube!");
                    st->authError.clear();
                } else if (!st->stop.load(std::memory_order_acquire)) {
                    WriteGuard lk(st->mutex, st->revision);
                    st->authError = err;
                    if (!err.empty()) st->statusText = err;
                }
            }
        } else if (job.kind == JobKind::PushRemoveTrack) {
            std::string targetBrowseId = job.arg;
            if (targetBrowseId.empty() && !job.localPlId.empty()) {
                std::lock_guard<std::mutex> lk(st->mutex);
                for (const auto& pl : st->playlists) {
                    if (pl.id == job.localPlId) {
                        targetBrowseId = (pl.id == "liked") ? "VLLM" : pl.browseId;
                        break;
                    }
                }
                if (targetBrowseId.empty()) {
                    auto it = st->createdRemoteIdByLocal.find(job.localPlId);
                    if (it != st->createdRemoteIdByLocal.end()) targetBrowseId = it->second;
                }
            }
            if (!targetBrowseId.empty()) {
                std::string err;
                if (st->client.removeTrackFromRemotePlaylist(targetBrowseId, job.track.id, err)) {
                    WriteGuard lk(st->mutex, st->revision);
                    st->statusText = (targetBrowseId == "VLLM")
                        ? ("Снята отметка «Нравится»: \"" + job.track.title + "\" на YouTube")
                        : ("Удалено: \"" + job.track.title + "\" из плейлиста YouTube");
                    st->authError.clear();
                } else if (!st->stop.load(std::memory_order_acquire)) {
                    WriteGuard lk(st->mutex, st->revision);
                    st->authError = err;
                    if (!err.empty()) st->statusText = err;
                }
            }
        } else if (job.kind == JobKind::PushDeletePlaylist) {
            std::string targetBrowseId = job.arg;
            if (targetBrowseId.empty() && !job.localPlId.empty()) {
                std::lock_guard<std::mutex> lk(st->mutex);
                auto it = st->createdRemoteIdByLocal.find(job.localPlId);
                if (it != st->createdRemoteIdByLocal.end()) targetBrowseId = it->second;
            }
            if (!targetBrowseId.empty()) {
                std::string err;
                if (st->client.deleteRemotePlaylist(targetBrowseId, err)) {
                    WriteGuard lk(st->mutex, st->revision);
                    if (!job.localPlId.empty()) st->createdRemoteIdByLocal.erase(job.localPlId);
                    st->statusText = "Удалено: \"" + job.title + "\" с YouTube";
                    st->authError.clear();
                } else if (!st->stop.load(std::memory_order_acquire)) {
                    WriteGuard lk(st->mutex, st->revision);
                    st->authError = err;
                    if (!err.empty()) st->statusText = err;
                }
            }
        }
    }
}

} // namespace chrysalis
