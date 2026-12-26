#include "services/YtMusicService.hpp"
#include "core/DisplayFit.hpp"
#include "core/WorkerAffinity.hpp"
#include "discord/types.h" // CleanDiscordText so fancy YT titles never show tofu boxes!
#include "media_transfer.hpp"
#include "transport.hpp"
#include "yt_audio_player.hpp"
#include <switchu/sd_commit.hpp>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <random>

namespace fs = std::filesystem;

namespace cocoon {

namespace {
constexpr const char* kRecentPath       = "sdmc:/switch/ChrysalisNX/yt_recent.json";
constexpr const char* kPlaylistsPath    = "sdmc:/switch/ChrysalisNX/yt_playlists.json";
constexpr const char* kAuthPath         = "sdmc:/switch/ChrysalisNX/yt_auth.json";
constexpr const char* kCookieImportPath = "sdmc:/switch/ChrysalisNX/yt_cookie.txt";
constexpr const char* kDownloadsDir     = "sdmc:/switch/ChrysalisNX/music/downloads";
constexpr size_t kMaxRecentTracks       = 40;
constexpr size_t kMaxPlaylistTracks     = 200;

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
    if (t.title.empty()) t.title = "Untitled Track";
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
} // namespace

void YtMusicService::initialize() {
    if (m_started.exchange(true)) return;
    m_stop.store(false);
    m_oauthCancel.store(false);
    m_trackFinished.store(false);
    loadAuthFromDisk();
    loadRecentFromDisk();
    loadPlaylistsFromDisk();
    {
        WriteGuard lk(m_mutex, m_revision);
        m_downloadedIds.clear();
        std::error_code ec;
        for (const char* dir : {kDownloadsDir, "sdmc:/switch/CocoonNX/music/downloads"}) {
            if (!fs::is_directory(dir, ec)) continue;
            auto it = fs::directory_iterator(dir, ec);
            auto end = fs::directory_iterator();
            for (; !ec && it != end; it.increment(ec)) {
                std::error_code fec;
                if (!it->is_regular_file(fec) || fec) continue;
                if (it->file_size(fec) > 4096 && !fec) {
                    std::string stem = it->path().stem().string();
                    if (validVideoId(stem)) m_downloadedIds.insert(std::move(stem));
                }
            }
        }
        rebuildSpeedDialLocked({});
        bumpRevision();
    }
    m_client.setTokenRefreshCallback([this](const switube::YtAuthConfig& updated) {
        {
            WriteGuard lk(m_mutex, m_revision);
            if (m_auth.mode == switube::YtAuthMode::OAuth && m_auth.refreshToken == updated.refreshToken) {
                m_auth.accessToken = updated.accessToken;
                m_auth.expiresAt = updated.expiresAt;
            }
        }
        saveAuthToDisk(updated);
    });
    switube::YtAudioPlayer::getInstance().setCompletionCallback([this]() {
        m_trackFinished.store(true);
    });
    m_workerDone.store(false);
#ifdef __SWITCH__
    // Give InnerTube JSON parser + libcurl/mbedTLS a 512 KiB stack (devkitA64 std::thread default is only 128 KiB!)
    Result wrc = threadCreate(&m_workerNx, [](void* arg) {
        auto* self = static_cast<YtMusicService*>(arg);
        self->workerLoop();
        self->m_workerDone.store(true);
    }, this, nullptr, 512 * 1024, 0x31, -2);
    if (R_SUCCEEDED(wrc)) {
        if (R_SUCCEEDED(threadStart(&m_workerNx))) {
            m_workerNxActive = true;
        } else {
            threadClose(&m_workerNx);
            m_workerNx = {};
            m_workerDone.store(true);
        }
    } else {
        m_workerDone.store(true);
    }
#else
    m_worker = std::thread([this]() {
        workerLoop();
        m_workerDone.store(true);
    });
#endif
    m_dlDone.store(false);
    m_dlThread = std::thread([this]() {
        downloadWorkerLoop();
        m_dlDone.store(true);
    });
}

void YtMusicService::shutdown() {
    if (!m_started.exchange(false)) return;
    m_stop.store(true);
    m_oauthCancel.store(true);
    m_jobCv.notify_all();
    m_dlCv.notify_all();
    switube::YtAudioPlayer::getInstance().setCompletionCallback(nullptr);
    switube::YtAudioPlayer::getInstance().stop();

    auto joinBounded = [](std::thread& th, const std::atomic<bool>& doneFlag, int maxMs) {
        if (!th.joinable()) return;
        for (int i = 0; i < maxMs / 10 && !doneFlag.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (doneFlag.load()) {
            th.join();
        } else {
            cocoon::display::setLingeringNetworkThreads(true);
            th.detach();
        }
    };
    joinBounded(m_oauthThread, m_oauthDone, 350);
    joinBounded(m_dlThread, m_dlDone, 350);
#ifdef __SWITCH__
    if (m_workerNxActive) {
        for (int i = 0; i < 35 && !m_workerDone.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (m_workerDone.load()) {
            threadWaitForExit(&m_workerNx);
            threadClose(&m_workerNx);
        } else {
            cocoon::display::setLingeringNetworkThreads(true);
        }
        m_workerNx = {};
        m_workerNxActive = false;
    }
#else
    joinBounded(m_worker, m_workerDone, 350);
#endif
    switube::YtAudioPlayer::getInstance().stop();
}

void YtMusicService::loadAuthFromDisk() {
    bool loadedFromLegacy = false;
    switube::YtAuthConfig cfg;
    bool loadedOk = false;
    const char* candidates[2] = {kAuthPath, "sdmc:/switch/CocoonNX/yt_auth.json"};
    for (int ci = 0; ci < 2 && !loadedOk; ++ci) {
        std::ifstream in(candidates[ci]);
        if (!in.is_open()) continue;
        try {
            nlohmann::json j;
            in >> j;
            if (!j.is_object()) continue;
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
                if (parsed.sapisid.empty()) parsed.sapisid = switube::YtMusicClient::extractCookieValue(parsed.cookie, "SAPISID");
            }
            // If primary had an empty/signed-out stub while legacy has real credentials, keep trying legacy
            if (ci == 0 && !parsed.isSignedIn() && parsed.oauthClientId.empty()) {
                cfg = std::move(parsed);
                continue;
            }
            cfg = std::move(parsed);
            loadedOk = true;
            loadedFromLegacy = (ci == 1);
        } catch (...) {}
    }
    if (!loadedOk) return;
    {
        WriteGuard lk(m_mutex, m_revision);
        m_auth = cfg;
        bumpRevision();
    }
    m_client.setAuth(cfg);
    if (loadedFromLegacy) {
        saveAuthToDisk(cfg);
    }
}

void YtMusicService::saveAuthToDisk(const switube::YtAuthConfig& cfg) const {
    std::lock_guard<std::mutex> dlk(m_diskMutex);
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
    std::error_code ec;
    fs::create_directories("sdmc:/switch/ChrysalisNX", ec);
    const std::string tmp = std::string(kAuthPath) + ".tmp";
    std::ofstream out(tmp, std::ios::trunc);
    if (!out.is_open()) return;
    out << j.dump(2) << '\n';
    out.close();
    if (!out) { fs::remove(tmp, ec); return; }
    fs::remove(kAuthPath, ec);
    ec.clear();
    fs::rename(tmp, kAuthPath, ec);
    if (!ec) switchu::commitSdCard("yt_auth");
}

void YtMusicService::signInWithCookie(const std::string& rawCookieOrHeaders) {
    initialize();
    cancelOAuthQrLogin();
    switube::YtAuthConfig parsed;
    std::string err;
    {
        WriteGuard lk(m_mutex, m_revision);
        parsed.oauthClientId = m_auth.oauthClientId;
        parsed.oauthClientSecret = m_auth.oauthClientSecret;
    }
    if (!switube::YtMusicClient::parseRawCookieOrHeaders(rawCookieOrHeaders, parsed, err)) {
        WriteGuard lk(m_mutex, m_revision);
        m_authBusy = false;
        m_authError = err;
        m_authStatus.clear();
        return;
    }
    {
        WriteGuard lk(m_mutex, m_revision);
        m_authBusy = true;
        m_authStatus = "Verifying YouTube Music cookie...";
        m_authError.clear();
    }
    Job j;
    j.kind = JobKind::VerifyCookieAuth;
    j.arg = rawCookieOrHeaders;
    enqueueJob(std::move(j));
}

bool YtMusicService::importCookieFromFile(std::string& outMsg) {
    const char* candidates[] = {
        kCookieImportPath,
        "sdmc:/switch/ChrysalisNX/browser.json",
        "sdmc:/switch/CocoonNX/yt_cookie.txt",
        "sdmc:/switch/CocoonNX/browser.json",
        "sdmc:/yt_cookie.txt"
    };
    for (const char* path : candidates) {
        std::ifstream f(path, std::ios::binary);
        if (!f.is_open()) continue;
        std::string content((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        if (content.size() < 16) continue;
        signInWithCookie(content);
        outMsg = std::string("Loaded ") + path + " — verifying...";
        return true;
    }
    outMsg = "Place your music.youtube.com Cookie in sdmc:/switch/ChrysalisNX/yt_cookie.txt via MTP";
    WriteGuard lk(m_mutex, m_revision);
    m_authError = outMsg;
    return false;
}

void YtMusicService::setOAuthCredentials(const std::string& clientId, const std::string& clientSecret) {
    initialize();
    switube::YtAuthConfig copy;
    {
        WriteGuard lk(m_mutex, m_revision);
        m_auth.oauthClientId = clientId;
        m_auth.oauthClientSecret = clientSecret;
        m_authError.clear();
        m_authStatus = clientId.empty() ? "Cleared Google OAuth credentials" : "Saved Google Cloud TV OAuth credentials";
        copy = m_auth;
    }
    m_client.setAuth(copy);
    saveAuthToDisk(copy);
}

void YtMusicService::cancelOAuthQrLogin() {
    m_oauthCancel.store(true);
    if (m_oauthThread.joinable()) m_oauthThread.join();
    WriteGuard lk(m_mutex, m_revision);
    m_oauthPolling = false;
    m_qrUrl.clear();
    m_qrUserCode.clear();
}

void YtMusicService::startOAuthQrLogin() {
    initialize();
    cancelOAuthQrLogin();
    std::string cid, csec;
    {
        WriteGuard lk(m_mutex, m_revision);
        cid = m_auth.oauthClientId;
        csec = m_auth.oauthClientSecret;
        if (cid.empty()) {
            m_authError = "Set your Google Cloud TV OAuth Client ID first (Row 2) or use Cookie Auth";
            return;
        }
        m_oauthPolling = true;
        m_authBusy = true;
        m_qrUrl.clear();
        m_qrUserCode.clear();
        m_authStatus = "Requesting Google device code...";
        m_authError.clear();
    }
    m_oauthCancel.store(false);
    m_oauthDone.store(false);
    m_oauthThread = std::thread([this, cid, csec]() {
        oauthPollLoop(cid, csec);
        m_oauthDone.store(true);
    });
}

void YtMusicService::oauthPollLoop(std::string clientId, std::string clientSecret) {
    moveToWorkerCores();
    struct CancelGuard {
        CancelGuard(std::atomic<bool>* c) { switube::native::cancel = c; }
        ~CancelGuard() { switube::native::cancel = nullptr; }
    } cancelGuard(&m_oauthCancel);
    switube::YtDeviceCodeInfo info;
    if (!m_client.requestDeviceCode(clientId, clientSecret, info)) {
        WriteGuard lk(m_mutex, m_revision);
        m_oauthPolling = false;
        m_authBusy = false;
        m_authError = info.error.empty() ? "Could not start Google QR login" : info.error;
        m_authStatus.clear();
        return;
    }
    {
        WriteGuard lk(m_mutex, m_revision);
        m_authBusy = false;
        m_qrUrl = info.verificationUrl;
        m_qrUserCode = info.userCode;
        m_authStatus = "Scan QR or open google.com/device and enter code";
        m_authError.clear();
    }

    int intervalSec = std::max(4, info.intervalSec);
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(std::min(info.expiresInSec, 600));

    while (!m_stop.load() && !m_oauthCancel.load() && std::chrono::steady_clock::now() < deadline) {
        for (int i = 0; i < intervalSec * 10; ++i) {
            if (m_stop.load() || m_oauthCancel.load()) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (m_stop.load() || m_oauthCancel.load()) return;

        switube::YtAuthConfig nextAuth;
        std::string err;
        int res = m_client.pollDeviceToken(clientId, clientSecret, info.deviceCode, nextAuth, err);
        if (m_stop.load() || m_oauthCancel.load()) return;
        if (res == 1) {
            std::string verifyErr;
            m_client.verifyAndFetchAccountInfo(nextAuth, verifyErr);
            nextAuth.accountName = CleanDiscordText(nextAuth.accountName);
            nextAuth.accountHandle = CleanDiscordText(nextAuth.accountHandle);
            if (nextAuth.accountName.empty()) nextAuth.accountName = "YouTube Account";
            m_client.setAuth(nextAuth);
            saveAuthToDisk(nextAuth);
            {
                WriteGuard lk(m_mutex, m_revision);
                m_auth = nextAuth;
                m_oauthPolling = false;
                m_authBusy = false;
                m_qrUrl.clear();
                m_qrUserCode.clear();
                m_authStatus = "Signed in as " + nextAuth.accountName + "!";
                m_authError.clear();
            }
            requestHomeFeed();
            requestAutoSyncAccount();
            return;
        } else if (res == 2) {
            intervalSec = std::min(15, intervalSec + 3);
        } else if (res < 0) {
            WriteGuard lk(m_mutex, m_revision);
            m_oauthPolling = false;
            m_authBusy = false;
            m_qrUrl.clear();
            m_qrUserCode.clear();
            m_authError = err.empty() ? "Google login was cancelled or expired" : err;
            m_authStatus.clear();
            return;
        }
    }

    if (!m_stop.load() && !m_oauthCancel.load()) {
        WriteGuard lk(m_mutex, m_revision);
        m_oauthPolling = false;
        m_authBusy = false;
        m_qrUrl.clear();
        m_qrUserCode.clear();
        m_authError = "Device code expired — start QR Sign In again";
        m_authStatus.clear();
    }
}

void YtMusicService::signOut() {
    cancelOAuthQrLogin();
    switube::YtAuthConfig cleared;
    {
        WriteGuard lk(m_mutex, m_revision);
        // Preserve user's saved OAuth client ID/secret so re-login via QR is 1 tap!
        cleared.oauthClientId = m_auth.oauthClientId;
        cleared.oauthClientSecret = m_auth.oauthClientSecret;
        m_auth = cleared;
        m_authBusy = false;
        m_authStatus = "Signed out of YouTube Music";
        m_authError.clear();
    }
    m_client.setAuth(cleared);
    saveAuthToDisk(cleared);
    requestHomeFeed();
}

void YtMusicService::requestAutoSyncAccount() {
    initialize();
    {
        WriteGuard lk(m_mutex, m_revision);
        if (!m_auth.isSignedIn()) return;
        m_authBusy = true;
        m_authStatus = "Syncing Liked Songs, Playlists & Speed Dial...";
        m_authError.clear();
    }
    Job j;
    j.kind = JobKind::AutoSyncAccount;
    enqueueJob(std::move(j));
}

void YtMusicService::requestLikedSongs() {
    {
        WriteGuard lk(m_mutex, m_revision);
        m_loadingFeed = true;
        m_browseTitle = "Liked Songs (YT)";
        m_browsePlaylistId = "VLLM";
        m_browsePlaylistCover.clear();
        m_errorText.clear();
        m_authStatus = "Loading your Liked Songs from YouTube Music...";
    }
    Job j;
    j.kind = JobKind::FetchLikedSongs;
    enqueueJob(std::move(j));
}

void YtMusicService::requestSyncAccountPlaylists() {
    {
        WriteGuard lk(m_mutex, m_revision);
        m_authBusy = true;
        m_loadingFeed = true;
        m_browseTitle = "My YT Playlists";
        m_browsePlaylistId.clear();
        m_browsePlaylistCover.clear();
        m_errorText.clear();
        m_authStatus = "Syncing your YouTube Music playlists...";
        m_authError.clear();
    }
    Job j;
    j.kind = JobKind::SyncAccountPlaylists;
    enqueueJob(std::move(j));
}

void YtMusicService::requestImportPlaylistByUrl(const std::string& urlOrId) {
    const std::string bid = switube::YtMusicClient::extractPlaylistIdFromInput(urlOrId);
    if (bid.empty()) {
        WriteGuard lk(m_mutex, m_revision);
        m_authError = "Enter a valid YouTube playlist URL or PL... ID";
        return;
    }
    requestPlaylist(bid, "Imported Playlist");
}

void YtMusicService::loadRecentFromDisk() {
    const char* candidates[2] = {kRecentPath, "sdmc:/switch/CocoonNX/yt_recent.json"};
    for (int ci = 0; ci < 2; ++ci) {
        std::ifstream in(candidates[ci]);
        if (!in.is_open()) continue;
        try {
            nlohmann::json j;
            in >> j;
            if (!j.is_array()) continue;
            std::vector<switube::YtTrack> loaded;
            for (const auto& it : j) {
                switube::YtTrack t;
                if (jsonToTrack(it, t)) {
                    loaded.push_back(std::move(t));
                    if (loaded.size() >= kMaxRecentTracks) break;
                }
            }
            if (loaded.empty() && ci == 0) continue;
            {
                WriteGuard lk(m_mutex, m_revision);
                m_recent = std::move(loaded);
                bumpRevision();
            }
            if (ci == 1) {
                std::vector<switube::YtTrack> copy;
                { WriteGuard lk(m_mutex, m_revision); copy = m_recent; }
                saveRecentToDisk(copy);
            }
            return;
        } catch (...) {}
    }
}

void YtMusicService::saveRecentToDisk(const std::vector<switube::YtTrack>& list) const {
    std::lock_guard<std::mutex> dlk(m_diskMutex);
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& t : list) arr.push_back(trackToJson(t));
    std::error_code ec;
    fs::create_directories("sdmc:/switch/ChrysalisNX", ec);
    const std::string tmp = std::string(kRecentPath) + ".tmp";
    std::ofstream out(tmp, std::ios::trunc);
    if (!out.is_open()) return;
    out << arr.dump(2) << '\n';
    out.close();
    if (!out) { fs::remove(tmp, ec); return; }
    fs::remove(kRecentPath, ec);
    ec.clear();
    fs::rename(tmp, kRecentPath, ec);
    if (!ec) switchu::commitSdCard("yt_recent");
}

void YtMusicService::loadPlaylistsFromDisk() {
    std::vector<YtSavedPlaylist> loaded;
    bool loadedFromLegacy = false;
    const char* candidates[2] = {kPlaylistsPath, "sdmc:/switch/CocoonNX/yt_playlists.json"};
    for (int ci = 0; ci < 2 && loaded.empty(); ++ci) {
        std::ifstream in(candidates[ci]);
        if (!in.is_open()) continue;
        try {
            nlohmann::json j;
            in >> j;
            if (j.is_array()) {
                for (const auto& po : j) {
                    if (!po.is_object()) continue;
                    YtSavedPlaylist pl;
                    pl.id       = po.value("id", "");
                    pl.name     = CleanDiscordText(po.value("name", ""));
                    pl.browseId = po.value("browseId", "");
                    pl.coverUrl = po.value("coverUrl", "");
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
            }
            if (!loaded.empty() && ci == 1) loadedFromLegacy = true;
        } catch (...) {}
    }

    // Always provide a starter "Liked Songs" playlist on first launch!
    if (loaded.empty()) {
        YtSavedPlaylist liked;
        liked.id = "liked";
        liked.name = "Liked Songs";
        loaded.push_back(std::move(liked));
    }

    std::vector<YtSavedPlaylist> copy;
    {
        WriteGuard lk(m_mutex, m_revision);
        m_playlists = std::move(loaded);
        bumpRevision();
        if (loadedFromLegacy) copy = m_playlists;
    }
    if (loadedFromLegacy && !copy.empty()) {
        savePlaylistsToDisk(copy);
    }
}

void YtMusicService::savePlaylistsToDisk(const std::vector<YtSavedPlaylist>& lists) const {
    std::lock_guard<std::mutex> dlk(m_diskMutex);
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
    std::error_code ec;
    fs::create_directories("sdmc:/switch/ChrysalisNX", ec);
    const std::string tmp = std::string(kPlaylistsPath) + ".tmp";
    const std::string bak = std::string(kPlaylistsPath) + ".bak";
    std::ofstream out(tmp, std::ios::trunc);
    if (!out.is_open()) return;
    out << arr.dump(2) << '\n';
    out.close();
    if (!out) { fs::remove(tmp, ec); return; }
    if (fs::exists(kPlaylistsPath, ec)) {
        fs::remove(bak, ec);
        ec.clear();
        fs::rename(kPlaylistsPath, bak, ec);
    }
    ec.clear();
    fs::rename(tmp, kPlaylistsPath, ec);
    if (!ec) {
        switchu::commitSdCard("yt_playlists");
        fs::remove(bak, ec);
    }
}

std::string YtMusicService::offlineFilePath(const std::string& videoId) {
    if (!validVideoId(videoId)) return {};
    const std::string primary = std::string(kDownloadsDir) + "/" + videoId + ".aac";
    std::error_code ec;
    if (fs::exists(primary, ec)) return primary;
    const std::string legacy = std::string("sdmc:/switch/CocoonNX/music/downloads/") + videoId + ".aac";
    if (fs::exists(legacy, ec)) return legacy;
    return primary;
}

bool YtMusicService::isTrackDownloaded(const std::string& videoId) const {
    if (!validVideoId(videoId)) return false;
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_downloadedIds.find(videoId) != m_downloadedIds.end();
}

bool YtMusicService::deleteDownloadedTrack(const std::string& videoId) {
    const std::string p = offlineFilePath(videoId);
    if (p.empty()) return false;
    std::error_code ec;
    bool ok = fs::remove(p, ec);
    if (ok) {
        {
            WriteGuard lk(m_mutex, m_revision);
            m_downloadedIds.erase(videoId);
        }
        switchu::commitSdCard("yt_download_del");
    }
    return ok;
}

void YtMusicService::downloadTrack(const switube::YtTrack& track) {
    if (!validVideoId(track.id) || track.isPlaylist || track.isArtist) return;
    if (isTrackDownloaded(track.id)) {
        WriteGuard lk(m_mutex, m_revision);
        m_statusText = "Already saved offline: " + track.title;
        return;
    }
    initialize();
    {
        WriteGuard lk(m_mutex, m_revision);
        m_downloading = true;
        m_downloadingTitle = track.title;
            bumpRevision();
        m_statusText = "Downloading offline: " + track.title + "...";
        m_errorText.clear();
        m_dlJobs.push_back(cleanTrack(track));
    }
    m_dlCv.notify_one();
}

void YtMusicService::recordRecentLocked(const switube::YtTrack& track) {
    if (track.id.size() != 11 || track.isPlaylist || track.isArtist) return;
    m_recent.erase(std::remove_if(m_recent.begin(), m_recent.end(),
                                  [&](const switube::YtTrack& x) { return x.id == track.id; }),
                   m_recent.end());
    m_recent.insert(m_recent.begin(), track);
    if (m_recent.size() > kMaxRecentTracks) m_recent.resize(kMaxRecentTracks);
}

void YtMusicService::enqueueJob(Job j) {
    initialize();
    {
        WriteGuard lk(m_mutex, m_revision);
        if (j.kind == JobKind::ResolveAndPlay) {
            m_jobs.erase(std::remove_if(m_jobs.begin(), m_jobs.end(),
                                        [](const Job& x) { return x.kind == JobKind::ResolveAndPlay; }),
                         m_jobs.end());
            m_jobs.push_front(std::move(j));
        } else {
            m_jobs.push_back(std::move(j));
        }
    }
    m_jobCv.notify_one();
}

void YtMusicService::requestHomeFeed() {
    {
        WriteGuard lk(m_mutex, m_revision);
        m_loadingFeed = true;
        m_browseTitle = "Home Feed";
        m_browsePlaylistId.clear();
        m_browsePlaylistCover.clear();
        m_errorText.clear();
    }
    Job j;
    j.kind = JobKind::HomeFeed;
    j.title = "Home Feed";
    enqueueJob(std::move(j));
}

void YtMusicService::requestSearch(const std::string& query, switube::YtSearchFilter filter) {
    if (query.empty()) return;
    {
        WriteGuard lk(m_mutex, m_revision);
        m_loadingFeed = true;
        m_browseTitle = "Search: " + query;
        m_browsePlaylistId.clear();
        m_browsePlaylistCover.clear();
        m_errorText.clear();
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
        WriteGuard lk(m_mutex, m_revision);
        m_loadingFeed = true;
        m_browseTitle = title.empty() ? "Playlist" : title;
        m_browsePlaylistId = browseId;
        m_browsePlaylistCover = coverUrl;
        m_errorText.clear();
    }
    Job j;
    j.kind = JobKind::Playlist;
    j.arg = browseId;
    j.title = title.empty() ? "Playlist" : title;
    j.coverUrl = coverUrl;
    enqueueJob(std::move(j));
}

void YtMusicService::playFromBrowse(int index) {
    switube::YtTrack picked;
    std::vector<switube::YtTrack> recentCopy;
    int qIdx = -1;
    {
        WriteGuard lk(m_mutex, m_revision);
        if (index < 0 || index >= static_cast<int>(m_browseItems.size())) return;
        const auto& item = m_browseItems[index];
        if (item.isPlaylist || item.isArtist) return;

        m_queue.clear();
        for (size_t i = 0; i < m_browseItems.size(); ++i) {
            if (m_browseItems[i].isPlaylist || m_browseItems[i].isArtist) continue;
            if (static_cast<int>(i) == index) qIdx = static_cast<int>(m_queue.size());
            m_queue.push_back(m_browseItems[i]);
        }
        if (qIdx < 0 || qIdx >= static_cast<int>(m_queue.size())) return;
        m_queueIndex = qIdx;
        m_current = m_queue[qIdx];
        picked = m_current;
        recordRecentLocked(picked);
        recentCopy = m_recent;
        m_loadingPlay = true;
        m_statusText = "Loading stream...";
        m_errorText.clear();
        ++m_playGen;
    }
    saveRecentToDisk(recentCopy);
    Job j;
    j.kind = JobKind::ResolveAndPlay;
    j.track = picked;
    j.queueIdx = qIdx;
    enqueueJob(std::move(j));
}

void YtMusicService::playFromSpeedDial(int index) {
    switube::YtTrack picked;
    std::vector<switube::YtTrack> recentCopy;
    int qIdx = -1;
    {
        WriteGuard lk(m_mutex, m_revision);
        if (index < 0 || index >= static_cast<int>(m_speedDial.size())) return;
        picked = m_speedDial[index];
        if (picked.isPlaylist) {
            // Release lock before requesting playlist
        } else if (!picked.isArtist && picked.id.size() == 11) {
            m_queue.clear();
            for (const auto& t : m_speedDial) {
                if (!t.isPlaylist && !t.isArtist && t.id.size() == 11) {
                    if (t.id == picked.id && qIdx < 0) qIdx = static_cast<int>(m_queue.size());
                    m_queue.push_back(t);
                }
            }
            for (const auto& t : m_browseItems) {
                if (t.isPlaylist || t.isArtist || t.id.size() != 11) continue;
                bool dup = false;
                for (const auto& ex : m_queue) if (ex.id == t.id) { dup = true; break; }
                if (!dup) m_queue.push_back(t);
                if (m_queue.size() >= 45) break;
            }
            if (qIdx < 0) {
                m_queue.insert(m_queue.begin(), picked);
                qIdx = 0;
            }
            m_queueIndex = qIdx;
            m_current = picked;
            m_loadingPlay = true;
            m_currentOffline = (m_downloadedIds.find(picked.id) != m_downloadedIds.end());
            m_statusText = m_currentOffline ? ("Playing offline: " + picked.title) : ("Loading " + picked.title + "...");
            m_errorText.clear();
            ++m_playGen;
            recordRecentLocked(picked);
            recentCopy = m_recent;
        }
    }
    if (picked.isPlaylist) {
        if (picked.id == "VLLM") requestLikedSongs();
        else requestPlaylist(picked.id, picked.title, picked.imageUrl);
        return;
    }
    if (qIdx >= 0) {
        saveRecentToDisk(recentCopy);
        Job j;
        j.kind = JobKind::ResolveAndPlay;
        j.track = picked;
        j.queueIdx = qIdx;
        enqueueJob(std::move(j));
    }
}

void YtMusicService::mergeRemotePlaylistsIntoLibrary(const std::vector<switube::YtTrack>& remotePls) {
    if (remotePls.empty()) return;
    std::vector<YtSavedPlaylist> copy;
    {
        WriteGuard lk(m_mutex, m_revision);
        for (const auto& rpl : remotePls) {
            if (rpl.id.empty() || rpl.title.empty()) continue;
            // Skip duplicate Liked Music entry if it maps to VLLM (handled by starter id=="liked")
            int parsedCount = 0;
            if (!rpl.artist.empty()) {
                std::sscanf(rpl.artist.c_str(), "%d", &parsedCount);
            }
            bool matched = false;
            for (auto& existing : m_playlists) {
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
                m_playlists.push_back(std::move(pl));
            }
        }
        copy = m_playlists;
    }
    savePlaylistsToDisk(copy);
}

void YtMusicService::rebuildSpeedDialLocked(const std::vector<switube::YtTrack>& preferred) {
    std::vector<switube::YtTrack> dial;
    auto pushUnique = [&](const switube::YtTrack& t) {
        if (t.id.empty() || t.title.empty() || t.isArtist) return;
        for (const auto& ex : dial) {
            if (ex.id == t.id) return;
        }
        dial.push_back(t);
    };
    // 1. Native Speed Dial / preferred items first (from Cookie FEmusic_home or synced library)
    for (const auto& t : preferred) {
        pushUnique(t);
        if (dial.size() >= 5) break;
    }
    // 2. User's Recently Played songs
    for (const auto& t : m_recent) {
        if (dial.size() >= 5) break;
        pushUnique(t);
    }
    // 3. User's synced YouTube Playlists (including Liked Songs)
    for (const auto& pl : m_playlists) {
        if (dial.size() >= 5) break;
        if (pl.browseId.empty() && pl.tracks.empty()) continue;
        switube::YtTrack card;
        card.id = pl.browseId.empty() ? pl.id : pl.browseId;
        card.title = pl.name;
        card.artist = std::to_string(std::max<int>(static_cast<int>(pl.tracks.size()), pl.remoteTrackCount)) + " tracks";
        card.imageUrl = !pl.coverUrl.empty() ? pl.coverUrl : (!pl.tracks.empty() ? pl.tracks[0].imageUrl : "");
        card.isPlaylist = true;
        if (!pl.browseId.empty()) pushUnique(card);
    }
    // 4. Fill any remaining slots with browse items
    for (const auto& t : m_browseItems) {
        if (dial.size() >= 5) break;
        pushUnique(t);
    }
    m_speedDial = std::move(dial);
}

void YtMusicService::playFromQueue(int index) {
    switube::YtTrack picked;
    std::vector<switube::YtTrack> recentCopy;
    {
        WriteGuard lk(m_mutex, m_revision);
        if (index < 0 || index >= static_cast<int>(m_queue.size())) return;
        m_queueIndex = index;
        m_current = m_queue[index];
        picked = m_current;
        recordRecentLocked(picked);
        recentCopy = m_recent;
        m_loadingPlay = true;
        m_statusText = "Loading stream...";
        m_errorText.clear();
        ++m_playGen;
    }
    saveRecentToDisk(recentCopy);
    Job j;
    j.kind = JobKind::ResolveAndPlay;
    j.track = picked;
    j.queueIdx = index;
    enqueueJob(std::move(j));
}

void YtMusicService::playFromRecent(int index) {
    switube::YtTrack picked;
    std::vector<switube::YtTrack> recentCopy;
    int qIdx = -1;
    {
        WriteGuard lk(m_mutex, m_revision);
        if (index < 0 || index >= static_cast<int>(m_recent.size())) return;
        m_queue = m_recent;
        qIdx = index;
        m_queueIndex = qIdx;
        m_current = m_queue[qIdx];
        picked = m_current;
        recordRecentLocked(picked);
        recentCopy = m_recent;
        m_loadingPlay = true;
        m_statusText = "Loading stream...";
        m_errorText.clear();
        ++m_playGen;
    }
    saveRecentToDisk(recentCopy);
    Job j;
    j.kind = JobKind::ResolveAndPlay;
    j.track = picked;
    j.queueIdx = qIdx;
    enqueueJob(std::move(j));
}

void YtMusicService::playFromPlaylist(int playlistIdx, int trackIdx) {
    switube::YtTrack picked;
    std::vector<switube::YtTrack> recentCopy;
    int qIdx = -1;
    {
        WriteGuard lk(m_mutex, m_revision);
        if (playlistIdx < 0 || playlistIdx >= static_cast<int>(m_playlists.size())) return;
        const auto& pl = m_playlists[playlistIdx];
        if (pl.tracks.empty()) return;
        qIdx = std::clamp(trackIdx, 0, static_cast<int>(pl.tracks.size()) - 1);
        m_queue = pl.tracks;
        m_queueIndex = qIdx;
        m_current = m_queue[qIdx];
        picked = m_current;
        recordRecentLocked(picked);
        recentCopy = m_recent;
        m_loadingPlay = true;
        m_statusText = "Loading stream...";
        m_errorText.clear();
        ++m_playGen;
    }
    saveRecentToDisk(recentCopy);
    Job j;
    j.kind = JobKind::ResolveAndPlay;
    j.track = picked;
    j.queueIdx = qIdx;
    enqueueJob(std::move(j));
}

void YtMusicService::addToQueue(const switube::YtTrack& track) {
    if (track.isPlaylist || track.isArtist || track.id.empty()) return;
    WriteGuard lk(m_mutex, m_revision);
    m_queue.push_back(track);
}

// ── Saved Playlists CRUD ─────────────────────────────────────────────────────

int YtMusicService::createPlaylist(const std::string& name, const std::string& browseId,
                                   const std::string& coverUrl) {
    initialize();
    std::string cleanName = CleanDiscordText(name);
    if (cleanName.empty()) return -1;
    std::vector<YtSavedPlaylist> copy;
    std::string createdId;
    bool shouldPush = false;
    int idx = -1;
    {
        WriteGuard lk(m_mutex, m_revision);
        YtSavedPlaylist pl;
        pl.id = makePlaylistId();
        createdId = pl.id;
        pl.name = cleanName;
        pl.browseId = browseId;
        pl.coverUrl = coverUrl;
        m_playlists.push_back(std::move(pl));
        idx = static_cast<int>(m_playlists.size()) - 1;
        copy = m_playlists;
        shouldPush = browseId.empty() && m_auth.isSignedIn();
    }
    savePlaylistsToDisk(copy);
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
    std::vector<YtSavedPlaylist> copy;
    std::string localPlId;
    std::string remoteBrowseId;
    std::string delName;
    bool shouldPush = false;
    {
        WriteGuard lk(m_mutex, m_revision);
        if (playlistIdx < 0 || playlistIdx >= static_cast<int>(m_playlists.size())) return false;
        const auto& target = m_playlists[playlistIdx];
        if (target.id == "liked" || target.browseId == "VLLM") return false; // Never delete Liked Songs!
        localPlId = target.id;
        remoteBrowseId = target.browseId;
        delName = target.name;
        // Also push if signed in even if browseId is pending from an in-flight PushCreatePlaylist!
        shouldPush = m_auth.isSignedIn();
        m_playlists.erase(m_playlists.begin() + playlistIdx);
        copy = m_playlists;
    }
    savePlaylistsToDisk(copy);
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
    std::string cleanName = CleanDiscordText(newName);
    if (cleanName.empty()) return false;
    std::vector<YtSavedPlaylist> copy;
    {
        WriteGuard lk(m_mutex, m_revision);
        if (playlistIdx < 0 || playlistIdx >= static_cast<int>(m_playlists.size())) return false;
        m_playlists[playlistIdx].name = cleanName;
        copy = m_playlists;
    }
    savePlaylistsToDisk(copy);
    return true;
}

bool YtMusicService::addTrackToPlaylist(int playlistIdx, const switube::YtTrack& track) {
    if (track.id.size() != 11 || track.isPlaylist || track.isArtist) return false;
    std::vector<YtSavedPlaylist> copy;
    std::string localPlId;
    std::string plName;
    bool shouldPush = false;
    {
        WriteGuard lk(m_mutex, m_revision);
        if (playlistIdx < 0 || playlistIdx >= static_cast<int>(m_playlists.size())) return false;
        auto& pl = m_playlists[playlistIdx];
        for (const auto& t : pl.tracks) {
            if (t.id == track.id) return false; // Already in playlist
        }
        if (pl.tracks.size() >= kMaxPlaylistTracks) return false;
        pl.tracks.push_back(cleanTrack(track));
        pl.remoteTrackCount = std::max<int>(pl.remoteTrackCount, static_cast<int>(pl.tracks.size()));
        if (pl.coverUrl.empty() && !track.imageUrl.empty()) {
            pl.coverUrl = track.imageUrl;
        }
        localPlId = pl.id;
        plName = pl.name;
        shouldPush = m_auth.isSignedIn();
        copy = m_playlists;
    }
    savePlaylistsToDisk(copy);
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
    std::vector<YtSavedPlaylist> copy;
    std::string localPlId;
    std::string remoteBrowseId;
    std::string plName;
    switube::YtTrack removedTrack;
    bool shouldPush = false;
    {
        WriteGuard lk(m_mutex, m_revision);
        if (playlistIdx < 0 || playlistIdx >= static_cast<int>(m_playlists.size())) return false;
        auto& pl = m_playlists[playlistIdx];
        if (trackIdx < 0 || trackIdx >= static_cast<int>(pl.tracks.size())) return false;
        removedTrack = pl.tracks[trackIdx];
        localPlId = pl.id;
        remoteBrowseId = (pl.id == "liked") ? "VLLM" : pl.browseId;
        plName = pl.name;
        shouldPush = m_auth.isSignedIn();
        pl.tracks.erase(pl.tracks.begin() + trackIdx);
        pl.remoteTrackCount = static_cast<int>(pl.tracks.size());
        copy = m_playlists;
    }
    savePlaylistsToDisk(copy);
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

int YtMusicService::saveTracksAsPlaylist(const std::string& name,
                                         const std::vector<switube::YtTrack>& tracks,
                                         const std::string& browseId,
                                         const std::string& coverUrl) {
    initialize();
    std::string cleanName = CleanDiscordText(name);
    if (cleanName.empty()) cleanName = "Saved Playlist";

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

    std::vector<YtSavedPlaylist> copy;
    std::string createdLocalId;
    std::vector<switube::YtTrack> pushTracks;
    bool shouldPushNew = false;
    int idx = -1;
    {
        WriteGuard lk(m_mutex, m_revision);
        // Update existing saved playlist if same YouTube browseId already exists (or starter "liked" for VLLM)!
        if (!browseId.empty()) {
            for (size_t i = 0; i < m_playlists.size(); ++i) {
                if (m_playlists[i].browseId == browseId ||
                    (browseId == "VLLM" && m_playlists[i].id == "liked")) {
                    m_playlists[i].name = cleanName;
                    m_playlists[i].browseId = browseId;
                    m_playlists[i].tracks = std::move(filtered);
                    m_playlists[i].remoteTrackCount = std::max<int>(
                        m_playlists[i].remoteTrackCount, static_cast<int>(m_playlists[i].tracks.size()));
                    if (!coverUrl.empty()) m_playlists[i].coverUrl = coverUrl;
                    else if (m_playlists[i].coverUrl.empty() && !m_playlists[i].tracks.empty())
                        m_playlists[i].coverUrl = m_playlists[i].tracks[0].imageUrl;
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
            if (browseId.empty() && m_auth.isSignedIn()) {
                shouldPushNew = true;
                pushTracks = pl.tracks;
            }
            m_playlists.push_back(std::move(pl));
            idx = static_cast<int>(m_playlists.size()) - 1;
        }
        copy = m_playlists;
    }
    savePlaylistsToDisk(copy);
    if (shouldPushNew && !createdLocalId.empty()) {
        Job cj;
        cj.kind = JobKind::PushCreatePlaylist;
        cj.arg = createdLocalId;
        cj.title = cleanName;
        enqueueJob(std::move(cj));
        // Push up to 25 tracks from saved queue so we don't spam API quotas
        for (size_t i = 0; i < pushTracks.size() && i < 25; ++i) {
            Job aj;
            aj.kind = JobKind::PushAddTrack;
            aj.arg = createdLocalId;
            aj.title = cleanName;
            aj.track = pushTracks[i];
            enqueueJob(std::move(aj));
        }
    }
    return idx;
}

void YtMusicService::saveRemotePlaylist(const std::string& browseId, const std::string& title,
                                        const std::string& coverUrl) {
    if (browseId.empty()) return;
    {
        WriteGuard lk(m_mutex, m_revision);
        m_syncingPlaylist = true;
        m_statusText = "Loading playlist \"" + (title.empty() ? "Playlist" : title) + "\"...";
    }
    Job j;
    j.kind = JobKind::SaveRemotePlaylist;
    j.arg = browseId;
    j.title = title.empty() ? "Saved Playlist" : title;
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
    WriteGuard lk(m_mutex, m_revision);
    int nextMode = (static_cast<int>(m_repeatMode) + 1) % 3;
    m_repeatMode = static_cast<YtRepeatMode>(nextMode);
    return m_repeatMode;
}

bool YtMusicService::toggleShuffle() {
    WriteGuard lk(m_mutex, m_revision);
    m_shuffle = !m_shuffle;
    return m_shuffle;
}

bool YtMusicService::removeFromQueue(int index) {
    WriteGuard lk(m_mutex, m_revision);
    if (index < 0 || index >= static_cast<int>(m_queue.size())) return false;
    m_queue.erase(m_queue.begin() + index);
    if (m_queue.empty()) {
        m_queueIndex = -1;
    } else if (index < m_queueIndex) {
        --m_queueIndex;
    } else if (index == m_queueIndex) {
        // Step back by 1 so auto-next (curIdx + 1) lands cleanly on the item that slid into `index`!
        m_queueIndex = index - 1;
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
        WriteGuard lk(m_mutex, m_revision);
        if (m_queue.empty()) return;
        const int sz = static_cast<int>(m_queue.size());
        if (m_shuffle && sz > 1) {
            static std::mt19937 rng{static_cast<uint32_t>(std::time(nullptr))};
            std::uniform_int_distribution<int> dist(0, sz - 2);
            int pick = dist(rng);
            if (pick >= m_queueIndex) ++pick;
            target = pick;
        } else {
            target = (m_queueIndex + 1) % sz;
        }
    }
    playFromQueue(target);
}

void YtMusicService::prev() {
    int target = -1;
    {
        WriteGuard lk(m_mutex, m_revision);
        if (m_queue.empty()) return;
        target = (m_queueIndex <= 0) ? (static_cast<int>(m_queue.size()) - 1) : (m_queueIndex - 1);
    }
    playFromQueue(target);
}

void YtMusicService::stop() {
    {
        WriteGuard lk(m_mutex, m_revision);
        m_loadingPlay = false;
        m_currentOffline = false;
        m_statusText.clear();
        ++m_playGen;
    }
    switube::YtAudioPlayer::getInstance().stop();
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
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_loadingPlay;
}

YtNowPlayingSummary YtMusicService::nowPlayingSummary() const {
    YtNowPlayingSummary out;
    auto& player = switube::YtAudioPlayer::getInstance();
    out.playing    = player.isPlaying();
    out.paused     = player.isPaused();
    out.positionMs = player.getPositionMs();
    out.durationMs = player.getDurationMs();
    std::lock_guard<std::mutex> lk(m_mutex);
    out.loadingPlay = m_loadingPlay;
    out.shuffle     = m_shuffle;
    out.offline     = m_currentOffline;
    out.repeatMode  = m_repeatMode;
    out.id          = m_current.id;
    out.title       = m_current.title;
    out.artist      = m_current.artist;
    if (out.durationMs == 0) out.durationMs = m_current.durationMs;
    return out;
}

void YtMusicService::update() {
    if (m_trackFinished.exchange(false)) {
        YtRepeatMode mode = YtRepeatMode::Off;
        bool shuffle = false;
        int curIdx = -1;
        int qSize = 0;
        {
            WriteGuard lk(m_mutex, m_revision);
            mode = m_repeatMode;
            shuffle = m_shuffle;
            curIdx = m_queueIndex;
            qSize = static_cast<int>(m_queue.size());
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
    std::string err = switube::YtAudioPlayer::getInstance().takeError();
    if (!err.empty()) {
        bool retryNow = false;
        int retryIdx = -1;
        {
            WriteGuard lk(m_mutex, m_revision);
            if ((err.find("403") != std::string::npos || err.find("410") != std::string::npos) &&
                m_streamRetryCount == 0 && !m_currentOffline &&
                m_queueIndex >= 0 && m_queueIndex < static_cast<int>(m_queue.size())) {
                m_streamRetryCount = 1;
                retryIdx = m_queueIndex;
                retryNow = true;
                m_statusText = "Refreshing audio stream URL...";
            } else {
                m_errorText = err;
                m_loadingPlay = false;
                m_streamRetryCount = 0;
            }
        }
        if (retryNow && retryIdx >= 0) {
            playFromQueue(retryIdx);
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

    std::lock_guard<std::mutex> lk(m_mutex);
    out.initialized         = m_clientReady;
    out.loadingFeed         = m_loadingFeed;
    out.loadingPlay         = m_loadingPlay;
    out.syncingPlaylist     = m_syncingPlaylist;
    out.shuffle             = m_shuffle;
    out.offline             = m_currentOffline;
    out.downloading         = m_downloading;
    out.downloadingTitle    = m_downloadingTitle;
    out.repeatMode          = m_repeatMode;
    out.queueIndex          = m_queueIndex;
    out.browseTitle         = m_browseTitle;
    out.browsePlaylistId    = m_browsePlaylistId;
    out.browsePlaylistCover = m_browsePlaylistCover;
    out.statusText          = m_statusText;
    out.errorText           = m_errorText;
    out.current             = m_current;
    out.speedDial           = m_speedDial;
    out.browseItems         = m_browseItems;
    out.queue               = m_queue;
    out.recent              = m_recent;
    out.playlists           = m_playlists;
    out.account.signedIn       = m_auth.isSignedIn();
    out.account.mode           = m_auth.mode;
    out.account.busy           = m_authBusy;
    out.account.oauthPolling   = m_oauthPolling;
    out.account.accountName    = m_auth.accountName;
    out.account.accountHandle  = m_auth.accountHandle;
    out.account.avatarUrl      = m_auth.avatarUrl;
    out.account.oauthClientId  = m_auth.oauthClientId;
    out.account.hasOAuthSecret = !m_auth.oauthClientSecret.empty();
    out.account.qrUrl          = m_qrUrl;
    out.account.qrUserCode     = m_qrUserCode;
    out.account.authStatus     = m_authStatus;
    out.account.authError      = m_authError;
    if (out.durationMs == 0) out.durationMs = out.current.durationMs;
    return out;
}

void YtMusicService::refreshSnapshot(YtMusicSnapshot& cache, uint64_t& lastRev) const {
    const uint64_t curRev = m_revision.load(std::memory_order_acquire);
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

void YtMusicService::downloadWorkerLoop() {
    moveToWorkerCores();
    while (!m_stop.load()) {
        switube::YtTrack track;
        {
            std::unique_lock<std::mutex> lk(m_mutex);
            m_dlCv.wait(lk, [this]() { return m_stop.load() || !m_dlJobs.empty(); });
            if (m_stop.load()) break;
            track = std::move(m_dlJobs.front());
            m_dlJobs.pop_front();
            m_downloading = true;
            m_downloadingTitle = track.title;
            bumpRevision();
        }
        const std::string dst = offlineFilePath(track.id);
        std::string errMsg;
        if (!dst.empty()) {
            switube::AudioStreamUrl stream;
            if (m_client.resolveAudioStream(track.id, stream) && !stream.url.empty()) {
                std::error_code ec;
                fs::create_directories(kDownloadsDir, ec);
                const std::string tmp = dst + ".tmp";
                FILE* f = std::fopen(tmp.c_str(), "wb");
                if (f) {
                    size_t totalWritten = 0;
                    errMsg = switube::native::transferAudio(
                        stream.url, stream.contentLength, m_stop,
                        [&](std::span<const std::uint8_t> bytes) {
                            if (bytes.empty()) return true;
                            size_t n = std::fwrite(bytes.data(), 1, bytes.size(), f);
                            totalWritten += n;
                            return n == bytes.size();
                        });
                    std::fclose(f);
                    if (errMsg.empty() && !m_stop.load() && totalWritten > 4096) {
                        fs::remove(dst, ec);
                        ec.clear();
                        fs::rename(tmp, dst, ec);
                        if (ec) errMsg = "Could not save offline file.";
                        else switchu::commitSdCard("yt_download");
                    } else {
                        fs::remove(tmp, ec);
                        if (errMsg.empty()) errMsg = "Offline download was incomplete.";
                    }
                } else {
                    errMsg = "Could not create offline file on microSD.";
                }
            } else {
                errMsg = "Could not resolve audio stream for download.";
            }
        } else {
            errMsg = "Invalid track ID.";
        }
        WriteGuard lk(m_mutex, m_revision);
        m_downloading = !m_dlJobs.empty();
        if (!m_downloading) m_downloadingTitle.clear();
        if (errMsg.empty()) {
            m_downloadedIds.insert(track.id);
            m_statusText = "Saved offline: " + track.title;
            m_errorText.clear();
        } else if (!m_stop.load()) {
            m_errorText = errMsg;
        }
    }
}

void YtMusicService::workerLoop() {
    moveToWorkerCores();
    switube::native::cancel = &m_stop;
    while (!m_stop.load()) {
        Job job;
        {
            std::unique_lock<std::mutex> lk(m_mutex);
            m_jobCv.wait(lk, [this]() { return m_stop.load() || !m_jobs.empty(); });
            if (m_stop.load()) break;
            job = std::move(m_jobs.front());
            m_jobs.pop_front();
        }

        if (!m_clientReady) {
            m_client.init();
            WriteGuard lk(m_mutex, m_revision);
            m_clientReady = true;
        }

        if (job.kind == JobKind::HomeFeed) {
            std::vector<switube::YtShelf> shelves;
            bool ok = m_client.getHomeFeed(shelves);
            std::vector<switube::YtTrack> speedDialCands;
            std::vector<switube::YtTrack> flat;
            auto toLow = [](std::string s) {
                std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                return s;
            };
            // Pull native Speed Dial / Listen Again / Quick Picks shelf first when present (Cookie auth!)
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
            // Under OAuth (where WEB_REMIX FEmusic_home is anonymous), prioritize user's synced Liked Songs & Playlists at top of Home!
            const auto curAuth = m_client.auth();
            if (curAuth.mode == switube::YtAuthMode::OAuth && curAuth.isSignedIn()) {
                std::vector<switube::YtTrack> personalDial;
                WriteGuard lk(m_mutex, m_revision);
                for (const auto& pl : m_playlists) {
                    if (pl.browseId == "VLLM" || pl.id == "liked") {
                        for (size_t i = 0; i < pl.tracks.size() && i < 12; ++i) {
                            flat.push_back(pl.tracks[i]);
                            if (personalDial.size() < 3) personalDial.push_back(pl.tracks[i]);
                        }
                    } else if (!pl.browseId.empty()) {
                        switube::YtTrack card;
                        card.id = pl.browseId;
                        card.title = pl.name;
                        card.artist = std::to_string(std::max<int>(static_cast<int>(pl.tracks.size()), pl.remoteTrackCount)) + " tracks";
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
            WriteGuard lk(m_mutex, m_revision);
            m_loadingFeed = false;
            if (!flat.empty() || ok) {
                m_browseItems = std::move(flat);
                rebuildSpeedDialLocked(speedDialCands);
                m_errorText.clear();
            } else {
                m_errorText = "Could not load YouTube Music feed (check Wi-Fi).";
            }
        } else if (job.kind == JobKind::Search) {
            std::vector<switube::YtTrack> res;
            std::string cont;
            bool ok = m_client.searchTracks(job.arg, job.filter, res, cont, "", 25);
            if ((!ok || res.empty()) && job.filter != switube::YtSearchFilter::All) {
                ok = m_client.searchTracks(job.arg, switube::YtSearchFilter::All, res, cont, "", 25);
            }
            for (auto& t : res) t = cleanTrack(std::move(t));
            WriteGuard lk(m_mutex, m_revision);
            m_loadingFeed = false;
            if (ok && !res.empty()) {
                m_browseItems = std::move(res);
                m_errorText.clear();
            } else {
                m_browseItems.clear();
                m_errorText = "No YouTube Music results for \"" + job.arg + "\".";
            }
        } else if (job.kind == JobKind::Playlist) {
            std::vector<switube::YtTrack> res;
            bool ok = m_client.getPlaylistTracks(job.arg, res);
            for (auto& t : res) t = cleanTrack(std::move(t));
            WriteGuard lk(m_mutex, m_revision);
            m_loadingFeed = false;
            if (ok && !res.empty()) {
                m_browseItems = std::move(res);
                if (m_browsePlaylistCover.empty() && !m_browseItems.empty()) {
                    m_browsePlaylistCover = m_browseItems[0].imageUrl;
                }
                m_errorText.clear();
            } else {
                m_errorText = "Could not open playlist.";
            }
        } else if (job.kind == JobKind::SaveRemotePlaylist) {
            std::vector<switube::YtTrack> res;
            bool ok = m_client.getPlaylistTracks(job.arg, res);
            for (auto& t : res) t = cleanTrack(std::move(t));
            if (ok && !res.empty()) {
                int idx = saveTracksAsPlaylist(job.title, res, job.arg, job.coverUrl);
                WriteGuard lk(m_mutex, m_revision);
                m_syncingPlaylist = false;
                if (idx >= 0) {
                    m_statusText = "Synced \"" + job.title + "\" (" +
                                   std::to_string(res.size()) + " tracks)";
                    m_errorText.clear();
                } else {
                    m_errorText = "No playable songs found in playlist.";
                }
            } else {
                WriteGuard lk(m_mutex, m_revision);
                m_syncingPlaylist = false;
                m_errorText = "Could not fetch tracks for playlist \"" + job.title + "\".";
            }
        } else if (job.kind == JobKind::ResolveAndPlay) {
            uint64_t myGen = 0;
            {
                WriteGuard lk(m_mutex, m_revision);
                myGen = m_playGen;
            }
            // Instant zero-network playback if the track is already downloaded offline!
            const std::string localPath = offlineFilePath(job.track.id);
            if (!localPath.empty() && isTrackDownloaded(job.track.id)) {
                if (m_stop.load()) break;
                bool stillCurrent = false;
                {
                    WriteGuard lk(m_mutex, m_revision);
                    stillCurrent = (m_playGen == myGen);
                }
                if (!stillCurrent) continue;
                switube::YtAudioPlayer::getInstance().play(localPath, job.track.durationMs, 0);
                WriteGuard lk(m_mutex, m_revision);
                m_loadingPlay = false;
                m_currentOffline = true;
                m_statusText = "Playing Offline (microSD)";
                m_errorText.clear();
                continue;
            }

            switube::AudioStreamUrl stream;
            bool ok = m_client.resolveAudioStream(job.track.id, stream);
            if (m_stop.load()) break;

            bool stillCurrent = false;
            {
                WriteGuard lk(m_mutex, m_revision);
                stillCurrent = (m_playGen == myGen);
            }
            if (!stillCurrent) continue;

            if (ok && !stream.url.empty()) {
                uint32_t dur = stream.approxDurationMs ? stream.approxDurationMs : job.track.durationMs;
                switube::YtAudioPlayer::getInstance().play(stream.url, dur, stream.contentLength);
                WriteGuard lk(m_mutex, m_revision);
                m_loadingPlay = false;
                m_currentOffline = false;
                m_statusText = "Streaming " + (stream.codec.empty() ? "Audio" : stream.codec);
                m_errorText.clear();
            } else {
                WriteGuard lk(m_mutex, m_revision);
                m_loadingPlay = false;
                m_currentOffline = false;
                m_statusText.clear();
                m_errorText = "Could not resolve audio stream for this track.";
            }
        } else if (job.kind == JobKind::DownloadTrack) {
            const std::string dst = offlineFilePath(job.track.id);
            std::string errMsg;
            if (!dst.empty()) {
                switube::AudioStreamUrl stream;
                if (m_client.resolveAudioStream(job.track.id, stream) && !stream.url.empty()) {
                    std::error_code ec;
                    fs::create_directories(kDownloadsDir, ec);
                    const std::string tmp = dst + ".tmp";
                    FILE* f = std::fopen(tmp.c_str(), "wb");
                    if (f) {
                        size_t totalWritten = 0;
                        errMsg = switube::native::transferAudio(
                            stream.url, stream.contentLength, m_stop,
                            [&](std::span<const std::uint8_t> bytes) {
                                if (bytes.empty()) return true;
                                size_t n = std::fwrite(bytes.data(), 1, bytes.size(), f);
                                totalWritten += n;
                                return n == bytes.size();
                            });
                        std::fclose(f);
                        if (errMsg.empty() && !m_stop.load() && totalWritten > 4096) {
                            fs::remove(dst, ec);
                            ec.clear();
                            fs::rename(tmp, dst, ec);
                            if (ec) errMsg = "Could not save offline file.";
                            else switchu::commitSdCard("yt_download");
                        } else {
                            fs::remove(tmp, ec);
                            if (errMsg.empty()) errMsg = "Offline download was incomplete.";
                        }
                    } else {
                        errMsg = "Could not create offline file on microSD.";
                    }
                } else {
                    errMsg = "Could not resolve audio stream for download.";
                }
            } else {
                errMsg = "Invalid track ID.";
            }
            WriteGuard lk(m_mutex, m_revision);
            m_downloading = false;
            m_downloadingTitle.clear();
            if (errMsg.empty()) {
                m_downloadedIds.insert(job.track.id);
                m_statusText = "Saved offline: " + job.track.title;
                m_errorText.clear();
            } else if (!m_stop.load()) {
                m_errorText = errMsg;
            }
        } else if (job.kind == JobKind::VerifyCookieAuth) {
            switube::YtAuthConfig parsed;
            {
                WriteGuard lk(m_mutex, m_revision);
                parsed.oauthClientId = m_auth.oauthClientId;
                parsed.oauthClientSecret = m_auth.oauthClientSecret;
            }
            std::string err;
            bool ok = switube::YtMusicClient::parseRawCookieOrHeaders(job.arg, parsed, err);
            if (ok) {
                ok = m_client.verifyAndFetchAccountInfo(parsed, err);
            }
            if (ok) {
                parsed.accountName = CleanDiscordText(parsed.accountName);
                parsed.accountHandle = CleanDiscordText(parsed.accountHandle);
                if (parsed.accountName.empty()) parsed.accountName = "YouTube Music User";
                saveAuthToDisk(parsed);
                {
                    WriteGuard lk(m_mutex, m_revision);
                    m_auth = parsed;
                    m_authBusy = false;
                    m_authStatus = "Signed in as " + parsed.accountName + "!";
                    m_authError.clear();
                }
                requestHomeFeed();
                requestAutoSyncAccount();
            } else {
                // Restore previous auth on client if verification failed
                switube::YtAuthConfig prev;
                {
                    WriteGuard lk(m_mutex, m_revision);
                    prev = m_auth;
                    m_authBusy = false;
                    m_authError = err.empty() ? "Could not verify YouTube Music cookie" : err;
                    m_authStatus.clear();
                }
                m_client.setAuth(prev);
            }
        } else if (job.kind == JobKind::FetchLikedSongs) {
            std::vector<switube::YtTrack> liked;
            std::string err;
            bool ok = m_client.getLikedTracks(liked, err);
            for (auto& t : liked) t = cleanTrack(std::move(t));
            if (ok && !liked.empty()) {
                saveTracksAsPlaylist("Liked Songs", liked, "VLLM", liked[0].imageUrl);
                WriteGuard lk(m_mutex, m_revision);
                m_loadingFeed = false;
                m_browseItems = std::move(liked);
                m_browseTitle = "Liked Songs (YT)";
                m_browsePlaylistId = "VLLM";
                if (!m_browseItems.empty()) m_browsePlaylistCover = m_browseItems[0].imageUrl;
                m_authStatus = "Loaded " + std::to_string(m_browseItems.size()) + " Liked Songs";
                m_authError.clear();
                m_errorText.clear();
            } else {
                WriteGuard lk(m_mutex, m_revision);
                m_loadingFeed = false;
                m_authError = err.empty() ? "Could not load Liked Songs" : err;
                m_errorText = m_authError;
            }
        } else if (job.kind == JobKind::SyncAccountPlaylists) {
            std::vector<switube::YtTrack> pls;
            std::string err;
            bool ok = m_client.getAccountPlaylists(pls, err);
            for (auto& p : pls) p = cleanTrack(std::move(p));
            if (ok && !pls.empty()) {
                mergeRemotePlaylistsIntoLibrary(pls);
            }
            WriteGuard lk(m_mutex, m_revision);
            m_authBusy = false;
            m_loadingFeed = false;
            if (ok && !pls.empty()) {
                rebuildSpeedDialLocked(pls);
                m_authStatus = "Synced " + std::to_string(pls.size()) + " YouTube playlists into Playlists tab!";
                m_authError.clear();
                m_errorText.clear();
            } else {
                m_authError = err.empty() ? "No YouTube playlists found" : err;
                m_errorText = m_authError;
            }
        } else if (job.kind == JobKind::AutoSyncAccount) {
            // Full background sync of Liked Songs + All YouTube Playlists + Speed Dial!
            std::vector<switube::YtTrack> liked;
            std::string likedErr;
            if (m_client.getLikedTracks(liked, likedErr) && !liked.empty()) {
                for (auto& t : liked) t = cleanTrack(std::move(t));
                saveTracksAsPlaylist("Liked Songs", liked, "VLLM", liked[0].imageUrl);
            }
            if (m_stop.load()) break;

            std::vector<switube::YtTrack> pls;
            std::string plErr;
            if (m_client.getAccountPlaylists(pls, plErr) && !pls.empty()) {
                for (auto& p : pls) p = cleanTrack(std::move(p));
                mergeRemotePlaylistsIntoLibrary(pls);
                // Pre-populate tracks for the user's top 3 playlists immediately so they open instantly!
                int prefetched = 0;
                for (const auto& pl : pls) {
                    if (m_stop.load() || prefetched >= 3) break;
                    if (pl.id.empty() || pl.id == "VLLM") continue;
                    std::vector<switube::YtTrack> trks;
                    if (m_client.getPlaylistTracks(pl.id, trks) && !trks.empty()) {
                        for (auto& t : trks) t = cleanTrack(std::move(t));
                        saveTracksAsPlaylist(pl.title, trks, pl.id, pl.imageUrl);
                        ++prefetched;
                    }
                }
            }
            if (m_stop.load()) break;

            // Build personalized Speed Dial & update Home Feed with user's synced songs/playlists!
            std::vector<switube::YtTrack> dialSeed;
            for (size_t i = 0; i < liked.size() && i < 3; ++i) dialSeed.push_back(liked[i]);
            for (size_t i = 0; i < pls.size() && dialSeed.size() < 5; ++i) dialSeed.push_back(pls[i]);

            {
                WriteGuard lk(m_mutex, m_revision);
                m_authBusy = false;
                rebuildSpeedDialLocked(dialSeed);
                // If user is currently on Home Feed (OAuth), prepend their Liked Songs right into Home Feed!
                if (m_auth.mode == switube::YtAuthMode::OAuth && m_browsePlaylistId.empty() &&
                    (m_browseTitle == "Home Feed" || m_browseTitle == "YouTube Music") && !liked.empty()) {
                    std::vector<switube::YtTrack> merged;
                    merged.reserve(liked.size() + m_browseItems.size());
                    for (size_t i = 0; i < liked.size() && i < 15; ++i) merged.push_back(liked[i]);
                    for (const auto& t : m_browseItems) {
                        bool dup = false;
                        for (const auto& ex : merged) if (ex.id == t.id) { dup = true; break; }
                        if (!dup) merged.push_back(t);
                        if (merged.size() >= 45) break;
                    }
                    m_browseItems = std::move(merged);
                }
                std::string msg = "Synced ";
                if (!liked.empty()) msg += std::to_string(liked.size()) + " Liked Songs";
                if (!pls.empty()) {
                    if (!liked.empty()) msg += " & ";
                    msg += std::to_string(pls.size()) + " YouTube Playlists";
                }
                if (!liked.empty() || !pls.empty()) {
                    m_authStatus = msg + "!";
                    m_authError.clear();
                } else if (!likedErr.empty() || !plErr.empty()) {
                    m_authError = !plErr.empty() ? plErr : likedErr;
                }
            }
        } else if (job.kind == JobKind::PushCreatePlaylist) {
            std::string remoteBrowseId, err;
            if (m_client.createRemotePlaylist(job.title, remoteBrowseId, err) && !remoteBrowseId.empty()) {
                std::vector<YtSavedPlaylist> copy;
                bool updated = false;
                {
                    WriteGuard lk(m_mutex, m_revision);
                    m_createdRemoteIdByLocal[job.arg] = remoteBrowseId;
                    for (auto& pl : m_playlists) {
                        if (pl.id == job.arg) {
                            pl.browseId = remoteBrowseId;
                            updated = true;
                            break;
                        }
                    }
                    if (updated) copy = m_playlists;
                    m_statusText = "Created \"" + job.title + "\" on YouTube!";
                    m_authStatus = m_statusText;
                    m_authError.clear();
                }
                if (updated) savePlaylistsToDisk(copy);
            } else {
                WriteGuard lk(m_mutex, m_revision);
                m_authError = err;
                if (!err.empty()) m_statusText = err;
            }
        } else if (job.kind == JobKind::PushAddTrack) {
            // Look up latest browseId by local playlist ID (picks up browseId just created by PushCreatePlaylist!)
            std::string targetBrowseId;
            {
                WriteGuard lk(m_mutex, m_revision);
                for (const auto& pl : m_playlists) {
                    if (pl.id == job.arg) {
                        targetBrowseId = (pl.id == "liked") ? "VLLM" : pl.browseId;
                        break;
                    }
                }
                if (targetBrowseId.empty()) {
                    auto it = m_createdRemoteIdByLocal.find(job.arg);
                    if (it != m_createdRemoteIdByLocal.end()) targetBrowseId = it->second;
                }
            }
            if (!targetBrowseId.empty()) {
                std::string err;
                if (m_client.addTrackToRemotePlaylist(targetBrowseId, job.track.id, err)) {
                    WriteGuard lk(m_mutex, m_revision);
                    m_statusText = (targetBrowseId == "VLLM")
                        ? ("Liked \"" + job.track.title + "\" on YouTube!")
                        : ("Synced \"" + job.track.title + "\" to YouTube playlist!");
                    m_authError.clear();
                } else {
                    WriteGuard lk(m_mutex, m_revision);
                    m_authError = err;
                    if (!err.empty()) m_statusText = err;
                }
            }
        } else if (job.kind == JobKind::PushRemoveTrack) {
            std::string targetBrowseId = job.arg;
            if (targetBrowseId.empty() && !job.localPlId.empty()) {
                WriteGuard lk(m_mutex, m_revision);
                for (const auto& pl : m_playlists) {
                    if (pl.id == job.localPlId) {
                        targetBrowseId = (pl.id == "liked") ? "VLLM" : pl.browseId;
                        break;
                    }
                }
                if (targetBrowseId.empty()) {
                    auto it = m_createdRemoteIdByLocal.find(job.localPlId);
                    if (it != m_createdRemoteIdByLocal.end()) targetBrowseId = it->second;
                }
            }
            if (!targetBrowseId.empty()) {
                std::string err;
                if (m_client.removeTrackFromRemotePlaylist(targetBrowseId, job.track.id, err)) {
                    WriteGuard lk(m_mutex, m_revision);
                    m_statusText = (targetBrowseId == "VLLM")
                        ? ("Unliked \"" + job.track.title + "\" on YouTube")
                        : ("Removed \"" + job.track.title + "\" from YouTube playlist");
                    m_authError.clear();
                } else {
                    WriteGuard lk(m_mutex, m_revision);
                    m_authError = err;
                    if (!err.empty()) m_statusText = err;
                }
            }
        } else if (job.kind == JobKind::PushDeletePlaylist) {
            std::string targetBrowseId = job.arg;
            if (targetBrowseId.empty() && !job.localPlId.empty()) {
                WriteGuard lk(m_mutex, m_revision);
                auto it = m_createdRemoteIdByLocal.find(job.localPlId);
                if (it != m_createdRemoteIdByLocal.end()) targetBrowseId = it->second;
            }
            if (!targetBrowseId.empty()) {
                std::string err;
                if (m_client.deleteRemotePlaylist(targetBrowseId, err)) {
                    WriteGuard lk(m_mutex, m_revision);
                    if (!job.localPlId.empty()) m_createdRemoteIdByLocal.erase(job.localPlId);
                    m_statusText = "Deleted \"" + job.title + "\" from YouTube";
                    m_authError.clear();
                } else {
                    WriteGuard lk(m_mutex, m_revision);
                    m_authError = err;
                    if (!err.empty()) m_statusText = err;
                }
            }
        }
    }
    switube::native::cancel = nullptr;
}

} // namespace cocoon
