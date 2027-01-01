#include "services/UpdaterService.hpp"
#include "core/ClockWrap.hpp"
#include "core/Config.hpp"
#include "core/DisplayFit.hpp"
#include "core/WorkerAffinity.hpp"
#include "discord_stack/core/BackgroundThread.hpp"
#include "services/DaemonBridge.hpp"
#include "switchu/sd_commit.hpp"
#include "switchu/tls_roots.hpp"

#include <curl/curl.h>
#include <minizip/unzip.h>
#include <nlohmann/json.hpp>
#include <switch.h>
#include <sys/statvfs.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <unordered_set>
#include <vector>

namespace fs = std::filesystem;

namespace chrysalis {

namespace {

#ifndef CHRYSALIS_VERSION
#define CHRYSALIS_VERSION "1.1.0"
#endif

constexpr const char* kZipPartPath       = "sdmc:/switch/ChrysalisNX/cache/update.zip.part";
constexpr const char* kZipFinalPath      = "sdmc:/switch/ChrysalisNX/cache/update.zip";
constexpr const char* kCheckCachePath    = "sdmc:/switch/ChrysalisNX/cache/updater_check.json";
constexpr uint64_t    kAutoCheckTtlSec   = 6ULL * 3600ULL; // 6-hour auto-check disk cache (M-03)
constexpr int         kShutdownBudgetMs  = 300;

struct SemVer {
    int major = 0;
    int minor = 0;
    int patch = 0;
};

std::string toLowerAscii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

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

bool startsWithCI(const std::string& s, const char* prefix) {
    const size_t n = std::strlen(prefix);
    if (s.size() < n) return false;
    for (size_t i = 0; i < n; ++i) {
        if (std::tolower(static_cast<unsigned char>(s[i])) !=
            std::tolower(static_cast<unsigned char>(prefix[i]))) {
            return false;
        }
    }
    return true;
}

bool endsWithCI(const std::string& s, const char* suffix) {
    const size_t n = std::strlen(suffix);
    if (s.size() < n) return false;
    for (size_t i = 0; i < n; ++i) {
        if (std::tolower(static_cast<unsigned char>(s[s.size() - n + i])) !=
            std::tolower(static_cast<unsigned char>(suffix[i]))) {
            return false;
        }
    }
    return true;
}

bool isHttpsUrl(const std::string& url) {
    return startsWithCI(url, "https://");
}

bool isNetworkConnected() {
    const bool already = serviceIsActive(nifmGetServiceSession_GeneralService());
    bool openedHere = false;
    if (!already) {
        if (R_FAILED(nifmInitialize(NifmServiceType_User))) return true; // Fail open if nifm busy
        openedHere = true;
    }
    NifmInternetConnectionType type{};
    u32 strength = 0;
    NifmInternetConnectionStatus status = NifmInternetConnectionStatus_ConnectingUnknown1;
    const Result rc = nifmGetInternetConnectionStatus(&type, &strength, &status);
    if (openedHere) nifmExit();
    if (R_FAILED(rc)) return false;
    return status == NifmInternetConnectionStatus_Connected;
}

bool writeTextAtomicSafe(const std::string& path, const std::string& content, const char* commitReason) {
    std::error_code ec;
    fs::create_directories(fs::path(path).parent_path(), ec);
    const std::string tmpPath = path + ".tmp";
    const std::string bakPath = path + ".bak";
    FILE* f = std::fopen(tmpPath.c_str(), "wb");
    if (!f) return false;
    const bool writeOk = content.empty() || (std::fwrite(content.data(), 1, content.size(), f) == content.size());
    const bool flushOk = (std::fflush(f) == 0);
    const bool closeOk = (std::fclose(f) == 0);
    if (!writeOk || !flushOk || !closeOk) {
        fs::remove(tmpPath, ec);
        return false;
    }

    ec.clear();
    const bool hadExisting = fs::is_regular_file(path, ec) && !ec;
    if (hadExisting) {
        ec.clear();
        fs::remove(bakPath, ec);
        ec.clear();
        fs::rename(path, bakPath, ec);
        if (ec) {
            std::error_code rmEc;
            fs::remove(tmpPath, rmEc);
            return false;
        }
    }

    ec.clear();
    fs::rename(tmpPath, path, ec);
    if (ec) {
        std::error_code rmEc;
        fs::remove(tmpPath, rmEc);
        if (hadExisting) {
            std::error_code rbEc;
            fs::rename(bakPath, path, rbEc);
        }
        return false;
    }

    if (commitReason != nullptr) {
        if (!switchu::commitSdCard(commitReason)) {
            std::error_code rbEc;
            fs::remove(path, rbEc);
            if (hadExisting) {
                rbEc.clear();
                fs::rename(bakPath, path, rbEc);
            }
            switchu::commitSdCard("updater_cache_rollback");
            return false;
        }
    }
    if (hadExisting) {
        ec.clear();
        fs::remove(bakPath, ec);
    }
    return true;
}

bool readFileText(const std::string& path, std::string& out, size_t maxBytes) {
    out.clear();
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    char buf[4096];
    while (true) {
        const size_t n = std::fread(buf, 1, sizeof(buf), f);
        if (n > 0) {
            if (out.size() + n > maxBytes) {
                std::fclose(f);
                out.clear();
                return false;
            }
            out.append(buf, n);
        }
        if (n < sizeof(buf)) {
            const bool err = (std::ferror(f) != 0);
            std::fclose(f);
            return !err;
        }
    }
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

std::string parseSha256Hex64(const std::string& raw) {
    std::string s = toLowerAscii(raw);
    if (s.rfind("sha256:", 0) == 0) s.erase(0, 7);
    if (s.size() != 64) return {};
    for (char c : s) {
        const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        if (!hex) return {};
    }
    return s;
}

bool verifyFileSha256(const std::string& path, const std::string& expectedHexLower) {
    if (expectedHexLower.size() != 64) return true;
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;

    Sha256Context ctx{};
    sha256ContextCreate(&ctx);
    std::vector<uint8_t> buf(64 * 1024);
    bool readErr = false;
    while (true) {
        const size_t n = std::fread(buf.data(), 1, buf.size(), f);
        if (n > 0) sha256ContextUpdate(&ctx, buf.data(), n);
        if (n < buf.size()) {
            if (std::ferror(f)) readErr = true;
            break;
        }
    }
    std::fclose(f);
    if (readErr) return false;

    uint8_t digest[SHA256_HASH_SIZE]{};
    sha256ContextGetHash(&ctx, digest);
    static constexpr char kHex[] = "0123456789abcdef";
    std::string actual;
    actual.reserve(64);
    for (size_t i = 0; i < SHA256_HASH_SIZE; ++i) {
        actual.push_back(kHex[(digest[i] >> 4) & 0xF]);
        actual.push_back(kHex[digest[i] & 0xF]);
    }
    return actual == expectedHexLower;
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
        p->snap->revision = p->rev->fetch_add(1, std::memory_order_release) + 1;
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
    for (unsigned char c : p) {
        if (c < 0x20) return false;
    }
    return true;
}

// Strict case-insensitive ALLOWLIST of exact Chrysalis-NX release payload paths (C-04, H-19, M-05).
// Guarantees user configs/credentials (config.json, spotify.json, yt_auth.json, yt_cookie.txt,
// browser.json, discord.json, discord_lists.json, backups/prev_qlaunch_exefs.nsp, music/, themes/,
// sounds/, cache/, wallpapers/, custom_art/) can NEVER be overwritten regardless of FAT32 casing.
bool isAllowedInstallPath(const std::string& p, bool allowQLaunchOverwrite) {
    const std::string low = toLowerAscii(p);

    // C-04: Standalone NRO builds MUST NEVER overwrite atmosphere/contents/0100000000001000/exefs.nsp
    // (prevents clobbering third-party QLaunch menus like SwitchU/CardsNX/uLaunch with zero backup).
    if (low == "atmosphere/contents/0100000000001000/exefs.nsp") {
        return allowQLaunchOverwrite;
    }

    if (low == "switch/chrysalismanager/chrysalismanager.nro") {
        return true;
    }

    if (startsWithCI(low, "switch/chrysalisnx/")) {
        const std::string rel = low.substr(std::strlen("switch/chrysalisnx/"));
        if (rel.empty()) return false;
        if (rel == "chrysalisnx.nro") return true;
        if (rel == "license") return true;
        if (rel == "third_party_notices.md") return true;
        // H-19: Explicitly allow ChrysalisManager's daemon backup binary (never prev_qlaunch_exefs.nsp).
        if (rel == "backups/chrysalis_exefs.nsp") return true;
        if (startsWithCI(rel, "bin/")) return true;
        if (startsWithCI(rel, "assets/")) return true;
    }
    return false;
}

bool verifyExtractedBinaryMagic(const std::string& relPath, const std::string& diskPath, std::string& outErr) {
    const std::string low = toLowerAscii(relPath);
    const bool checkPfs0 = endsWithCI(low, "exefs.nsp");
    const bool checkNso0 = (low == "switch/chrysalisnx/bin/menu/main" ||
                            endsWithCI(low, "/main"));
    const bool checkMeta = endsWithCI(low, ".npdm");
    const bool checkNro0 = endsWithCI(low, ".nro");
    if (!checkPfs0 && !checkNso0 && !checkMeta && !checkNro0) return true;

    FILE* f = std::fopen(diskPath.c_str(), "rb");
    if (!f) {
        outErr = "Не прошёл проверку файл: " + fs::path(relPath).filename().string();
        return false;
    }
    uint8_t hdr[0x20]{};
    const size_t got = std::fread(hdr, 1, sizeof(hdr), f);
    std::fclose(f);

    if (checkPfs0) {
        if (got < 4 || std::memcmp(hdr, "PFS0", 4) != 0) {
            outErr = "Повреждён exefs.nsp (нет сигнатуры PFS0)";
            return false;
        }
    } else if (checkNso0) {
        if (got < 4 || std::memcmp(hdr, "NSO0", 4) != 0) {
            outErr = "Повреждён NSO (нет сигнатуры NSO0)";
            return false;
        }
    } else if (checkMeta) {
        if (got < 4 || std::memcmp(hdr, "META", 4) != 0) {
            outErr = "Повреждён main.npdm (нет сигнатуры META)";
            return false;
        }
    } else if (checkNro0) {
        if (got < 0x14 || std::memcmp(hdr + 0x10, "NRO0", 4) != 0) {
            outErr = "Повреждён NRO (нет сигнатуры NRO0)";
            return false;
        }
    }
    return true;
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
    m_state = std::make_shared<State>();
    {
        std::lock_guard<std::mutex> lk(m_state->mutex);
        m_state->snap = UpdateSnapshot{};
        m_state->snap.currentVersion = currentVersion();
        m_state->autoCheckOnBoot = autoCheckOnBoot;
        m_state->snap.revision = m_state->revision.fetch_add(1, std::memory_order_release) + 1;
    }
    auto st = m_state;
    m_worker = std::thread([st]() {
        while (!st->stop.load(std::memory_order_acquire)) {
            try {
                workerLoop(st);
                break;
            } catch (...) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        }
        st->done.store(true, std::memory_order_release);
    });
}

void UpdaterService::requestStop() {
    auto st = m_state;
    if (!st) return;
    // Lock CV mutex around stop/cancel flag writes to eliminate lost wakeups (C-05).
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        st->stop.store(true, std::memory_order_release);
        st->cancel.store(true, std::memory_order_release);
    }
    st->cv.notify_all();
}

void UpdaterService::shutdown() {
    auto st = m_state;
    requestStop();
    if (!m_worker.joinable()) return;

    // Never abandon while Pass 3 SD promotion/commit is active!
    if (st && st->inCriticalSdCommit.load(std::memory_order_acquire)) {
        m_worker.join();
        return;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kShutdownBudgetMs);
    while (st && !st->done.load(std::memory_order_acquire)) {
        if (st->inCriticalSdCommit.load(std::memory_order_acquire)) {
            m_worker.join();
            return;
        }
        if (std::chrono::steady_clock::now() >= deadline) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    if (!st || st->done.load(std::memory_order_acquire) ||
        st->inCriticalSdCommit.load(std::memory_order_acquire)) {
        m_worker.join();
    } else {
        // Stuck in libcurl synchronous DNS; worker holds its own shared_ptr<State> so abandoning is UAF-free (C-05).
        chrysalis::display::setLingeringNetworkThreads(true);
        abandonThread(m_worker);
    }
}

void UpdaterService::checkNow(bool manual) {
    auto st = m_state;
    if (!st) return;
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        if (st->snap.state == UpdateState::Checking ||
            st->snap.state == UpdateState::Downloading ||
            st->snap.state == UpdateState::Installing) {
            return;
        }
        st->wantManual.store(manual, std::memory_order_release);
        st->wantCheck.store(true, std::memory_order_release);
    }
    st->cv.notify_one();
}

void UpdaterService::startInstall() {
    auto st = m_state;
    if (!st) return;
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        if (st->snap.state == UpdateState::Downloading ||
            st->snap.state == UpdateState::Installing ||
            st->snap.state == UpdateState::Checking) {
            return;
        }
        if (st->snap.assetApiUrl.empty() && st->snap.assetBrowserUrl.empty()) {
            return;
        }
        st->cancel.store(false, std::memory_order_release);
        st->wantInstall.store(true, std::memory_order_release);
    }
    st->cv.notify_one();
}

void UpdaterService::cancelDownload() {
    auto st = m_state;
    if (!st) return;
    std::lock_guard<std::mutex> lk(st->mutex);
    st->cancel.store(true, std::memory_order_release);
}

UpdateSnapshot UpdaterService::snapshot() const {
    auto st = m_state;
    if (!st) return {};
    std::lock_guard<std::mutex> lk(st->mutex);
    return st->snap;
}

bool UpdaterService::isBusy() const {
    auto st = m_state;
    if (!st) return false;
    std::lock_guard<std::mutex> lk(st->mutex);
    return st->snap.state == UpdateState::Checking ||
           st->snap.state == UpdateState::Downloading ||
           st->snap.state == UpdateState::Installing;
}

bool UpdaterService::isInstalling() const {
    auto st = m_state;
    if (!st) return false;
    std::lock_guard<std::mutex> lk(st->mutex);
    return st->snap.state == UpdateState::Installing;
}

bool UpdaterService::hasUpdateAvailable() const {
    auto st = m_state;
    if (!st) return false;
    std::lock_guard<std::mutex> lk(st->mutex);
    return st->snap.updateAvailable && st->snap.state == UpdateState::UpdateAvailable;
}

bool UpdaterService::isReadyToReboot() const {
    auto st = m_state;
    if (!st) return false;
    std::lock_guard<std::mutex> lk(st->mutex);
    return st->snap.state == UpdateState::ReadyToReboot;
}

bool UpdaterService::httpGetJson(const std::shared_ptr<State>& st, void* curlHandle,
                                 const std::string& url, std::string& outBody,
                                 long& outCode, std::string& outErr) {
    outBody.clear();
    outCode = 0;
    outErr.clear();
    if (st->stop.load(std::memory_order_acquire)) return false;
    if (!isHttpsUrl(url)) {
        outErr = "Адрес без HTTPS отклонён";
        return false;
    }

    CURL* curl = static_cast<CURL*>(curlHandle);
    bool ownedHere = false;
    if (!curl) {
        curl = curl_easy_init();
        if (!curl) {
            outErr = "Ошибка запуска сети";
            return false;
        }
        ownedHere = true;
    } else {
        curl_easy_reset(curl);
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
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS, CURLPROTO_HTTPS);
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, CURLPROTO_HTTPS);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 3L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &st->stop);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
        +[](void* p, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
            return (p && static_cast<const std::atomic<bool>*>(p)->load(std::memory_order_relaxed)) ? 1 : 0;
        });

    CURLcode res = switchu::tls::perform(
        curl, url, switchu::tls::kHomeCerts, [&]() { outBody.clear(); },
        [&st]() { return st->stop.load(std::memory_order_relaxed); });
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &outCode);
    curl_slist_free_all(hdrs);
    if (ownedHere) curl_easy_cleanup(curl);

    if (res != CURLE_OK) {
        outErr = (res == CURLE_COULDNT_RESOLVE_HOST || res == CURLE_COULDNT_CONNECT)
               ? "Нет подключения к интернету"
               : std::string("Ошибка сети (") + std::to_string(static_cast<int>(res)) + ")";
        return false;
    }
    if (outCode == 403 || outCode == 429) {
        outErr = "Лимит запросов GitHub. Повторите позже";
        return false;
    }
    if (outCode < 200 || outCode >= 300) {
        outErr = "GitHub HTTP " + std::to_string(outCode);
        return false;
    }
    return true;
}

bool UpdaterService::resolveRedirect(const std::shared_ptr<State>& st, void* curlHandle,
                                     const std::string& url, const char* acceptHdr,
                                     std::string& outFinalUrl, std::string& outErr) {
    outFinalUrl.clear();
    outErr.clear();
    if (st->stop.load(std::memory_order_acquire) || st->cancel.load(std::memory_order_acquire)) return false;
    if (!isHttpsUrl(url)) {
        outErr = "Адрес без HTTPS отклонён";
        return false;
    }

    CURL* curl = static_cast<CURL*>(curlHandle);
    bool ownedHere = false;
    if (!curl) {
        curl = curl_easy_init();
        if (!curl) {
            outErr = "Ошибка запуска сети";
            return false;
        }
        ownedHere = true;
    } else {
        curl_easy_reset(curl);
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
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS, CURLPROTO_HTTPS);
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, CURLPROTO_HTTPS);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, st.get());
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
        +[](void* p, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
            auto* s = static_cast<const State*>(p);
            return (s && (s->stop.load(std::memory_order_relaxed) ||
                          s->cancel.load(std::memory_order_relaxed))) ? 1 : 0;
        });

    CURLcode res = switchu::tls::perform(
        curl, url, switchu::tls::kHomeCerts, nullptr,
        [&st]() { return st->stop.load(std::memory_order_relaxed) || st->cancel.load(std::memory_order_relaxed); });
    long code = 0;
    char* redir = nullptr;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_getinfo(curl, CURLINFO_REDIRECT_URL, &redir);

    if (res == CURLE_OK && redir && redir[0] != '\0' && (code == 301 || code == 302 || code == 307 || code == 308)) {
        if (isHttpsUrl(redir)) {
            outFinalUrl = redir;
        } else {
            outErr = "Перенаправление без HTTPS отклонено";
        }
    } else if (res == CURLE_OK && code >= 200 && code < 300) {
        outFinalUrl = url;
    } else {
        outErr = (res != CURLE_OK)
               ? (std::string("Ошибка перенаправления (") + std::to_string(static_cast<int>(res)) + ")")
               : ("Загрузка: HTTP " + std::to_string(code));
    }

    if (hdrs) curl_slist_free_all(hdrs);
    if (ownedHere) curl_easy_cleanup(curl);
    return !outFinalUrl.empty();
}

bool UpdaterService::downloadFile(const std::shared_ptr<State>& st, void* curlHandle,
                                  const std::string& url, const std::string& dstPath,
                                  uint64_t expectedSize, std::string& outErr) {
    outErr.clear();
    if (st->stop.load(std::memory_order_acquire) || st->cancel.load(std::memory_order_acquire)) return false;
    if (!isHttpsUrl(url)) {
        outErr = "Загрузка без HTTPS запрещена";
        return false;
    }

    std::error_code ec;
    fs::create_directories(fs::path(dstPath).parent_path(), ec);
    fs::remove(dstPath, ec);

    FILE* fp = std::fopen(dstPath.c_str(), "wb");
    if (!fp) {
        outErr = "Не удалось открыть файл кэша на SD";
        return false;
    }
    // 64 KiB stdio buffer for fast microSD sequential writes
    std::vector<char> ioBuf(64 * 1024);
    std::setvbuf(fp, ioBuf.data(), _IOFBF, ioBuf.size());

    FileWriteCtx wctx{fp, 0, false};
    ProgressCtx pctx{&st->stop, &st->cancel, &st->mutex, &st->snap, &st->revision, expectedSize, 0};

    CURL* curl = static_cast<CURL*>(curlHandle);
    bool ownedHere = false;
    if (!curl) {
        curl = curl_easy_init();
        if (!curl) {
            std::fclose(fp);
            fs::remove(dstPath, ec);
            outErr = "Ошибка запуска сети";
            return false;
        }
        ownedHere = true;
    } else {
        curl_easy_reset(curl);
    }

    const std::string ua = "ChrysalisNX/" + currentVersion();
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERAGENT, ua.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeToFile);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &wctx);
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS, CURLPROTO_HTTPS);
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, CURLPROTO_HTTPS);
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
        [&st]() { return st->stop.load(std::memory_order_relaxed) || st->cancel.load(std::memory_order_relaxed); });
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    if (ownedHere) curl_easy_cleanup(curl);

    const bool flushOk = (std::fflush(fp) == 0);
    const bool closeOk = (std::fclose(fp) == 0);

    if (st->cancel.load(std::memory_order_acquire) || st->stop.load(std::memory_order_acquire)) {
        fs::remove(dstPath, ec);
        outErr = "Загрузка отменена";
        return false;
    }
    if (res != CURLE_OK || code < 200 || code >= 300 || wctx.writeError || !flushOk || !closeOk) {
        fs::remove(dstPath, ec);
        if (wctx.writeError || !flushOk || !closeOk) outErr = "Ошибка записи на SD";
        else if (res != CURLE_OK) outErr = std::string("Ошибка загрузки (") + std::to_string(static_cast<int>(res)) + ")";
        else outErr = "Загрузка: HTTP " + std::to_string(code);
        return false;
    }
    if (wctx.written < 1024 * 1024) {
        fs::remove(dstPath, ec);
        outErr = "Загруженный файл слишком мал";
        return false;
    }
    if (expectedSize > 0 && wctx.written != expectedSize) {
        fs::remove(dstPath, ec);
        outErr = "Неполная загрузка (размер не совпадает)";
        return false;
    }
    return true;
}

bool UpdaterService::extractAndInstallZip(const std::shared_ptr<State>& st,
                                          const std::string& zipPath, std::string& outErr) {
    outErr.clear();
    unzFile uf = unzOpen64(zipPath.c_str());
    if (!uf) {
        outErr = "Неверный ZIP выпуска";
        return false;
    }

    // C-04: Only QLaunch builds may overwrite atmosphere/contents/0100000000001000/exefs.nsp.
    const bool allowQLaunchOverwrite = DaemonBridge::isQLaunchBuild();

    // Pass 1: Strict path allowlist, duplicate rejection (L-02), total uncompressed space check (M-05).
    bool hasMainNso = false;
    bool hasMainNpdm = false;
    bool hasExefsNsp = false;
    bool hasNro = false;
    int totalToExtract = 0;
    uint64_t totalUncompressed = 0;
    std::unordered_set<std::string> seenLowerTargets;

    if (unzGoToFirstFile(uf) != UNZ_OK) {
        unzClose(uf);
        outErr = "Архив ZIP пуст";
        return false;
    }

    do {
        unz_file_info64 fi{};
        char nameBuf[512]{};
        if (unzGetCurrentFileInfo64(uf, &fi, nameBuf, sizeof(nameBuf) - 1, nullptr, 0, nullptr, 0) != UNZ_OK) {
            unzClose(uf);
            outErr = "Повреждена запись каталога ZIP";
            return false;
        }
        const std::string rel = normalizeZipEntryPath(nameBuf);
        if (rel.empty() || rel.back() == '/') continue;
        if (!isSafeZipPath(rel)) {
            unzClose(uf);
            outErr = "Небезопасный путь в ZIP";
            return false;
        }
        const std::string relLow = toLowerAscii(rel);
        if (relLow == "switch/chrysalisnx/bin/menu/main" && fi.uncompressed_size > 100000) {
            hasMainNso = true;
        }
        if (relLow == "switch/chrysalisnx/bin/menu/main.npdm" && fi.uncompressed_size >= 64) {
            hasMainNpdm = true;
        }
        if (relLow == "atmosphere/contents/0100000000001000/exefs.nsp" && fi.uncompressed_size > 10000) {
            hasExefsNsp = true;
        }
        if (relLow == "switch/chrysalisnx/chrysalisnx.nro" && fi.uncompressed_size > 100000) {
            hasNro = true;
        }
        if (isAllowedInstallPath(rel, allowQLaunchOverwrite)) {
            std::string dstPath = "sdmc:/" + rel;
            if (!allowQLaunchOverwrite && relLow == "switch/chrysalisnx/chrysalisnx.nro") {
                dstPath = kStagedNroPath;
            }
            // Reject duplicate normalized target paths so Pass 3 .upd.bak rollback cannot corrupt (L-02).
            if (!seenLowerTargets.insert(toLowerAscii(dstPath)).second) {
                unzClose(uf);
                outErr = "Повтор записи в ZIP выпуска";
                return false;
            }
            totalUncompressed += static_cast<uint64_t>(fi.uncompressed_size);
            ++totalToExtract;
        }
    } while (unzGoToNextFile(uf) == UNZ_OK);

    if (!hasMainNso || !hasNro || totalToExtract == 0 ||
        (allowQLaunchOverwrite && (!hasExefsNsp || !hasMainNpdm))) {
        unzClose(uf);
        outErr = "В ZIP нет необходимых файлов Chrysalis";
        return false;
    }

    // Verify microSD has enough free space for all staged uncompressed files + headroom (M-05).
    struct statvfs vfs{};
    if (statvfs("sdmc:/", &vfs) == 0) {
        const uint64_t freeBytes = static_cast<uint64_t>(vfs.f_bavail) * static_cast<uint64_t>(vfs.f_frsize);
        const uint64_t needBytes = totalUncompressed + (16ULL * 1024ULL * 1024ULL);
        if (freeBytes < needBytes) {
            unzClose(uf);
            outErr = "Недостаточно места на microSD для распаковки";
            return false;
        }
    }

    {
        std::lock_guard<std::mutex> lk(st->mutex);
        st->snap.state = UpdateState::Installing;
        st->snap.extractDone = 0;
        st->snap.extractTotal = totalToExtract;
        st->snap.revision = st->revision.fetch_add(1, std::memory_order_release) + 1;
    }

    // Pass 2: Stage ALL files to .upd.tmp and verify EVERY CRC32 + binary magic BEFORE touching any live file!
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
        outErr = "Не удалось вернуться в начало ZIP";
        return false;
    }

    do {
        if (st->stop.load(std::memory_order_acquire) || st->cancel.load(std::memory_order_acquire)) {
            stageOk = false;
            outErr = "Обновление отменено";
            break;
        }
        unz_file_info64 fi{};
        char nameBuf[512]{};
        if (unzGetCurrentFileInfo64(uf, &fi, nameBuf, sizeof(nameBuf) - 1, nullptr, 0, nullptr, 0) != UNZ_OK) {
            stageOk = false;
            outErr = "Ошибка чтения записи ZIP";
            break;
        }
        const std::string rel = normalizeZipEntryPath(nameBuf);
        if (rel.empty() || rel.back() == '/') continue;
        if (!isAllowedInstallPath(rel, allowQLaunchOverwrite)) continue;

        const std::string relLow = toLowerAscii(rel);
        // Standalone NRO mode stages running NRO to ChrysalisNX.nro.new for main.cpp promotion after romfsExit().
        std::string dstPath = "sdmc:/" + rel;
        if (!allowQLaunchOverwrite && relLow == "switch/chrysalisnx/chrysalisnx.nro") {
            dstPath = kStagedNroPath;
        }
        const std::string tmpPath = dstPath + ".upd.tmp";
        const std::string bakPath = dstPath + ".upd.bak";
        std::error_code ec;
        fs::create_directories(fs::path(dstPath).parent_path(), ec);
        fs::remove(tmpPath, ec);

        if (unzOpenCurrentFile(uf) != UNZ_OK) {
            stageOk = false;
            outErr = "Не удалось открыть запись ZIP";
            break;
        }

        FILE* out = std::fopen(tmpPath.c_str(), "wb");
        if (!out) {
            unzCloseCurrentFile(uf);
            stageOk = false;
            outErr = "Не удалось создать временный файл на SD";
            break;
        }

        bool fileOk = true;
        while (true) {
            if (st->stop.load(std::memory_order_acquire) || st->cancel.load(std::memory_order_acquire)) {
                fileOk = false;
                outErr = "Обновление отменено";
                break;
            }
            const int n = unzReadCurrentFile(uf, buf.data(), static_cast<unsigned>(buf.size()));
            if (n < 0) {
                fileOk = false;
                outErr = "Ошибка распаковки ZIP";
                break;
            }
            if (n == 0) break;
            if (std::fwrite(buf.data(), 1, static_cast<size_t>(n), out) != static_cast<size_t>(n)) {
                fileOk = false;
                outErr = "Ошибка записи на SD при установке";
                break;
            }
        }
        const bool flushOk = (std::fflush(out) == 0);
        const bool closeOk = (std::fclose(out) == 0);
        const int crcRes = unzCloseCurrentFile(uf);

        if (!fileOk || !flushOk || !closeOk || crcRes != UNZ_OK) {
            fs::remove(tmpPath, ec);
            stageOk = false;
            if (outErr.empty()) outErr = (crcRes != UNZ_OK) ? "Не совпадает CRC32 в ZIP" : "Ошибка записи на SD";
            break;
        }

        // Verify binary magic headers (PFS0, NSO0, META, NRO0) before touching live files (M-05).
        if (!verifyExtractedBinaryMagic(rel, tmpPath, outErr)) {
            fs::remove(tmpPath, ec);
            stageOk = false;
            break;
        }

        staged.push_back(StagedFile{rel, tmpPath, dstPath, bakPath, false, false, false});
        ++doneCount;
        {
            std::lock_guard<std::mutex> lk(st->mutex);
            st->snap.extractDone = doneCount;
            st->snap.revision = st->revision.fetch_add(1, std::memory_order_release) + 1;
        }
    } while (unzGoToNextFile(uf) == UNZ_OK);

    unzClose(uf);

    // If any file failed staging, CRC32, or magic check, clean up ALL temp files; ZERO live files were modified!
    if (!stageOk || static_cast<int>(staged.size()) != totalToExtract) {
        std::error_code ec;
        for (const auto& sf : staged) {
            fs::remove(sf.tmpPath, ec);
            ec.clear();
        }
        if (outErr.empty()) outErr = "Обновление распаковано не полностью";
        return false;
    }

    // Pass 3: Atomic .upd.bak backup + promote with FULL automatic rollback on any failure (including commit failure!).
    struct CriticalGuard {
        std::atomic<bool>& flag;
        explicit CriticalGuard(std::atomic<bool>& f) : flag(f) { flag.store(true, std::memory_order_release); }
        ~CriticalGuard() { flag.store(false, std::memory_order_release); }
    } critGuard(st->inCriticalSdCommit);

    auto rollbackAll = [&]() {
        for (auto it = staged.rbegin(); it != staged.rend(); ++it) {
            std::error_code rbEc;
            fs::remove(it->tmpPath, rbEc);
            rbEc.clear();
            if (it->promoted) {
                fs::remove(it->dstPath, rbEc);
                rbEc.clear();
            }
            if (it->backedUp) {
                // Retain .upd.bak on disk if rollback rename fails so manual recovery remains possible (H-19).
                fs::rename(it->bakPath, it->dstPath, rbEc);
                rbEc.clear();
            }
        }
        switchu::commitSdCard("chrysalis_ota_rollback");
    };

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
                outErr = "Не удалось создать копию: " + fs::path(sf.dstPath).filename().string();
                break;
            }
            sf.backedUp = true;
        }

        fs::rename(sf.tmpPath, sf.dstPath, ec);
        if (ec) {
            allPromoted = false;
            outErr = "Ошибка установки: " + fs::path(sf.dstPath).filename().string();
            break;
        }
        sf.promoted = true;
    }

    if (!allPromoted) {
        rollbackAll();
        outErr += " (изменения отменены)";
        return false;
    }

    // H-19: Check commitSdCard() BEFORE removing .upd.bak; roll back on SD commit failure!
    if (!switchu::commitSdCard("chrysalis_ota_update")) {
        rollbackAll();
        outErr = "Ошибка записи на SD при обновлении (изменения отменены)";
        return false;
    }

    for (const auto& sf : staged) {
        if (sf.backedUp) {
            std::error_code ec;
            fs::remove(sf.bakPath, ec);
        }
    }
    switchu::commitSdCard("chrysalis_ota_cleanup");
    return true;
}

void UpdaterService::runCheck(const std::shared_ptr<State>& st, void* curlHandle, bool manual) {
    // M-03: On automatic boot checks, serve valid 6-hour disk cache without hitting GitHub API!
    if (!manual) {
        std::string cachedRaw;
        if (readFileText(kCheckCachePath, cachedRaw, 256 * 1024)) {
            try {
                auto cj = nlohmann::json::parse(cachedRaw);
                const uint64_t nowUtc = chrysalis::clock::nowUtcSec();
                const uint64_t checkedUtc = cj.value("checked_utc", uint64_t{0});
                const std::string cachedVer = parseStr(cj, "current_version");
                if (cachedVer == currentVersion() && checkedUtc > 0 && nowUtc >= checkedUtc &&
                    (nowUtc - checkedUtc) < kAutoCheckTtlSec) {
                    const std::string latestClean = stripLeadingV(parseStr(cj, "latest_version"));
                    const std::string title = parseStr(cj, "release_title");
                    const std::string notes = parseStr(cj, "release_notes");
                    const std::string assetName = parseStr(cj, "asset_name");
                    const std::string assetApiUrl = parseStr(cj, "asset_api_url");
                    const std::string assetBrowserUrl = parseStr(cj, "asset_browser_url");
                    const std::string assetSha256 = parseSha256Hex64(parseStr(cj, "asset_sha256"));
                    const uint64_t assetSize = cj.value("asset_size", uint64_t{0});
                    const bool newer = !latestClean.empty() && (compareVersions(latestClean, currentVersion()) > 0);

                    std::lock_guard<std::mutex> lk(st->mutex);
                    st->snap.currentVersion = currentVersion();
                    st->snap.latestVersion = latestClean.empty() ? currentVersion() : latestClean;
                    st->snap.releaseTitle = title.empty() ? ("Chrysalis-NX v" + st->snap.latestVersion) : title;
                    st->snap.releaseNotes = notes;
                    st->snap.assetName = assetName;
                    st->snap.assetApiUrl = assetApiUrl;
                    st->snap.assetBrowserUrl = assetBrowserUrl;
                    st->snap.assetSize = assetSize;
                    st->snap.totalBytes = assetSize;
                    st->assetSha256 = assetSha256;
                    st->snap.hasCheckedOnce = true;
                    st->snap.lastCheckManual = false;
                    st->snap.errorText.clear();
                    st->snap.updateAvailable = newer && (!assetApiUrl.empty() || !assetBrowserUrl.empty());
                    st->snap.state = st->snap.updateAvailable ? UpdateState::UpdateAvailable : UpdateState::UpToDate;
                    st->snap.revision = st->revision.fetch_add(1, std::memory_order_release) + 1;
                    return;
                }
            } catch (...) {}
        }

        // Skip automatic network burst when offline (M-03).
        if (!isNetworkConnected()) {
            std::lock_guard<std::mutex> lk(st->mutex);
            st->snap.state = UpdateState::Idle;
            st->snap.errorText.clear();
            st->snap.lastCheckManual = false;
            st->snap.revision = st->revision.fetch_add(1, std::memory_order_release) + 1;
            return;
        }
    }

    {
        std::lock_guard<std::mutex> lk(st->mutex);
        st->snap.state = UpdateState::Checking;
        st->snap.errorText.clear();
        st->snap.lastCheckManual = manual;
        st->snap.revision = st->revision.fetch_add(1, std::memory_order_release) + 1;
    }

    std::string body, err;
    long code = 0;
    if (!httpGetJson(st, curlHandle, kRepoApiLatest, body, code, err)) {
        std::lock_guard<std::mutex> lk(st->mutex);
        st->snap.state = manual ? UpdateState::Error : UpdateState::Idle;
        st->snap.errorText = err;
        st->snap.lastCheckManual = manual;
        st->snap.revision = st->revision.fetch_add(1, std::memory_order_release) + 1;
        return;
    }

    try {
        auto j = nlohmann::json::parse(body);
        const std::string tag = parseStr(j, "tag_name");
        const std::string name = parseStr(j, "name");
        const std::string notes = summarizeReleaseNotes(parseStr(j, "body"));

        std::string assetName, assetApiUrl, assetBrowserUrl, assetSha256;
        uint64_t assetSize = 0;
        if (j.contains("assets") && j["assets"].is_array()) {
            for (const auto& a : j["assets"]) {
                const std::string an = parseStr(a, "name");
                if (endsWithCI(an, ".zip")) {
                    assetName = an;
                    assetApiUrl = parseStr(a, "url");
                    assetBrowserUrl = parseStr(a, "browser_download_url");
                    assetSha256 = parseSha256Hex64(parseStr(a, "digest"));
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
        const std::string resolvedTitle = name.empty() ? ("Chrysalis-NX v" + (latestClean.empty() ? currentVersion() : latestClean)) : name;

        {
            std::lock_guard<std::mutex> lk(st->mutex);
            st->snap.currentVersion = currentVersion();
            st->snap.latestVersion = latestClean.empty() ? currentVersion() : latestClean;
            st->snap.releaseTitle = resolvedTitle;
            st->snap.releaseNotes = notes;
            st->snap.assetName = assetName;
            st->snap.assetApiUrl = assetApiUrl;
            st->snap.assetBrowserUrl = assetBrowserUrl;
            st->snap.assetSize = assetSize;
            st->snap.totalBytes = assetSize;
            st->assetSha256 = assetSha256;
            st->snap.hasCheckedOnce = true;
            st->snap.lastCheckManual = manual;
            st->snap.errorText.clear();
            st->snap.updateAvailable = newer && (!assetApiUrl.empty() || !assetBrowserUrl.empty());
            st->snap.state = st->snap.updateAvailable ? UpdateState::UpdateAvailable : UpdateState::UpToDate;
            st->snap.revision = st->revision.fetch_add(1, std::memory_order_release) + 1;
        }

        // Persist 6-hour auto-check cache on SD (M-03).
        if (!st->stop.load(std::memory_order_acquire)) {
            nlohmann::json cache;
            cache["checked_utc"] = chrysalis::clock::nowUtcSec();
            cache["current_version"] = currentVersion();
            cache["latest_version"] = latestClean.empty() ? currentVersion() : latestClean;
            cache["release_title"] = resolvedTitle;
            cache["release_notes"] = notes;
            cache["asset_name"] = assetName;
            cache["asset_api_url"] = assetApiUrl;
            cache["asset_browser_url"] = assetBrowserUrl;
            cache["asset_sha256"] = assetSha256;
            cache["asset_size"] = assetSize;
            writeTextAtomicSafe(kCheckCachePath,
                                cache.dump(2, ' ', false, nlohmann::json::error_handler_t::replace) + "\n",
                                "updater_check_cache");
        }
    } catch (...) {
        std::lock_guard<std::mutex> lk(st->mutex);
        st->snap.state = manual ? UpdateState::Error : UpdateState::Idle;
        st->snap.errorText = "Не удалось разобрать данные выпуска GitHub";
        st->snap.lastCheckManual = manual;
        st->snap.revision = st->revision.fetch_add(1, std::memory_order_release) + 1;
    }
}

void UpdaterService::runDownloadAndInstall(const std::shared_ptr<State>& st, void* curlHandle) {
    std::string apiUrl, browserUrl, expectedSha256;
    uint64_t expectedSize = 0;
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        apiUrl = st->snap.assetApiUrl;
        browserUrl = st->snap.assetBrowserUrl;
        expectedSize = st->snap.assetSize;
        expectedSha256 = st->assetSha256;
        st->snap.state = UpdateState::Downloading;
        st->snap.downloadedBytes = 0;
        st->snap.totalBytes = expectedSize;
        st->snap.extractDone = 0;
        st->snap.extractTotal = 0;
        st->snap.errorText.clear();
        st->snap.revision = st->revision.fetch_add(1, std::memory_order_release) + 1;
    }

    // Verify microSD free space (need >= 3x ZIP + 32 MiB headroom)
    struct statvfs vfs{};
    if (statvfs("sdmc:/", &vfs) == 0) {
        const uint64_t freeBytes = static_cast<uint64_t>(vfs.f_bavail) * static_cast<uint64_t>(vfs.f_frsize);
        const uint64_t needed = (expectedSize > 0 ? expectedSize * 3ULL : (64ULL * 1024ULL * 1024ULL))
                              + (32ULL * 1024ULL * 1024ULL);
        if (freeBytes < needed) {
            std::lock_guard<std::mutex> lk(st->mutex);
            st->snap.state = UpdateState::Error;
            st->snap.errorText = "Недостаточно места на microSD";
            st->snap.revision = st->revision.fetch_add(1, std::memory_order_release) + 1;
            return;
        }
    }

    // 2-hop verified HTTPS download (resolves redirect first so each host picks its own CA cleanly!)
    std::string finalUrl, err;
    bool resolved = false;
    if (!apiUrl.empty()) {
        resolved = resolveRedirect(st, curlHandle, apiUrl, "Accept: application/octet-stream", finalUrl, err);
    }
    if (!resolved && !browserUrl.empty() && !st->cancel.load(std::memory_order_acquire) && !st->stop.load(std::memory_order_acquire)) {
        resolved = resolveRedirect(st, curlHandle, browserUrl, nullptr, finalUrl, err);
    }
    if (!resolved) {
        std::lock_guard<std::mutex> lk(st->mutex);
        const bool cancelled = st->cancel.load(std::memory_order_acquire);
        st->snap.state = cancelled ? (st->snap.updateAvailable ? UpdateState::UpdateAvailable : UpdateState::UpToDate)
                                   : UpdateState::Error;
        st->snap.errorText = cancelled ? "" : (err.empty() ? "Нет связи с GitHub" : err);
        st->snap.revision = st->revision.fetch_add(1, std::memory_order_release) + 1;
        return;
    }

    if (!downloadFile(st, curlHandle, finalUrl, kZipPartPath, expectedSize, err)) {
        std::lock_guard<std::mutex> lk(st->mutex);
        if (st->cancel.load(std::memory_order_acquire)) {
            st->snap.state = st->snap.updateAvailable ? UpdateState::UpdateAvailable : UpdateState::UpToDate;
            st->snap.errorText.clear();
        } else {
            st->snap.state = UpdateState::Error;
            st->snap.errorText = err.empty() ? "Ошибка загрузки" : err;
        }
        st->snap.revision = st->revision.fetch_add(1, std::memory_order_release) + 1;
        return;
    }

    // M-05: Verify published SHA-256 digest when GitHub release asset provides one.
    if (!expectedSha256.empty() && !verifyFileSha256(kZipPartPath, expectedSha256)) {
        std::error_code rmEc;
        fs::remove(kZipPartPath, rmEc);
        std::lock_guard<std::mutex> lk(st->mutex);
        st->snap.state = UpdateState::Error;
        st->snap.errorText = "Не совпадает контрольная сумма SHA-256 архива ZIP";
        st->snap.revision = st->revision.fetch_add(1, std::memory_order_release) + 1;
        return;
    }

    std::error_code ec;
    fs::remove(kZipFinalPath, ec);
    ec.clear();
    fs::rename(kZipPartPath, kZipFinalPath, ec);
    if (ec) {
        fs::remove(kZipPartPath, ec);
        std::lock_guard<std::mutex> lk(st->mutex);
        st->snap.state = UpdateState::Error;
        st->snap.errorText = "Не удалось подготовить ZIP обновления";
        st->snap.revision = st->revision.fetch_add(1, std::memory_order_release) + 1;
        return;
    }

    const bool installed = extractAndInstallZip(st, kZipFinalPath, err);
    ec.clear();
    fs::remove(kZipFinalPath, ec);

    std::lock_guard<std::mutex> lk(st->mutex);
    if (installed) {
        st->snap.state = UpdateState::ReadyToReboot;
        st->snap.errorText.clear();
    } else {
        st->snap.state = UpdateState::Error;
        st->snap.errorText = err.empty() ? "Ошибка установки" : err;
    }
    st->snap.revision = st->revision.fetch_add(1, std::memory_order_release) + 1;
}

void UpdaterService::workerLoop(std::shared_ptr<State> st) {
    moveToWorkerCores();

    // Reuse a single worker-owned CURL* handle across requests (C-05).
    CURL* curl = curl_easy_init();
    struct CurlGuard {
        CURL*& h;
        ~CurlGuard() { if (h) { curl_easy_cleanup(h); h = nullptr; } }
    } curlGuard{curl};

    int bootRetries = 0;
    std::chrono::steady_clock::time_point nextBootCheck{};
    bool pendingBootCheck = false;

    if (st->autoCheckOnBoot) {
        // Wait 3.5s after launch so Wi-Fi settles on cold boot without burning an offline attempt
        nextBootCheck = std::chrono::steady_clock::now() + std::chrono::milliseconds(3500);
    }

    while (!st->stop.load(std::memory_order_acquire)) {
        if (st->wantInstall.exchange(false, std::memory_order_acq_rel)) {
            nextBootCheck = {};
            pendingBootCheck = false;
            runDownloadAndInstall(st, curl);
            continue;
        }

        const bool explicitCheck = st->wantCheck.exchange(false, std::memory_order_acq_rel);
        if (explicitCheck || pendingBootCheck) {
            const bool manual = explicitCheck ? st->wantManual.load(std::memory_order_acquire) : false;
            pendingBootCheck = false;
            if (explicitCheck) {
                nextBootCheck = {};
                bootRetries = 0;
            }
            runCheck(st, curl, manual);

            if (!manual) {
                bool ok = false;
                {
                    std::lock_guard<std::mutex> lk(st->mutex);
                    ok = st->snap.hasCheckedOnce;
                }
                // Only retry automatic boot checks if nifm reports online (M-03).
                if (!ok && !st->stop.load(std::memory_order_acquire) &&
                    bootRetries < 2 && isNetworkConnected()) {
                    ++bootRetries;
                    const int delaySec = (bootRetries == 1) ? 8 : 18;
                    nextBootCheck = std::chrono::steady_clock::now() + std::chrono::seconds(delaySec);
                } else {
                    nextBootCheck = {};
                }
            }
            continue;
        }

        std::unique_lock<std::mutex> lk(st->mutex);
        auto wakePred = [&st]() {
            return st->stop.load(std::memory_order_acquire) ||
                   st->wantCheck.load(std::memory_order_acquire) ||
                   st->wantInstall.load(std::memory_order_acquire);
        };
        if (nextBootCheck != std::chrono::steady_clock::time_point{}) {
            if (!st->cv.wait_until(lk, nextBootCheck, wakePred)) {
                nextBootCheck = {};
                pendingBootCheck = true;
            }
        } else {
            st->cv.wait(lk, wakePred);
        }
    }
}

} // namespace chrysalis
