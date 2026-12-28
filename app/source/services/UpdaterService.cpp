#include "services/UpdaterService.hpp"
#include "core/Config.hpp"
#include "core/WorkerAffinity.hpp"
#include "services/DaemonBridge.hpp"
#include "switchu/sd_commit.hpp"
#include "switchu/tls_roots.hpp"

#include <curl/curl.h>
#include <minizip/unzip.h>
#include <nlohmann/json.hpp>
#include <sys/statvfs.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <vector>

namespace fs = std::filesystem;

namespace chrysalis {

namespace {

#ifndef CHRYSALIS_VERSION
#define CHRYSALIS_VERSION "1.1.0"
#endif

constexpr const char* kZipPartPath  = "sdmc:/switch/ChrysalisNX/cache/update.zip.part";
constexpr const char* kZipFinalPath = "sdmc:/switch/ChrysalisNX/cache/update.zip";

struct SemVer {
    int major = 0;
    int minor = 0;
    int patch = 0;
};

std::string stripLeadingV(const std::string& raw) {
    size_t i = 0;
    while (i < raw.size() && (std::isspace(static_cast<unsigned char>(raw[i])) || raw[i] == 'v' || raw[i] == 'V')) {
        ++i;
    }
    return raw.substr(i);
}

SemVer parseSemVer(const std::string& raw) {
    SemVer v{};
    const std::string s = stripLeadingV(raw);
    int parts[3] = {0, 0, 0};
    int idx = 0;
    int cur = 0;
    bool haveDigit = false;
    for (char c : s) {
        if (c >= '0' && c <= '9') {
            cur = cur * 10 + (c - '0');
            haveDigit = true;
        } else if (c == '.' && idx < 2) {
            parts[idx++] = cur;
            cur = 0;
            haveDigit = false;
        } else {
            break;
        }
    }
    if (haveDigit && idx < 3) parts[idx] = cur;
    v.major = parts[0];
    v.minor = parts[1];
    v.patch = parts[2];
    return v;
}

std::string parseStr(const nlohmann::json& j, const char* key) {
    if (!j.contains(key)) return {};
    const auto& v = j[key];
    if (v.is_string()) return v.get<std::string>();
    return {};
}

std::string summarizeReleaseNotes(const std::string& raw) {
    std::string out;
    out.reserve(240);
    bool lastSpace = false;
    for (char c : raw) {
        if (c == '\r') continue;
        if (c == '#' || c == '*' || c == '`') continue;
        if (c == '\n') {
            if (!out.empty() && out.back() != '\n') out.push_back('\n');
            lastSpace = true;
            continue;
        }
        if (std::isspace(static_cast<unsigned char>(c))) {
            if (!lastSpace && !out.empty()) out.push_back(' ');
            lastSpace = true;
        } else {
            out.push_back(c);
            lastSpace = false;
        }
        if (out.size() >= 210) {
            out += "...";
            break;
        }
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '\n')) out.pop_back();
    return out;
}

size_t writeToString(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* s = static_cast<std::string*>(userdata);
    const size_t n = size * nmemb;
    if (s->size() + n > 2 * 1024 * 1024) return 0;
    s->append(static_cast<const char*>(ptr), n);
    return n;
}

size_t discardWrite(void*, size_t size, size_t nmemb, void*) {
    return size * nmemb;
}

struct FileWriteCtx {
    FILE* file = nullptr;
    uint64_t written = 0;
    bool writeError = false;
};

size_t writeToFile(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* ctx = static_cast<FileWriteCtx*>(userdata);
    if (!ctx || !ctx->file) return 0;
    const size_t total = size * nmemb;
    if (total == 0) return 0;
    const size_t w = std::fwrite(ptr, 1, total, ctx->file);
    ctx->written += w;
    if (w != total) {
        ctx->writeError = true;
        return 0;
    }
    return w;
}

struct ProgressCtx {
    UpdaterService* self = nullptr;
    std::atomic<bool>* stop = nullptr;
    std::atomic<bool>* cancel = nullptr;
    std::mutex* mutex = nullptr;
    UpdateSnapshot* snap = nullptr;
    std::atomic<uint64_t>* rev = nullptr;
    uint64_t fallbackTotal = 0;
    uint64_t lastReported = 0;
};

int xferProgressCb(void* clientp, curl_off_t dltotal, curl_off_t dlnow, curl_off_t, curl_off_t) {
    auto* p = static_cast<ProgressCtx*>(clientp);
    if (!p) return 0;
    if (p->stop->load(std::memory_order_relaxed) || p->cancel->load(std::memory_order_relaxed)) {
        return 1;
    }
    const uint64_t nowB = dlnow > 0 ? static_cast<uint64_t>(dlnow) : 0ULL;
    const uint64_t totB = dltotal > 0 ? static_cast<uint64_t>(dltotal) : p->fallbackTotal;
    if (nowB >= p->lastReported + (128 * 1024) || (totB > 0 && nowB >= totB)) {
        p->lastReported = nowB;
        std::lock_guard<std::mutex> lk(*p->mutex);
        p->snap->downloadedBytes = nowB;
        if (totB > 0) p->snap->totalBytes = totB;
        p->snap->revision = p->rev->fetch_add(1, std::memory_order_relaxed) + 1;
    }
    return 0;
}

std::string normalizeZipEntryPath(const char* raw) {
    if (!raw) return {};
    std::string p(raw);
    while (p.rfind("./", 0) == 0) p.erase(0, 2);
    return p;
}

bool isSafeZipPath(const std::string& p) {
    if (p.empty() || p.size() > 240) return false;
    if (p[0] == '/' || p[0] == '\\') return false;
    if (p.find('\\') != std::string::npos) return false;
    if (p.find("..") != std::string::npos) return false;
    if (p.find(':') != std::string::npos) return false;
    return true;
}

bool startsWith(const std::string& s, const char* prefix) {
    const size_t n = std::strlen(prefix);
    return s.size() >= n && s.compare(0, n, prefix) == 0;
}

bool isAllowedInstallPath(const std::string& p, bool qlaunchActive) {
    if (startsWith(p, "atmosphere/contents/0100000000001000/")) {
        return qlaunchActive;
    }
    if (startsWith(p, "switch/ChrysalisManager/")) {
        return true;
    }
    if (startsWith(p, "switch/ChrysalisNX/")) {
        const std::string rel = p.substr(std::strlen("switch/ChrysalisNX/"));
        if (rel.empty()) return false;
        // Strictly preserve all user configs, credentials, themes, music, custom SFX, cache & backup!
        if (rel == "config.json" || rel == "config.override.json" ||
            rel == "sgdb_overrides.json" || rel == "sgdb_neg.json" ||
            rel == "yt_auth.json" || rel == "yt_playlists.json" || rel == "yt_recent.json" ||
            rel == "discord.json" || rel == "discord_accounts.json" || rel == "discord_hosts.txt" ||
            rel == "backups/prev_qlaunch_exefs.nsp") {
            return false;
        }
        if (startsWith(rel, "music/") || startsWith(rel, "themes/") ||
            startsWith(rel, "sounds/") || startsWith(rel, "cache/") ||
            startsWith(rel, "wallpapers/") || startsWith(rel, "custom_art/") ||
            startsWith(rel, "backups/")) {
            return false;
        }
        return true;
    }
    return false;
}

bool isQLaunchInstalledOnSd() {
    if (DaemonBridge::isQLaunchBuild()) return true;
    std::error_code ec;
    return fs::is_regular_file("sdmc:/atmosphere/contents/0100000000001000/exefs.nsp", ec) && !ec;
}

} // namespace

std::string UpdaterService::currentVersion() {
    return CHRYSALIS_VERSION;
}

int UpdaterService::compareVersions(const std::string& a, const std::string& b) {
    const SemVer va = parseSemVer(a);
    const SemVer vb = parseSemVer(b);
    if (va.major != vb.major) return (va.major < vb.major) ? -1 : 1;
    if (va.minor != vb.minor) return (va.minor < vb.minor) ? -1 : 1;
    if (va.patch != vb.patch) return (va.patch < vb.patch) ? -1 : 1;
    return 0;
}

void UpdaterService::initialize(bool autoCheckOnBoot) {
    shutdown();
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_snap = UpdateSnapshot{};
        m_snap.currentVersion = currentVersion();
        m_autoCheckOnBoot = autoCheckOnBoot;
        m_snap.revision = m_revision.fetch_add(1) + 1;
    }
    m_stop.store(false);
    m_cancel.store(false);
    m_wantCheck.store(false);
    m_wantManual.store(false);
    m_wantInstall.store(false);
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

void UpdaterService::requestStop() {
    m_stop.store(true);
    m_cancel.store(true);
    m_cv.notify_all();
}

void UpdaterService::shutdown() {
    requestStop();
    if (m_worker.joinable()) m_worker.join();
}

void UpdaterService::checkNow(bool manual) {
    if (isBusy()) return;
    m_wantManual.store(manual);
    m_wantCheck.store(true);
    m_cv.notify_one();
}

void UpdaterService::startInstall() {
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (m_snap.state == UpdateState::Downloading ||
            m_snap.state == UpdateState::Installing ||
            m_snap.state == UpdateState::Checking) {
            return;
        }
        if (m_snap.assetApiUrl.empty() && m_snap.assetBrowserUrl.empty()) {
            return;
        }
    }
    m_cancel.store(false);
    m_wantInstall.store(true);
    m_cv.notify_one();
}

void UpdaterService::cancelDownload() {
    m_cancel.store(true);
}

UpdateSnapshot UpdaterService::snapshot() const {
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_snap;
}

bool UpdaterService::isBusy() const {
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_snap.state == UpdateState::Checking ||
           m_snap.state == UpdateState::Downloading ||
           m_snap.state == UpdateState::Installing;
}

bool UpdaterService::isInstalling() const {
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_snap.state == UpdateState::Installing;
}

bool UpdaterService::hasUpdateAvailable() const {
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_snap.updateAvailable && m_snap.state == UpdateState::UpdateAvailable;
}

bool UpdaterService::isReadyToReboot() const {
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_snap.state == UpdateState::ReadyToReboot;
}

bool UpdaterService::httpGetJson(const std::string& url, std::string& outBody, long& outCode, std::string& outErr) const {
    outBody.clear();
    outCode = 0;
    outErr.clear();
    if (m_stop.load()) return false;

    CURL* curl = curl_easy_init();
    if (!curl) {
        outErr = "Network init failed";
        return false;
    }

    struct curl_slist* hdrs = nullptr;
    hdrs = curl_slist_append(hdrs, "Accept: application/vnd.github+json");
    hdrs = curl_slist_append(hdrs, "X-GitHub-Api-Version: 2022-11-28");

    const std::string ua = "ChrysalisNX/" + currentVersion();
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, ua.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeToString);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &outBody);
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 3L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, const_cast<std::atomic<bool>*>(&m_stop));
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
        +[](void* p, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
            return (p && static_cast<const std::atomic<bool>*>(p)->load(std::memory_order_relaxed)) ? 1 : 0;
        });

    CURLcode res = switchu::tls::perform(
        curl, url, switchu::tls::kHomeCerts, [&]() { outBody.clear(); },
        [this]() { return m_stop.load(std::memory_order_relaxed); });
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &outCode);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);

    if (res != CURLE_OK) {
        outErr = (res == CURLE_COULDNT_RESOLVE_HOST || res == CURLE_COULDNT_CONNECT)
               ? "No internet connection"
               : std::string("Network error (") + std::to_string(static_cast<int>(res)) + ")";
        return false;
    }
    if (outCode == 403 || outCode == 429) {
        outErr = "GitHub rate limit — try again later";
        return false;
    }
    if (outCode < 200 || outCode >= 300) {
        outErr = "GitHub HTTP " + std::to_string(outCode);
        return false;
    }
    return true;
}

bool UpdaterService::resolveRedirect(const std::string& url, const char* acceptHdr,
                                     std::string& outFinalUrl, std::string& outErr) const {
    outFinalUrl.clear();
    outErr.clear();
    if (m_stop.load() || m_cancel.load()) return false;

    CURL* curl = curl_easy_init();
    if (!curl) {
        outErr = "Network init failed";
        return false;
    }

    struct curl_slist* hdrs = nullptr;
    if (acceptHdr && acceptHdr[0] != '\0') {
        hdrs = curl_slist_append(hdrs, acceptHdr);
    }

    const std::string ua = "ChrysalisNX/" + currentVersion();
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    if (hdrs) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, ua.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, discardWrite);
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, const_cast<UpdaterService*>(this));
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
        +[](void* p, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
            auto* self = static_cast<const UpdaterService*>(p);
            return (self && (self->m_stop.load(std::memory_order_relaxed) ||
                             self->m_cancel.load(std::memory_order_relaxed))) ? 1 : 0;
        });

    CURLcode res = switchu::tls::perform(
        curl, url, switchu::tls::kHomeCerts, nullptr,
        [this]() { return m_stop.load(std::memory_order_relaxed) || m_cancel.load(std::memory_order_relaxed); });
    long code = 0;
    char* redir = nullptr;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_getinfo(curl, CURLINFO_REDIRECT_URL, &redir);

    if (res == CURLE_OK && redir && redir[0] != '\0' && (code == 301 || code == 302 || code == 307 || code == 308)) {
        outFinalUrl = redir;
    } else if (res == CURLE_OK && code >= 200 && code < 300) {
        outFinalUrl = url;
    } else {
        outErr = (res != CURLE_OK)
               ? (std::string("Redirect failed (") + std::to_string(static_cast<int>(res)) + ")")
               : ("Download HTTP " + std::to_string(code));
    }

    if (hdrs) curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);
    return !outFinalUrl.empty();
}

bool UpdaterService::downloadFile(const std::string& url, const std::string& dstPath,
                                  uint64_t expectedSize, std::string& outErr) {
    outErr.clear();
    if (m_stop.load() || m_cancel.load()) return false;

    std::error_code ec;
    fs::create_directories(fs::path(dstPath).parent_path(), ec);
    fs::remove(dstPath, ec);

    FILE* fp = std::fopen(dstPath.c_str(), "wb");
    if (!fp) {
        outErr = "Failed to open SD cache file";
        return false;
    }
    // 64 KiB stdio buffer for fast microSD sequential writes
    std::vector<char> ioBuf(64 * 1024);
    std::setvbuf(fp, ioBuf.data(), _IOFBF, ioBuf.size());

    FileWriteCtx wctx{fp, 0, false};
    ProgressCtx pctx{this, &m_stop, &m_cancel, &m_mutex, &m_snap, &m_revision, expectedSize, 0};

    CURL* curl = curl_easy_init();
    if (!curl) {
        std::fclose(fp);
        fs::remove(dstPath, ec);
        outErr = "Network init failed";
        return false;
    }

    const std::string ua = "ChrysalisNX/" + currentVersion();
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERAGENT, ua.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeToFile);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &wctx);
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 3L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 12L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 25L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 600L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &pctx);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, xferProgressCb);

    auto resetFile = [&]() {
        if (wctx.file) {
            std::rewind(wctx.file);
            wctx.written = 0;
            wctx.writeError = false;
        }
    };

    CURLcode res = switchu::tls::perform(
        curl, url, switchu::tls::kHomeCerts, resetFile,
        [this]() { return m_stop.load(std::memory_order_relaxed) || m_cancel.load(std::memory_order_relaxed); });
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(curl);

    const bool flushOk = (std::fflush(fp) == 0);
    const bool closeOk = (std::fclose(fp) == 0);

    if (m_cancel.load() || m_stop.load()) {
        fs::remove(dstPath, ec);
        outErr = "Download cancelled";
        return false;
    }
    if (res != CURLE_OK || code < 200 || code >= 300 || wctx.writeError || !flushOk || !closeOk) {
        fs::remove(dstPath, ec);
        if (wctx.writeError || !flushOk || !closeOk) outErr = "SD card write failed";
        else if (res != CURLE_OK) outErr = std::string("Download failed (") + std::to_string(static_cast<int>(res)) + ")";
        else outErr = "Download HTTP " + std::to_string(code);
        return false;
    }
    if (wctx.written < 1024 * 1024) {
        fs::remove(dstPath, ec);
        outErr = "Downloaded file too small";
        return false;
    }
    if (expectedSize > 0 && wctx.written != expectedSize) {
        fs::remove(dstPath, ec);
        outErr = "Incomplete download (size mismatch)";
        return false;
    }
    return true;
}

bool UpdaterService::extractAndInstallZip(const std::string& zipPath, std::string& outErr) {
    outErr.clear();
    unzFile uf = unzOpen64(zipPath.c_str());
    if (!uf) {
        outErr = "Invalid release ZIP archive";
        return false;
    }

    const bool qlaunchActive = isQLaunchInstalledOnSd();

    // Pass 1: Strict path safety + payload verification before touching a single SD file!
    bool hasMainNso = false;
    bool hasNro = false;
    int totalToExtract = 0;

    if (unzGoToFirstFile(uf) != UNZ_OK) {
        unzClose(uf);
        outErr = "Empty ZIP archive";
        return false;
    }

    do {
        unz_file_info64 fi{};
        char nameBuf[512]{};
        if (unzGetCurrentFileInfo64(uf, &fi, nameBuf, sizeof(nameBuf) - 1, nullptr, 0, nullptr, 0) != UNZ_OK) {
            unzClose(uf);
            outErr = "Corrupt ZIP directory entry";
            return false;
        }
        const std::string rel = normalizeZipEntryPath(nameBuf);
        if (rel.empty() || rel.back() == '/') continue;
        if (!isSafeZipPath(rel)) {
            unzClose(uf);
            outErr = "Unsafe path inside ZIP";
            return false;
        }
        if (rel == "switch/ChrysalisNX/bin/menu/main" && fi.uncompressed_size > 100000) {
            hasMainNso = true;
        }
        if (rel == "switch/ChrysalisNX/ChrysalisNX.nro" && fi.uncompressed_size > 100000) {
            hasNro = true;
        }
        if (isAllowedInstallPath(rel, qlaunchActive)) {
            ++totalToExtract;
        }
    } while (unzGoToNextFile(uf) == UNZ_OK);

    if (!hasMainNso || !hasNro || totalToExtract == 0) {
        unzClose(uf);
        outErr = "Release ZIP missing Chrysalis binaries";
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_snap.state = UpdateState::Installing;
        m_snap.extractDone = 0;
        m_snap.extractTotal = totalToExtract;
        m_snap.revision = m_revision.fetch_add(1) + 1;
    }

    // Pass 2: Stage ALL files to .upd.tmp and verify EVERY CRC32 BEFORE touching any live file!
    struct StagedFile {
        std::string rel;
        std::string tmpPath;
        std::string dstPath;
        std::string bakPath;
        bool hadOriginal = false;
        bool backedUp = false;
        bool promoted = false;
    };
    std::vector<StagedFile> staged;
    staged.reserve(static_cast<size_t>(totalToExtract));

    std::vector<uint8_t> buf(64 * 1024);
    int doneCount = 0;
    bool stageOk = true;

    if (unzGoToFirstFile(uf) != UNZ_OK) {
        unzClose(uf);
        outErr = "Failed to rewind ZIP";
        return false;
    }

    do {
        if (m_stop.load() || m_cancel.load()) {
            stageOk = false;
            outErr = "Update cancelled";
            break;
        }
        unz_file_info64 fi{};
        char nameBuf[512]{};
        if (unzGetCurrentFileInfo64(uf, &fi, nameBuf, sizeof(nameBuf) - 1, nullptr, 0, nullptr, 0) != UNZ_OK) {
            stageOk = false;
            outErr = "ZIP entry read error";
            break;
        }
        const std::string rel = normalizeZipEntryPath(nameBuf);
        if (rel.empty() || rel.back() == '/') continue;
        if (!isAllowedInstallPath(rel, qlaunchActive)) continue;

        // P1 FIX: In standalone NRO mode, always stage the running NRO to ChrysalisNX.nro.new
        // so romfs stays valid while running and main.cpp atomically promotes it after romfsExit()!
        std::string dstPath = "sdmc:/" + rel;
        if (!DaemonBridge::isQLaunchBuild() && rel == "switch/ChrysalisNX/ChrysalisNX.nro") {
            dstPath = kStagedNroPath;
        }
        const std::string tmpPath = dstPath + ".upd.tmp";
        const std::string bakPath = dstPath + ".upd.bak";
        std::error_code ec;
        fs::create_directories(fs::path(dstPath).parent_path(), ec);
        fs::remove(tmpPath, ec);

        if (unzOpenCurrentFile(uf) != UNZ_OK) {
            stageOk = false;
            outErr = "Failed to open ZIP entry";
            break;
        }

        FILE* out = std::fopen(tmpPath.c_str(), "wb");
        if (!out) {
            unzCloseCurrentFile(uf);
            stageOk = false;
            outErr = "Failed to create temp file on SD";
            break;
        }

        bool fileOk = true;
        while (true) {
            if (m_stop.load() || m_cancel.load()) {
                fileOk = false;
                outErr = "Update cancelled";
                break;
            }
            const int n = unzReadCurrentFile(uf, buf.data(), static_cast<unsigned>(buf.size()));
            if (n < 0) {
                fileOk = false;
                outErr = "ZIP decompression error";
                break;
            }
            if (n == 0) break;
            if (std::fwrite(buf.data(), 1, static_cast<size_t>(n), out) != static_cast<size_t>(n)) {
                fileOk = false;
                outErr = "SD card write failed during install";
                break;
            }
        }
        const bool flushOk = (std::fflush(out) == 0);
        const bool closeOk = (std::fclose(out) == 0);
        const int crcRes = unzCloseCurrentFile(uf);

        if (!fileOk || !flushOk || !closeOk || crcRes != UNZ_OK) {
            fs::remove(tmpPath, ec);
            stageOk = false;
            if (outErr.empty()) outErr = (crcRes != UNZ_OK) ? "ZIP CRC32 mismatch" : "SD write failed";
            break;
        }

        staged.push_back(StagedFile{rel, tmpPath, dstPath, bakPath, false, false, false});
        ++doneCount;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_snap.extractDone = doneCount;
            m_snap.revision = m_revision.fetch_add(1) + 1;
        }
    } while (unzGoToNextFile(uf) == UNZ_OK);

    unzClose(uf);

    // If any file failed staging or CRC32, clean up ALL temp files; ZERO live files were modified!
    if (!stageOk || static_cast<int>(staged.size()) != totalToExtract) {
        std::error_code ec;
        for (const auto& sf : staged) {
            fs::remove(sf.tmpPath, ec);
            ec.clear();
        }
        if (outErr.empty()) outErr = "Incomplete update extraction";
        return false;
    }

    // Pass 3: Atomic .upd.bak backup + promote with FULL automatic rollback on any failure!
    bool allPromoted = true;
    for (auto& sf : staged) {
        std::error_code ec;
        sf.hadOriginal = fs::is_regular_file(sf.dstPath, ec) && !ec;
        ec.clear();
        if (sf.hadOriginal) {
            fs::remove(sf.bakPath, ec);
            ec.clear();
            fs::rename(sf.dstPath, sf.bakPath, ec);
            if (ec) {
                allPromoted = false;
                outErr = "Failed to back up " + fs::path(sf.dstPath).filename().string();
                break;
            }
            sf.backedUp = true;
        }

        fs::rename(sf.tmpPath, sf.dstPath, ec);
        if (ec) {
            allPromoted = false;
            outErr = "Failed to install " + fs::path(sf.dstPath).filename().string();
            break;
        }
        sf.promoted = true;
    }

    if (!allPromoted) {
        // Automatic rollback: restore every backed-up file and clean up partial staging!
        for (auto it = staged.rbegin(); it != staged.rend(); ++it) {
            std::error_code ec;
            fs::remove(it->tmpPath, ec);
            ec.clear();
            if (it->promoted) {
                fs::remove(it->dstPath, ec);
                ec.clear();
            }
            if (it->backedUp) {
                fs::rename(it->bakPath, it->dstPath, ec);
                ec.clear();
            }
        }
        switchu::commitSdCard("chrysalis_ota_rollback");
        outErr += " (rolled back safely)";
        return false;
    }

    // Commit live promoted files FIRST while .upd.bak backups still exist, then remove backups
    switchu::commitSdCard("chrysalis_ota_update");
    for (const auto& sf : staged) {
        if (sf.backedUp) {
            std::error_code ec;
            fs::remove(sf.bakPath, ec);
        }
    }
    switchu::commitSdCard("chrysalis_ota_cleanup");
    return true;
}

void UpdaterService::runCheck(bool manual) {
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_snap.state = UpdateState::Checking;
        m_snap.errorText.clear();
        m_snap.lastCheckManual = manual;
        m_snap.revision = m_revision.fetch_add(1) + 1;
    }

    std::string body, err;
    long code = 0;
    if (!httpGetJson(kRepoApiLatest, body, code, err)) {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_snap.state = manual ? UpdateState::Error : UpdateState::Idle;
        m_snap.errorText = err;
        m_snap.lastCheckManual = manual;
        m_snap.revision = m_revision.fetch_add(1) + 1;
        return;
    }

    try {
        auto j = nlohmann::json::parse(body);
        const std::string tag = parseStr(j, "tag_name");
        const std::string name = parseStr(j, "name");
        const std::string notes = summarizeReleaseNotes(parseStr(j, "body"));

        std::string assetName, assetApiUrl, assetBrowserUrl;
        uint64_t assetSize = 0;
        if (j.contains("assets") && j["assets"].is_array()) {
            for (const auto& a : j["assets"]) {
                const std::string an = parseStr(a, "name");
                if (an.size() >= 4 && an.compare(an.size() - 4, 4, ".zip") == 0) {
                    assetName = an;
                    assetApiUrl = parseStr(a, "url");
                    assetBrowserUrl = parseStr(a, "browser_download_url");
                    if (a.contains("size") && a["size"].is_number_unsigned()) {
                        assetSize = a["size"].get<uint64_t>();
                    } else if (a.contains("size") && a["size"].is_number_integer()) {
                        const int64_t s = a["size"].get<int64_t>();
                        if (s > 0) assetSize = static_cast<uint64_t>(s);
                    }
                    break;
                }
            }
        }

        const std::string latestClean = stripLeadingV(tag);
        const bool newer = !latestClean.empty() && (compareVersions(latestClean, currentVersion()) > 0);

        std::lock_guard<std::mutex> lk(m_mutex);
        m_snap.currentVersion = currentVersion();
        m_snap.latestVersion = latestClean.empty() ? currentVersion() : latestClean;
        m_snap.releaseTitle = name.empty() ? ("Chrysalis-NX v" + m_snap.latestVersion) : name;
        m_snap.releaseNotes = notes;
        m_snap.assetName = assetName;
        m_snap.assetApiUrl = assetApiUrl;
        m_snap.assetBrowserUrl = assetBrowserUrl;
        m_snap.assetSize = assetSize;
        m_snap.totalBytes = assetSize;
        m_snap.hasCheckedOnce = true;
        m_snap.lastCheckManual = manual;
        m_snap.errorText.clear();
        m_snap.updateAvailable = newer && (!assetApiUrl.empty() || !assetBrowserUrl.empty());
        m_snap.state = m_snap.updateAvailable ? UpdateState::UpdateAvailable : UpdateState::UpToDate;
        m_snap.revision = m_revision.fetch_add(1) + 1;
    } catch (...) {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_snap.state = manual ? UpdateState::Error : UpdateState::Idle;
        m_snap.errorText = "Failed to parse GitHub release";
        m_snap.lastCheckManual = manual;
        m_snap.revision = m_revision.fetch_add(1) + 1;
    }
}

void UpdaterService::runDownloadAndInstall() {
    std::string apiUrl, browserUrl;
    uint64_t expectedSize = 0;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        apiUrl = m_snap.assetApiUrl;
        browserUrl = m_snap.assetBrowserUrl;
        expectedSize = m_snap.assetSize;
        m_snap.state = UpdateState::Downloading;
        m_snap.downloadedBytes = 0;
        m_snap.totalBytes = expectedSize;
        m_snap.extractDone = 0;
        m_snap.extractTotal = 0;
        m_snap.errorText.clear();
        m_snap.revision = m_revision.fetch_add(1) + 1;
    }

    // Verify microSD free space (need >= 3x ZIP + 32 MiB headroom)
    struct statvfs st{};
    if (statvfs("sdmc:/", &st) == 0) {
        const uint64_t freeBytes = static_cast<uint64_t>(st.f_bavail) * static_cast<uint64_t>(st.f_frsize);
        const uint64_t needed = (expectedSize > 0 ? expectedSize * 3ULL : (64ULL * 1024ULL * 1024ULL))
                              + (32ULL * 1024ULL * 1024ULL);
        if (freeBytes < needed) {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_snap.state = UpdateState::Error;
            m_snap.errorText = "Not enough microSD free space";
            m_snap.revision = m_revision.fetch_add(1) + 1;
            return;
        }
    }

    // 2-hop verified TLS download (resolves redirect first so each host picks its own CA cleanly!)
    std::string finalUrl, err;
    bool resolved = false;
    if (!apiUrl.empty()) {
        resolved = resolveRedirect(apiUrl, "Accept: application/octet-stream", finalUrl, err);
    }
    if (!resolved && !browserUrl.empty() && !m_cancel.load() && !m_stop.load()) {
        resolved = resolveRedirect(browserUrl, nullptr, finalUrl, err);
    }
    if (!resolved) {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_snap.state = m_cancel.load() ? (m_snap.updateAvailable ? UpdateState::UpdateAvailable : UpdateState::UpToDate)
                                       : UpdateState::Error;
        m_snap.errorText = m_cancel.load() ? "" : (err.empty() ? "Could not reach GitHub" : err);
        m_snap.revision = m_revision.fetch_add(1) + 1;
        return;
    }

    if (!downloadFile(finalUrl, kZipPartPath, expectedSize, err)) {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (m_cancel.load()) {
            m_snap.state = m_snap.updateAvailable ? UpdateState::UpdateAvailable : UpdateState::UpToDate;
            m_snap.errorText.clear();
        } else {
            m_snap.state = UpdateState::Error;
            m_snap.errorText = err.empty() ? "Download failed" : err;
        }
        m_snap.revision = m_revision.fetch_add(1) + 1;
        return;
    }

    std::error_code ec;
    fs::remove(kZipFinalPath, ec);
    ec.clear();
    fs::rename(kZipPartPath, kZipFinalPath, ec);
    if (ec) {
        fs::remove(kZipPartPath, ec);
        std::lock_guard<std::mutex> lk(m_mutex);
        m_snap.state = UpdateState::Error;
        m_snap.errorText = "Failed to stage update ZIP";
        m_snap.revision = m_revision.fetch_add(1) + 1;
        return;
    }

    const bool installed = extractAndInstallZip(kZipFinalPath, err);
    fs::remove(kZipFinalPath, ec);

    std::lock_guard<std::mutex> lk(m_mutex);
    if (installed) {
        m_snap.state = UpdateState::ReadyToReboot;
        m_snap.errorText.clear();
    } else {
        m_snap.state = UpdateState::Error;
        m_snap.errorText = err.empty() ? "Install failed" : err;
    }
    m_snap.revision = m_revision.fetch_add(1) + 1;
}

void UpdaterService::workerLoop() {
    moveToWorkerCores();

    int bootRetries = 0;
    std::chrono::steady_clock::time_point nextBootCheck{};
    bool pendingBootCheck = false;

    if (m_autoCheckOnBoot) {
        // Wait 3.5s after launch so Wi-Fi settles on cold boot without burning an offline attempt
        nextBootCheck = std::chrono::steady_clock::now() + std::chrono::milliseconds(3500);
    }

    while (!m_stop.load()) {
        if (m_wantInstall.exchange(false)) {
            nextBootCheck = {};
            pendingBootCheck = false;
            runDownloadAndInstall();
            continue;
        }

        const bool explicitCheck = m_wantCheck.exchange(false);
        if (explicitCheck || pendingBootCheck) {
            const bool manual = explicitCheck ? m_wantManual.load() : false;
            pendingBootCheck = false;
            if (explicitCheck) {
                nextBootCheck = {};
                bootRetries = 0;
            }
            runCheck(manual);

            if (!manual) {
                bool ok = false;
                {
                    std::lock_guard<std::mutex> lk(m_mutex);
                    ok = m_snap.hasCheckedOnce;
                }
                if (!ok && !m_stop.load() && bootRetries < 3) {
                    ++bootRetries;
                    const int delaySec = (bootRetries == 1) ? 6 : (bootRetries == 2 ? 12 : 20);
                    nextBootCheck = std::chrono::steady_clock::now() + std::chrono::seconds(delaySec);
                } else {
                    nextBootCheck = {};
                }
            }
            continue;
        }

        std::unique_lock<std::mutex> lk(m_mutex);
        auto wakePred = [this]() {
            return m_stop.load() || m_wantCheck.load() || m_wantInstall.load();
        };
        if (nextBootCheck != std::chrono::steady_clock::time_point{}) {
            if (!m_cv.wait_until(lk, nextBootCheck, wakePred)) {
                nextBootCheck = {};
                pendingBootCheck = true;
            }
        } else {
            m_cv.wait(lk, wakePred);
        }
    }
}

} // namespace chrysalis
