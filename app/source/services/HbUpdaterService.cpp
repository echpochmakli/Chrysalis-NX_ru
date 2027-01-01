#include "core/RussianText.hpp"
#include "services/HbUpdaterService.hpp"
#include "core/ClockWrap.hpp"
#include "core/DisplayFit.hpp"
#include "core/WorkerAffinity.hpp"
#include "discord_stack/core/BackgroundThread.hpp"
#include "switchu/tls_roots.hpp"
#include "third_party/yyjson.h"

#include <curl/curl.h>
#include <minizip/unzip.h>
#include <nlohmann/json.hpp>
#include <switch.h>
#include <switchu/sd_commit.hpp>
#include <sys/statvfs.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <unordered_map>
#include <unordered_set>

namespace fs = std::filesystem;

namespace chrysalis {

namespace {

constexpr size_t kMaxRepoJsonBytes = 12u * 1024u * 1024u; // 12 MiB ceiling for repo.json
constexpr size_t kMaxZipBytes      = 128u * 1024u * 1024u;
constexpr int    kShutdownBudgetMs = 300;

std::string toLowerAscii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string trimAscii(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::string stripLeadingV(const std::string& raw) {
    std::string s = trimAscii(raw);
    size_t i = 0;
    while (i < s.size() && (s[i] == 'v' || s[i] == 'V')) ++i;
    return s.substr(i);
}

std::string normalizeRelSdPath(std::string p) {
    for (char& c : p) {
        if (c == '\\') c = '/';
    }
    if (p.rfind("sdmc:/", 0) == 0) p.erase(0, 6);
    while (!p.empty() && p.front() == '/') p.erase(0, 1);
    while (p.rfind("./", 0) == 0) p.erase(0, 2);
    return p;
}

bool endsWithCI(const std::string& s, const char* suffix) {
    const size_t slen = std::strlen(suffix);
    if (s.size() < slen) return false;
    for (size_t i = 0; i < slen; ++i) {
        if (std::tolower(static_cast<unsigned char>(s[s.size() - slen + i])) !=
            std::tolower(static_cast<unsigned char>(suffix[i]))) {
            return false;
        }
    }
    return true;
}

bool startsWithCI(const std::string& s, const char* prefix) {
    const size_t plen = std::strlen(prefix);
    if (s.size() < plen) return false;
    for (size_t i = 0; i < plen; ++i) {
        if (std::tolower(static_cast<unsigned char>(s[i])) !=
            std::tolower(static_cast<unsigned char>(prefix[i]))) {
            return false;
        }
    }
    return true;
}

// Strict pkgName sanitization against path traversal & illegal FAT32 characters (H-20).
bool isSafePkgName(const std::string& s) {
    if (s.empty() || s.size() > 96) return false;
    if (s == "." || s == "..") return false;
    if (s.find("..") != std::string::npos) return false;
    for (unsigned char c : s) {
        if (c < 0x20 || c == 0x7F) return false;
        if (c == '/' || c == '\\' || c == ':' ||
            c == '<' || c == '>' || c == '"' || c == '|' || c == '?' || c == '*') {
            return false;
        }
    }
    if (s.back() == '.' || s.back() == ' ') return false;
    return true;
}

bool isSafeZipRelPath(const std::string& raw, std::string& outNorm) {
    outNorm.clear();
    if (raw.empty() || raw.size() > 240) return false;
    if (raw[0] == '/' || raw[0] == '\\') return false;
    if (raw.find('\\') != std::string::npos) return false;
    if (raw.find(':') != std::string::npos) return false;

    std::string p = raw;
    while (p.rfind("./", 0) == 0) p.erase(0, 2);
    if (p.empty() || p[0] == '/') return false;

    for (unsigned char c : p) {
        if (c < 0x20) return false;
    }

    // Reject any ".." path segment
    size_t start = 0;
    while (start <= p.size()) {
        size_t slash = p.find('/', start);
        const std::string seg = (slash == std::string::npos)
            ? p.substr(start)
            : p.substr(start, slash - start);
        if (seg == "..") return false;
        if (slash == std::string::npos) break;
        start = slash + 1;
    }

    outNorm = std::move(p);
    return true;
}

bool isRootAppStoreMetadata(const std::string& rel) {
    const std::string low = toLowerAscii(rel);
    return low == "manifest.install" || low == "info.json" ||
           low == "icon.png" || low == "screen.png" ||
           low == "pkgbuild.json" || low == "readme.md";
}

bool isSafeExtractDestination(const std::string& rel) {
    const std::string low = toLowerAscii(rel);
    // Protect Chrysalis QLaunch & user configuration from any third-party package.
    if (startsWithCI(low, "atmosphere/contents/0100000000001000/")) return false;
    if (startsWithCI(low, "switch/chrysalisnx/")) return false;
    if (startsWithCI(low, "switch/chrysalismanager/")) return false;
    if (startsWithCI(low, "config/chrysalisnx/")) return false;
    if (HbUpdaterService::isProtectedApp("", rel)) return false;

    // Allow homebrew payload paths under switch/ or config/ (excluding protected areas above).
    return startsWithCI(low, "switch/") || startsWithCI(low, "config/");
}

bool isValidRepoCatalogJson(const std::string& rawJson) {
    if (rawJson.size() < 16) return false;
    yyjson_doc* doc = yyjson_read(rawJson.data(), rawJson.size(), 0);
    if (!doc) return false;
    yyjson_val* root = yyjson_doc_get_root(doc);
    yyjson_val* pkgs = (root && yyjson_is_obj(root)) ? yyjson_obj_get(root, "packages") : nullptr;
    const bool ok = (pkgs != nullptr && yyjson_is_arr(pkgs));
    yyjson_doc_free(doc);
    return ok;
}

bool parseNumericParts(const std::string& raw, std::vector<int>& outNums) {
    outNums.clear();
    const std::string s = stripLeadingV(raw);
    if (s.empty()) return false;

    size_t i = 0;
    if (!std::isdigit(static_cast<unsigned char>(s[0]))) return false;

    while (i < s.size() && outNums.size() < 6) {
        if (!std::isdigit(static_cast<unsigned char>(s[i]))) break;
        int val = 0;
        while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) {
            if (val < 10000000) val = val * 10 + (s[i] - '0');
            ++i;
        }
        outNums.push_back(val);
        if (i < s.size() && (s[i] == '.' || s[i] == '-')) {
            ++i;
            if (i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i]))) break;
        } else {
            break;
        }
    }
    return !outNums.empty();
}

struct InstalledNroInfo {
    std::string fullPath;      // "sdmc:/switch/..."
    std::string relPathLower;  // "switch/..."
    std::string filenameLower; // "jksv.nro"
    std::string stemLower;     // "jksv"
    std::string nacpTitle;
    std::string nacpAuthor;
    std::string nacpVersion;
};

bool readInstalledNro(const std::string& path, InstalledNroInfo& out) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;

    NroStart start{};
    NroHeader hdr{};
    if (std::fread(&start, 1, sizeof(start), f) != sizeof(start) ||
        std::fread(&hdr, 1, sizeof(hdr), f) != sizeof(hdr) ||
        hdr.magic != NROHEADER_MAGIC) {
        std::fclose(f);
        return false;
    }

    out = InstalledNroInfo{};
    out.fullPath = path;
    out.relPathLower = toLowerAscii(normalizeRelSdPath(path));
    const fs::path p(path);
    out.filenameLower = toLowerAscii(p.filename().string());
    out.stemLower = toLowerAscii(p.stem().string());
    out.nacpTitle = p.stem().string();

    if (std::fseek(f, static_cast<long>(hdr.size), SEEK_SET) == 0) {
        NroAssetHeader aset{};
        if (std::fread(&aset, 1, sizeof(aset), f) == sizeof(aset) &&
            aset.magic == NROASSETHEADER_MAGIC &&
            aset.nacp.size >= sizeof(NacpStruct)) {
            NacpStruct nacp{};
            if (std::fseek(f, static_cast<long>(hdr.size + aset.nacp.offset), SEEK_SET) == 0 &&
                std::fread(&nacp, 1, sizeof(nacp), f) == sizeof(nacp)) {
                NacpLanguageEntry* lang = nullptr;
                if (R_SUCCEEDED(nacpGetLanguageEntry(&nacp, &lang)) && lang) {
                    // Bounded strnlen prevents stack over-read on non-NUL-terminated NACP structs (L-03).
                    const size_t nameLen = ::strnlen(lang->name, sizeof(lang->name));
                    const size_t authLen = ::strnlen(lang->author, sizeof(lang->author));
                    if (nameLen > 0) out.nacpTitle.assign(lang->name, nameLen);
                    if (authLen > 0) out.nacpAuthor.assign(lang->author, authLen);
                }
                if (nacp.display_version[0] != '\0') {
                    const size_t vlen = ::strnlen(nacp.display_version, sizeof(nacp.display_version));
                    out.nacpVersion = trimAscii(std::string(nacp.display_version, vlen));
                }
            }
        }
    }

    std::fclose(f);
    return true;
}

std::vector<InstalledNroInfo> scanInstalledNros(const std::atomic<bool>& stop,
                                                const std::atomic<bool>& cancel) {
    std::vector<InstalledNroInfo> list;
    std::error_code ec;
    const fs::path switchRoot("sdmc:/switch");
    if (!fs::is_directory(switchRoot, ec) || ec) return list;

    auto tryAddNro = [&](const fs::path& p) {
        if (!endsWithCI(p.filename().string(), ".nro")) return;
        InstalledNroInfo info;
        if (readInstalledNro(p.string(), info)) {
            list.push_back(std::move(info));
        }
    };

    fs::directory_iterator it(switchRoot, fs::directory_options::skip_permission_denied, ec);
    const fs::directory_iterator end;
    while (!ec && it != end && !stop.load(std::memory_order_acquire) && !cancel.load(std::memory_order_acquire)) {
        const auto& ent = *it;
        std::error_code iec;
        const std::string name = ent.path().filename().string();
        if (!name.empty() && name[0] != '.') {
            if (ent.is_regular_file(iec) && !iec) {
                tryAddNro(ent.path());
            } else {
                iec.clear();
                if (ent.is_directory(iec) && !iec) {
                    const std::string low = toLowerAscii(name);
                    if (low != ".get") {
                        std::error_code subEc;
                        fs::directory_iterator subIt(ent.path(), fs::directory_options::skip_permission_denied, subEc);
                        while (!subEc && subIt != end &&
                               !stop.load(std::memory_order_acquire) && !cancel.load(std::memory_order_acquire)) {
                            std::error_code sec;
                            if (subIt->is_regular_file(sec) && !sec) {
                                tryAddNro(subIt->path());
                            }
                            subEc.clear();
                            subIt.increment(subEc);
                        }
                    }
                }
            }
        }
        ec.clear();
        it.increment(ec);
    }
    return list;
}

struct GetPkgRecord {
    std::string version;
    std::string binaryRelLower;
};

std::unordered_map<std::string, GetPkgRecord> scanAppstoreGetRecords(const std::atomic<bool>& stop,
                                                                     const std::atomic<bool>& cancel) {
    std::unordered_map<std::string, GetPkgRecord> records;
    std::error_code ec;
    const fs::path pkgRoot("sdmc:/switch/appstore/.get/packages");
    if (!fs::is_directory(pkgRoot, ec) || ec) return records;

    fs::directory_iterator it(pkgRoot, fs::directory_options::skip_permission_denied, ec);
    const fs::directory_iterator end;
    while (!ec && it != end && !stop.load(std::memory_order_acquire) && !cancel.load(std::memory_order_acquire)) {
        const auto& ent = *it;
        std::error_code iec;
        if (ent.is_directory(iec) && !iec) {
            const std::string pkgSlug = ent.path().filename().string();
            const fs::path infoPath = ent.path() / "info.json";
            iec.clear();
            if (fs::is_regular_file(infoPath, iec) && !iec) {
                std::ifstream in(infoPath);
                if (in.is_open()) {
                    try {
                        nlohmann::json j;
                        in >> j;
                        if (j.is_object()) {
                            GetPkgRecord rec;
                            if (j.contains("version") && j["version"].is_string()) {
                                rec.version = trimAscii(j["version"].get<std::string>());
                            }
                            if (j.contains("binary") && j["binary"].is_string()) {
                                rec.binaryRelLower = toLowerAscii(normalizeRelSdPath(j["binary"].get<std::string>()));
                            }
                            records[toLowerAscii(pkgSlug)] = std::move(rec);
                        }
                    } catch (...) {}
                }
            }
        }
        ec.clear();
        it.increment(ec);
    }
    return records;
}

bool readFileString(const std::string& path, std::string& out, size_t maxBytes) {
    out.clear();
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::vector<char> buf(32 * 1024);
    while (true) {
        const size_t n = std::fread(buf.data(), 1, buf.size(), f);
        if (n > 0) {
            if (out.size() + n > maxBytes) {
                std::fclose(f);
                out.clear();
                return false;
            }
            out.append(buf.data(), n);
        }
        if (n < buf.size()) {
            const bool err = (std::ferror(f) != 0);
            std::fclose(f);
            return !err;
        }
    }
}

bool writeFileAtomicBytes(const std::string& path, const void* data, size_t len,
                          const char* commitReason = nullptr) {
    std::error_code ec;
    fs::create_directories(fs::path(path).parent_path(), ec);
    const std::string tmp = path + ".tmp";
    const std::string bak = path + ".bak";

    FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) return false;
    const bool writeOk = (len == 0) || (std::fwrite(data, 1, len, f) == len);
    const bool flushOk = (std::fflush(f) == 0);
    const bool closeOk = (std::fclose(f) == 0);
    if (!writeOk || !flushOk || !closeOk) {
        fs::remove(tmp, ec);
        return false;
    }

    ec.clear();
    const bool hadExisting = fs::is_regular_file(path, ec) && !ec;
    if (hadExisting) {
        ec.clear();
        fs::remove(bak, ec);
        ec.clear();
        fs::rename(path, bak, ec);
        if (ec) {
            std::error_code rmEc;
            fs::remove(tmp, rmEc);
            return false;
        }
    }

    ec.clear();
    fs::rename(tmp, path, ec);
    if (ec) {
        std::error_code rmEc;
        fs::remove(tmp, rmEc);
        if (hadExisting) {
            std::error_code rbEc;
            fs::rename(bak, path, rbEc);
        }
        return false;
    }

    if (commitReason != nullptr) {
        if (!switchu::commitSdCard(commitReason)) {
            std::error_code rbEc;
            fs::remove(path, rbEc);
            if (hadExisting) {
                rbEc.clear();
                fs::rename(bak, path, rbEc);
            }
            switchu::commitSdCard("hb_atomic_rollback");
            return false;
        }
    }

    if (hadExisting) {
        ec.clear();
        fs::remove(bak, ec);
    }
    return true;
}

bool verifyNroFileMagic(const std::string& path) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    NroStart start{};
    NroHeader hdr{};
    const bool ok = (std::fread(&start, 1, sizeof(start), f) == sizeof(start)) &&
                    (std::fread(&hdr, 1, sizeof(hdr), f) == sizeof(hdr)) &&
                    (hdr.magic == NROHEADER_MAGIC) &&
                    (hdr.size >= sizeof(NroStart) + sizeof(NroHeader));
    std::fclose(f);
    return ok;
}

std::string yyStr(yyjson_val* obj, const char* key) {
    yyjson_val* v = yyjson_obj_get(obj, key);
    if (!v || !yyjson_is_str(v)) return {};
    const char* s = yyjson_get_str(v);
    return s ? std::string(s, yyjson_get_len(v)) : std::string{};
}

uint64_t yyU64(yyjson_val* obj, const char* key) {
    yyjson_val* v = yyjson_obj_get(obj, key);
    if (!v) return 0;
    if (yyjson_is_uint(v)) return yyjson_get_uint(v);
    if (yyjson_is_sint(v)) {
        const int64_t n = yyjson_get_sint(v);
        return n > 0 ? static_cast<uint64_t>(n) : 0ULL;
    }
    return 0;
}

size_t curlWriteStringCb(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* s = static_cast<std::string*>(userdata);
    const size_t n = size * nmemb;
    if (s->size() + n > kMaxRepoJsonBytes) return 0;
    s->append(static_cast<const char*>(ptr), n);
    return n;
}

struct FileDlCtx {
    FILE* file = nullptr;
    uint64_t written = 0;
    bool writeError = false;
};

size_t curlWriteFileCb(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* ctx = static_cast<FileDlCtx*>(userdata);
    if (!ctx || !ctx->file) return 0;
    const size_t n = size * nmemb;
    if (ctx->written + n > kMaxZipBytes) {
        ctx->writeError = true;
        return 0;
    }
    const size_t w = std::fwrite(ptr, 1, n, ctx->file);
    ctx->written += w;
    if (w != n) {
        ctx->writeError = true;
        return 0;
    }
    return w;
}

struct CurlCancelProg {
    const std::atomic<bool>* stop = nullptr;
    const std::atomic<bool>* cancel = nullptr;
    std::atomic<float>* progress = nullptr;
    std::atomic<uint64_t>* revision = nullptr;
    float basePct = 0.f;
    float spanPct = 0.f;
    int lastWholePct = -1;
};

int curlXferCb(void* clientp, curl_off_t dltotal, curl_off_t dlnow, curl_off_t, curl_off_t) {
    auto* p = static_cast<CurlCancelProg*>(clientp);
    if (!p) return 0;
    if ((p->stop && p->stop->load(std::memory_order_relaxed)) ||
        (p->cancel && p->cancel->load(std::memory_order_relaxed))) {
        return 1;
    }
    if (p->progress && p->spanPct > 0.f && dltotal > 0 && dlnow >= 0) {
        const float frac = std::clamp(static_cast<float>(dlnow) / static_cast<float>(dltotal), 0.f, 1.f);
        const float pct = p->basePct + frac * p->spanPct;
        const int whole = static_cast<int>(pct);
        if (whole != p->lastWholePct) {
            p->lastWholePct = whole;
            p->progress->store(pct, std::memory_order_relaxed);
            if (p->revision) p->revision->fetch_add(1, std::memory_order_release);
        }
    }
    return 0;
}

std::string urlEncodeSegment(const std::string& raw) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(raw.size());
    for (unsigned char c : raw) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return out;
}

} // namespace

bool HbUpdaterService::isProtectedApp(const std::string& pkgName, const std::string& path) {
    const std::string lp = toLowerAscii(trimAscii(pkgName));
    const std::string lpath = toLowerAscii(normalizeRelSdPath(path));
    const std::string lfile = toLowerAscii(fs::path(lpath).filename().string());

    auto matches = [](const std::string& s) {
        return s == "chrysalisnx" || s == "chrysalis-nx" ||
               s == "chrysalismanager" || s == "chrysalis-manager" ||
               s == "hbmenu" || s == "hbmenu.nro" ||
               s == "chainloader" || s == "chainloader.nro";
    };

    if (matches(lp) || matches(lfile)) return true;
    if (lpath.find("chrysalisnx") != std::string::npos) return true;
    if (lpath.find("chrysalismanager") != std::string::npos) return true;
    if (lpath == "hbmenu.nro" || lpath == "switch/hbmenu.nro") return true;
    if (lpath == "chainloader.nro" || lpath == "switch/chainloader.nro") return true;
    return false;
}

int HbUpdaterService::compareVersions(const std::string& a, const std::string& b) {
    std::vector<int> na, nb;
    if (!parseNumericParts(a, na) || !parseNumericParts(b, nb)) {
        return 0;
    }
    const size_t n = std::max(na.size(), nb.size());
    for (size_t i = 0; i < n; ++i) {
        const int va = (i < na.size()) ? na[i] : 0;
        const int vb = (i < nb.size()) ? nb[i] : 0;
        if (va != vb) return (va < vb) ? -1 : 1;
    }
    return 0;
}

void HbUpdaterService::initialize() {
    shutdown();
    m_state = std::make_shared<State>();
    auto st = m_state;
    m_worker = std::thread([st]() {
        while (!st->stop.load(std::memory_order_acquire)) {
            try {
                workerLoop(st);
                break;
            } catch (...) {
                st->busy.store(false, std::memory_order_release);
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        }
        st->busy.store(false, std::memory_order_release);
        st->done.store(true, std::memory_order_release);
    });
}

void HbUpdaterService::requestStop() {
    auto st = m_state;
    if (!st) return;
    // Lock CV mutex around stop/cancel flag mutations to prevent lost wakeups (C-05).
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        st->stop.store(true, std::memory_order_release);
        st->cancel.store(true, std::memory_order_release);
        st->jobs.clear();
    }
    st->cv.notify_all();
}

void HbUpdaterService::shutdown() {
    auto st = m_state;
    requestStop();
    if (!m_worker.joinable()) {
        if (st) st->busy.store(false, std::memory_order_release);
        return;
    }

    // Never abandon while Pass 3 SD promotion/commit is active!
    if (st && st->inCriticalSdCommit.load(std::memory_order_acquire)) {
        m_worker.join();
        st->busy.store(false, std::memory_order_release);
        return;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kShutdownBudgetMs);
    while (st && !st->done.load(std::memory_order_acquire)) {
        if (st->inCriticalSdCommit.load(std::memory_order_acquire)) {
            m_worker.join();
            st->busy.store(false, std::memory_order_release);
            return;
        }
        if (std::chrono::steady_clock::now() >= deadline) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    if (!st || st->done.load(std::memory_order_acquire) ||
        st->inCriticalSdCommit.load(std::memory_order_acquire)) {
        m_worker.join();
    } else {
        // Stuck in libcurl synchronous DNS; worker holds its own shared_ptr<State> (C-05).
        chrysalis::display::setLingeringNetworkThreads(true);
        abandonThread(m_worker);
    }
    if (st) st->busy.store(false, std::memory_order_release);
}

void HbUpdaterService::checkForUpdates(bool forceRefresh) {
    if (!m_worker.joinable()) initialize();
    auto st = m_state;
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        st->cancel.store(false, std::memory_order_release);
        st->jobs.push_back({Job::Kind::Check, forceRefresh, {}});
    }
    st->cv.notify_one();
}

void HbUpdaterService::updatePackage(const std::string& pkgName) {
    if (!isSafePkgName(pkgName)) return;
    if (!m_worker.joinable()) initialize();
    auto st = m_state;
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        st->cancel.store(false, std::memory_order_release);
        st->jobs.push_back({Job::Kind::UpdateOne, false, pkgName});
    }
    st->cv.notify_one();
}

void HbUpdaterService::updateAll() {
    if (!m_worker.joinable()) initialize();
    auto st = m_state;
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        st->cancel.store(false, std::memory_order_release);
        st->jobs.push_back({Job::Kind::UpdateAll, false, {}});
    }
    st->cv.notify_one();
}

void HbUpdaterService::cancel() {
    auto st = m_state;
    if (!st) return;
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        st->cancel.store(true, std::memory_order_release);
        st->jobs.clear();
    }
    st->cv.notify_all();
}

int HbUpdaterService::availableUpdateCount() const {
    auto st = m_state;
    if (!st) return 0;
    std::lock_guard<std::mutex> lk(st->mutex);
    int n = 0;
    for (const auto& p : st->packages) {
        if (p.updateAvailable && !p.isProtected) ++n;
    }
    return n;
}

std::vector<HbPackageInfo> HbUpdaterService::packages() const {
    auto st = m_state;
    if (!st) return {};
    std::lock_guard<std::mutex> lk(st->mutex);
    return st->packages;
}

std::string HbUpdaterService::statusText() const {
    auto st = m_state;
    if (!st) return {};
    std::lock_guard<std::mutex> lk(st->mutex);
    return st->statusText;
}

std::string HbUpdaterService::lastError() const {
    auto st = m_state;
    if (!st) return {};
    std::lock_guard<std::mutex> lk(st->mutex);
    return st->lastError;
}

void HbUpdaterService::setProgress(const std::shared_ptr<State>& st, float pct, const std::string& status) {
    st->progress.store(std::clamp(pct, 0.f, 100.f), std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        st->statusText = status;
    }
    st->revision.fetch_add(1, std::memory_order_release);
}

void HbUpdaterService::setError(const std::shared_ptr<State>& st, const std::string& err) {
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        st->lastError = err;
        if (!err.empty()) st->statusText = err;
    }
    st->revision.fetch_add(1, std::memory_order_release);
}

void HbUpdaterService::workerLoop(std::shared_ptr<State> st) {
    moveToWorkerCores();

    // Reuse a single worker-owned CURL* handle across requests (C-05).
    CURL* curl = curl_easy_init();
    struct CurlGuard {
        CURL*& h;
        ~CurlGuard() { if (h) { curl_easy_cleanup(h); h = nullptr; } }
    } curlGuard{curl};

    while (!st->stop.load(std::memory_order_acquire)) {
        Job job;
        {
            std::unique_lock<std::mutex> lk(st->mutex);
            st->cv.wait(lk, [&st] { return st->stop.load(std::memory_order_acquire) || !st->jobs.empty(); });
            if (st->stop.load(std::memory_order_acquire)) break;
            job = std::move(st->jobs.front());
            st->jobs.pop_front();
            // Clear cancel INSIDE m_mutex so a concurrent UI cancel() can never be overwritten (C-05).
            st->cancel.store(false, std::memory_order_release);
            st->busy.store(true, std::memory_order_release);
        }

        setError(st, "");

        switch (job.kind) {
            case Job::Kind::Check:
                runCheck(st, curl, job.forceRefresh);
                break;
            case Job::Kind::UpdateOne:
                runUpdateSingle(st, curl, job.pkgName, 0.f, 100.f);
                break;
            case Job::Kind::UpdateAll:
                runUpdateAll(st, curl);
                break;
        }

        st->busy.store(false, std::memory_order_release);
        st->revision.fetch_add(1, std::memory_order_release);
    }
}

bool HbUpdaterService::fetchRepoJson(const std::shared_ptr<State>& st, void* curlHandle,
                                     bool forceRefresh, std::string& outJson, std::string& outErr) {
    outJson.clear();
    outErr.clear();

    const uint64_t nowUtc = chrysalis::clock::nowUtcSec();
    if (!forceRefresh) {
        std::string metaStr;
        if (readFileString(kCacheMetaPath, metaStr, 128)) {
            uint64_t cachedUtc = 0;
            try {
                cachedUtc = std::stoull(trimAscii(metaStr));
            } catch (...) {
                cachedUtc = 0;
            }
            if (cachedUtc > 0 && nowUtc >= cachedUtc && (nowUtc - cachedUtc) < kCacheTtlSec) {
                if (readFileString(kCacheJsonPath, outJson, kMaxRepoJsonBytes) &&
                    isValidRepoCatalogJson(outJson)) {
                    setProgress(st, 40.f, "Каталог HB App Store загружен из кэша");
                    return true;
                }
                outJson.clear();
            }
        }
    }

    auto tryUrl = [&](const char* url) -> bool {
        if (st->stop.load(std::memory_order_acquire) || st->cancel.load(std::memory_order_acquire)) return false;
        outJson.clear();
        CURL* curl = static_cast<CURL*>(curlHandle);
        bool ownedHere = false;
        if (!curl) {
            curl = curl_easy_init();
            if (!curl) {
                outErr = "Ошибка запуска клиента HTTP.";
                return false;
            }
            ownedHere = true;
        } else {
            curl_easy_reset(curl);
        }

        CurlCancelProg prog{&st->stop, &st->cancel, &st->progress, &st->revision, 5.f, 45.f, -1};
        curl_easy_setopt(curl, CURLOPT_URL, url);
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "ChrysalisNX/2.2");
        curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlWriteStringCb);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &outJson);
        curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
        curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS, CURLPROTO_HTTPS);
        curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, CURLPROTO_HTTPS);
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 3L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 35L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &prog);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, curlXferCb);

        CURLcode rc = switchu::tls::perform(
            curl, url, switchu::tls::kHomeCerts, [&]() { outJson.clear(); },
            [&st]() { return st->stop.load(std::memory_order_relaxed) || st->cancel.load(std::memory_order_relaxed); });
        long code = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
        if (ownedHere) curl_easy_cleanup(curl);

        if (st->stop.load(std::memory_order_acquire) || st->cancel.load(std::memory_order_acquire)) {
            outErr = "Отменено.";
            return false;
        }
        if (rc != CURLE_OK) {
            outErr = (rc == CURLE_COULDNT_RESOLVE_HOST || rc == CURLE_COULDNT_CONNECT)
                   ? "Нет подключения к интернету."
                   : (std::string("Ошибка загрузки каталога (") + std::to_string(static_cast<int>(rc)) + ").");
            return false;
        }
        if (code < 200 || code >= 300 || outJson.size() < 32) {
            outErr = "Ответ HB App Store: HTTP " + std::to_string(code) + ".";
            return false;
        }
        // M-06: Validate JSON schema ("packages" array) BEFORE trusting or caching the 6h response!
        if (!isValidRepoCatalogJson(outJson)) {
            outJson.clear();
            outErr = "Неверный ответ каталога HB App Store.";
            return false;
        }
        return true;
    };

    setProgress(st, 5.f, "Загрузка каталога HB App Store...");
    bool ok = tryUrl(kRepoUrl);
    if (!ok && !st->stop.load(std::memory_order_acquire) && !st->cancel.load(std::memory_order_acquire)) {
        ok = tryUrl(kRepoMirrorUrl);
    }

    if (ok) {
        if (writeFileAtomicBytes(kCacheJsonPath, outJson.data(), outJson.size())) {
            const std::string meta = std::to_string(nowUtc) + "\n";
            writeFileAtomicBytes(kCacheMetaPath, meta.data(), meta.size());
            switchu::commitSdCard("hb_repo_cache");
        }
        return true;
    }

    // Fallback to stale disk cache if offline (validated before use)
    if (readFileString(kCacheJsonPath, outJson, kMaxRepoJsonBytes) && isValidRepoCatalogJson(outJson)) {
        outErr.clear();
        setProgress(st, 45.f, "Каталог HB App Store из кэша (без сети)");
        return true;
    }
    outJson.clear();
    return false;
}

void HbUpdaterService::runCheck(const std::shared_ptr<State>& st, void* curlHandle, bool forceRefresh) {
    setProgress(st, 2.f, "Поиск установленного Homebrew...");
    const auto installed = scanInstalledNros(st->stop, st->cancel);
    const auto getRecords = scanAppstoreGetRecords(st->stop, st->cancel);

    if (st->stop.load(std::memory_order_acquire) || st->cancel.load(std::memory_order_acquire)) {
        setProgress(st, 0.f, "Отменено");
        return;
    }

    std::string rawJson, err;
    if (!fetchRepoJson(st, curlHandle, forceRefresh, rawJson, err)) {
        setError(st, err.empty() ? "Не удалось получить каталог HB App Store." : err);
        return;
    }

    if (st->stop.load(std::memory_order_acquire) || st->cancel.load(std::memory_order_acquire)) {
        setProgress(st, 0.f, "Отменено");
        return;
    }

    setProgress(st, 60.f, "Сверка приложений...");

    // Build fast lookup tables for installed NROs
    std::unordered_map<std::string, size_t> byRelPath;
    std::unordered_map<std::string, std::vector<size_t>> byFilename;
    for (size_t i = 0; i < installed.size(); ++i) {
        byRelPath[installed[i].relPathLower] = i;
        byFilename[installed[i].filenameLower].push_back(i);
    }

    yyjson_doc* doc = yyjson_read(rawJson.data(), rawJson.size(), 0);
    if (!doc) {
        setError(st, "Ошибка разбора каталога HB App Store.");
        return;
    }

    std::vector<HbPackageInfo> matched;
    std::unordered_set<size_t> claimedInstalled;

    yyjson_val* root = yyjson_doc_get_root(doc);
    yyjson_val* pkgs = root ? yyjson_obj_get(root, "packages") : nullptr;
    if (pkgs && yyjson_is_arr(pkgs)) {
        size_t idx = 0, max = 0;
        yyjson_val* item = nullptr;
        yyjson_arr_foreach(pkgs, idx, max, item) {
            if (st->stop.load(std::memory_order_acquire) || st->cancel.load(std::memory_order_acquire)) break;
            if (!yyjson_is_obj(item)) continue;

            // H-20: Reject unsafe/traversal pkgName at JSON parse time!
            const std::string pkgName = trimAscii(yyStr(item, "name"));
            if (!isSafePkgName(pkgName)) continue;

            const std::string binRel = normalizeRelSdPath(yyStr(item, "binary"));
            const std::string binRelLow = toLowerAscii(binRel);
            const std::string pkgLow = toLowerAscii(pkgName);

            int foundIdx = -1;
            if (!binRelLow.empty()) {
                auto it = byRelPath.find(binRelLow);
                if (it != byRelPath.end()) foundIdx = static_cast<int>(it->second);
            }

            const GetPkgRecord* getRec = nullptr;
            if (auto git = getRecords.find(pkgLow); git != getRecords.end()) {
                getRec = &git->second;
                if (foundIdx < 0 && !getRec->binaryRelLower.empty()) {
                    auto it = byRelPath.find(getRec->binaryRelLower);
                    if (it != byRelPath.end()) foundIdx = static_cast<int>(it->second);
                }
            }

            if (foundIdx < 0 && !binRelLow.empty() && endsWithCI(binRelLow, ".nro")) {
                const std::string wantFile = toLowerAscii(fs::path(binRelLow).filename().string());
                const std::string repoTitleLow = toLowerAscii(trimAscii(yyStr(item, "title")));
                auto fit = byFilename.find(wantFile);
                if (fit != byFilename.end()) {
                    if (fit->second.size() == 1) {
                        const auto& cand = installed[fit->second[0]];
                        const std::string candTitleLow = toLowerAscii(trimAscii(cand.nacpTitle));
                        if (getRec != nullptr ||
                            (!repoTitleLow.empty() && (candTitleLow == repoTitleLow || cand.stemLower == pkgLow))) {
                            foundIdx = static_cast<int>(fit->second[0]);
                        }
                    } else if (!repoTitleLow.empty()) {
                        for (size_t ci : fit->second) {
                            if (toLowerAscii(trimAscii(installed[ci].nacpTitle)) == repoTitleLow) {
                                foundIdx = static_cast<int>(ci);
                                break;
                            }
                        }
                    }
                }
            }

            if (foundIdx < 0) continue;
            if (!claimedInstalled.insert(static_cast<size_t>(foundIdx)).second) continue;

            const auto& nro = installed[static_cast<size_t>(foundIdx)];

            HbPackageInfo info;
            info.pkgName = pkgName;
            info.title = trimAscii(yyStr(item, "title"));
            if (info.title.empty()) info.title = nro.nacpTitle.empty() ? pkgName : nro.nacpTitle;
            info.author = trimAscii(yyStr(item, "author"));
            info.category = trimAscii(yyStr(item, "category"));
            info.description = trimAscii(yyStr(item, "description"));
            info.changelog = trimAscii(yyStr(item, "changelog"));
            info.updated = trimAscii(yyStr(item, "updated"));
            info.repoBinary = binRel;
            info.installedPath = nro.fullPath;
            info.remoteVersion = trimAscii(yyStr(item, "version"));
            info.filesizeKb = yyU64(item, "filesize");
            info.isProtected = isProtectedApp(info.pkgName, info.installedPath);

            const std::string getVer = getRec ? getRec->version : std::string{};
            info.installedVersion = !getVer.empty() ? getVer : nro.nacpVersion;

            if (!info.isProtected && !info.remoteVersion.empty()) {
                const std::string normGet = toLowerAscii(stripLeadingV(getVer));
                const std::string normRem = toLowerAscii(stripLeadingV(info.remoteVersion));
                const std::string normInst = toLowerAscii(stripLeadingV(info.installedVersion));

                if (!normGet.empty() && normGet == normRem) {
                    info.updateAvailable = false;
                } else if (normInst.empty() || normInst == "nro") {
                    info.updateAvailable = true;
                } else {
                    const int cmp = compareVersions(info.installedVersion, info.remoteVersion);
                    if (cmp < 0) {
                        info.updateAvailable = true;
                    } else if (cmp > 0) {
                        info.updateAvailable = false; // Anti-downgrade guard
                    } else {
                        info.updateAvailable = (!normGet.empty() && normGet != normRem);
                    }
                }
            }

            matched.push_back(std::move(info));
        }
    }

    yyjson_doc_free(doc);

    // M-06: On cancel/stop, bail out WITHOUT publishing a partial list or setting hasChecked!
    if (st->stop.load(std::memory_order_acquire) || st->cancel.load(std::memory_order_acquire)) {
        setProgress(st, 0.f, "Отменено");
        return;
    }

    std::sort(matched.begin(), matched.end(), [](const HbPackageInfo& a, const HbPackageInfo& b) {
        const bool aUpd = a.updateAvailable && !a.isProtected;
        const bool bUpd = b.updateAvailable && !b.isProtected;
        if (aUpd != bUpd) return aUpd && !bUpd;
        if (a.isProtected != b.isProtected) return !a.isProtected && b.isProtected;
        return toLowerAscii(a.title) < toLowerAscii(b.title);
    });

    int updCount = 0;
    for (const auto& m : matched) {
        if (m.updateAvailable && !m.isProtected) ++updCount;
    }

    {
        std::lock_guard<std::mutex> lk(st->mutex);
        st->packages = std::move(matched);
    }
    st->hasChecked.store(true, std::memory_order_release);

    const std::string doneMsg = (updCount > 0)
        ? (std::to_string(updCount) + countForm(updCount, " обновление Homebrew", " обновления Homebrew", " обновлений Homebrew"))
        : "Все найденные приложения Homebrew обновлены";
    setProgress(st, 100.f, doneMsg);
}

bool HbUpdaterService::downloadZip(const std::shared_ptr<State>& st, void* curlHandle,
                                   const std::string& pkgName, const std::string& dstPath,
                                   float progStart, float progSpan, std::string& outErr) {
    outErr.clear();
    if (!isSafePkgName(pkgName)) {
        outErr = "Неверное имя пакета.";
        return false;
    }

    // Check SD free space (>= 32 MiB headroom before download; exact uncompressed size checked before extract)
    struct statvfs vfs{};
    if (statvfs("sdmc:/", &vfs) == 0) {
        const uint64_t freeBytes = static_cast<uint64_t>(vfs.f_bavail) * static_cast<uint64_t>(vfs.f_frsize);
        if (freeBytes < 32ULL * 1024ULL * 1024ULL) {
            outErr = "Недостаточно места на microSD.";
            return false;
        }
    }

    std::error_code ec;
    fs::create_directories(fs::path(dstPath).parent_path(), ec);

    const std::string slugEnc = urlEncodeSegment(pkgName);
    const std::string urls[2] = {
        std::string(kZipBaseUrl) + slugEnc + ".zip",
        std::string(kZipMirrorBaseUrl) + slugEnc + ".zip"
    };

    for (const std::string& url : urls) {
        if (st->stop.load(std::memory_order_acquire) || st->cancel.load(std::memory_order_acquire)) {
            outErr = "Загрузка отменена.";
            return false;
        }

        fs::remove(dstPath, ec);
        FILE* fp = std::fopen(dstPath.c_str(), "wb");
        if (!fp) {
            outErr = "Не удалось открыть временный файл на SD.";
            return false;
        }
        std::vector<char> ioBuf(64 * 1024);
        std::setvbuf(fp, ioBuf.data(), _IOFBF, ioBuf.size());

        FileDlCtx wctx{fp, 0, false};
        CurlCancelProg pctx{&st->stop, &st->cancel, &st->progress, &st->revision, progStart, progSpan, -1};

        CURL* curl = static_cast<CURL*>(curlHandle);
        bool ownedHere = false;
        if (!curl) {
            curl = curl_easy_init();
            if (!curl) {
                std::fclose(fp);
                fs::remove(dstPath, ec);
                outErr = "Ошибка запуска клиента HTTP.";
                return false;
            }
            ownedHere = true;
        } else {
            curl_easy_reset(curl);
        }

        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "ChrysalisNX/2.2");
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlWriteFileCb);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &wctx);
        curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
        curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS, CURLPROTO_HTTPS);
        curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, CURLPROTO_HTTPS);
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 3L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 12L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 512L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 25L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 300L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &pctx);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, curlXferCb);

        auto resetFile = [&]() {
            if (wctx.file) {
                std::rewind(wctx.file);
                wctx.written = 0;
                wctx.writeError = false;
            }
        };

        CURLcode rc = switchu::tls::perform(
            curl, url, switchu::tls::kHomeCerts, resetFile,
            [&st]() { return st->stop.load(std::memory_order_relaxed) || st->cancel.load(std::memory_order_relaxed); });
        long code = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
        if (ownedHere) curl_easy_cleanup(curl);

        const bool flushOk = (std::fflush(fp) == 0);
        const bool closeOk = (std::fclose(fp) == 0);

        if (st->stop.load(std::memory_order_acquire) || st->cancel.load(std::memory_order_acquire)) {
            fs::remove(dstPath, ec);
            outErr = "Загрузка отменена.";
            return false;
        }

        if (rc == CURLE_OK && code >= 200 && code < 300 && !wctx.writeError && flushOk && closeOk && wctx.written > 64) {
            return true;
        }

        fs::remove(dstPath, ec);
        if (wctx.writeError || !flushOk || !closeOk) {
            outErr = "Ошибка записи на microSD при загрузке.";
            return false;
        }
        outErr = (rc != CURLE_OK)
               ? (std::string("Ошибка загрузки (") + std::to_string(static_cast<int>(rc)) + ").")
               : ("Загрузка пакета: HTTP " + std::to_string(code) + ".");
    }
    return false;
}

bool HbUpdaterService::validateAndExtractZip(const std::shared_ptr<State>& st,
                                             const std::string& zipPath, const HbPackageInfo& pkg,
                                             float progStart, float progSpan, std::string& outErr) {
    outErr.clear();
    unzFile uf = unzOpen64(zipPath.c_str());
    if (!uf) {
        outErr = "Неверный или повреждённый архив ZIP.";
        return false;
    }

    if (unzGoToFirstFile(uf) != UNZ_OK) {
        unzClose(uf);
        outErr = "Пустой архив ZIP.";
        return false;
    }

    struct PlannedEntry {
        std::string relPath;
        bool isNro = false;
    };
    std::vector<PlannedEntry> plan;
    std::unordered_set<std::string> seenLowerRel;
    int nroCount = 0;
    uint64_t totalUncompressed = 0;

    // Pass 1: Strict safety validation, duplicate rejection, NRO0 magic & total uncompressed size (H-20).
    do {
        unz_file_info64 fi{};
        char nameBuf[512]{};
        if (unzGetCurrentFileInfo64(uf, &fi, nameBuf, sizeof(nameBuf) - 1, nullptr, 0, nullptr, 0) != UNZ_OK) {
            unzClose(uf);
            outErr = "Повреждена запись каталога ZIP.";
            return false;
        }
        std::string norm;
        if (!isSafeZipRelPath(nameBuf, norm)) {
            unzClose(uf);
            outErr = "Заблокирован небезопасный путь в ZIP.";
            return false;
        }
        if (norm.back() == '/') continue; // Directory entry
        if (isRootAppStoreMetadata(norm)) continue;

        if (!isSafeExtractDestination(norm)) {
            unzClose(uf);
            outErr = "Путь назначения в ZIP защищён: " + norm;
            return false;
        }

        if (!seenLowerRel.insert(toLowerAscii(norm)).second) {
            unzClose(uf);
            outErr = "Повторяющаяся запись в ZIP пакета.";
            return false;
        }

        const bool isNro = endsWithCI(norm, ".nro");
        if (isNro) {
            ++nroCount;
            if (fi.uncompressed_size < sizeof(NroStart) + sizeof(NroHeader)) {
                unzClose(uf);
                outErr = "Файл NRO слишком мал.";
                return false;
            }
            if (unzOpenCurrentFile(uf) != UNZ_OK) {
                unzClose(uf);
                outErr = "Не удалось проверить NRO в ZIP.";
                return false;
            }
            uint8_t head[sizeof(NroStart) + sizeof(NroHeader)]{};
            size_t got = 0;
            while (got < sizeof(head)) {
                const int r = unzReadCurrentFile(uf, head + got, static_cast<unsigned>(sizeof(head) - got));
                if (r <= 0) break;
                got += static_cast<size_t>(r);
            }
            unzCloseCurrentFile(uf);
            if (got < sizeof(head)) {
                unzClose(uf);
                outErr = "Неполный заголовок NRO в ZIP.";
                return false;
            }
            NroHeader nroHdr{};
            std::memcpy(&nroHdr, head + sizeof(NroStart), sizeof(nroHdr));
            if (nroHdr.magic != NROHEADER_MAGIC) {
                unzClose(uf);
                outErr = "Неверная сигнатура NRO0 в архиве.";
                return false;
            }
        }

        totalUncompressed += static_cast<uint64_t>(fi.uncompressed_size);
        plan.push_back({std::move(norm), isNro});
    } while (unzGoToNextFile(uf) == UNZ_OK);

    if (plan.empty() || nroCount == 0) {
        unzClose(uf);
        outErr = "В ZIP нет корректного приложения .nro.";
        return false;
    }

    // H-20: Verify total uncompressed payload fits on microSD with headroom before staging!
    struct statvfs vfs{};
    if (statvfs("sdmc:/", &vfs) == 0) {
        const uint64_t freeBytes = static_cast<uint64_t>(vfs.f_bavail) * static_cast<uint64_t>(vfs.f_frsize);
        const uint64_t needBytes = totalUncompressed + (16ULL * 1024ULL * 1024ULL);
        if (freeBytes < needBytes) {
            unzClose(uf);
            outErr = "Недостаточно места на microSD для распаковки.";
            return false;
        }
    }

    // If this is a single-NRO package and user has it installed at a custom /switch/... path,
    // update their actual installed .nro in-place rather than creating a duplicate!
    const bool singleNroInPlace = (plan.size() == 1 && plan[0].isNro &&
                                   startsWithCI(pkg.installedPath, "sdmc:/switch/") &&
                                   endsWithCI(pkg.installedPath, ".nro") &&
                                   !isProtectedApp(pkg.pkgName, pkg.installedPath));

    // Pass 2: Stage ALL files to .hbupd.tmp and verify EVERY CRC32 + NRO0 BEFORE touching any live file!
    struct StagedFile {
        std::string tmpPath;
        std::string dstPath;
        std::string bakPath;
        bool hadOriginal = false;
        bool backedUp = false;
        bool promoted = false;
    };
    std::vector<StagedFile> staged;
    staged.reserve(plan.size());

    if (unzGoToFirstFile(uf) != UNZ_OK) {
        unzClose(uf);
        outErr = "Не удалось вернуться в начало ZIP.";
        return false;
    }

    std::vector<uint8_t> buf(64 * 1024);
    size_t doneCount = 0;
    bool stageOk = true;

    do {
        if (st->stop.load(std::memory_order_acquire) || st->cancel.load(std::memory_order_acquire)) {
            stageOk = false;
            outErr = "Обновление отменено.";
            break;
        }
        unz_file_info64 fi{};
        char nameBuf[512]{};
        if (unzGetCurrentFileInfo64(uf, &fi, nameBuf, sizeof(nameBuf) - 1, nullptr, 0, nullptr, 0) != UNZ_OK) {
            stageOk = false;
            outErr = "Ошибка чтения записи ZIP.";
            break;
        }
        std::string norm;
        if (!isSafeZipRelPath(nameBuf, norm) || norm.back() == '/' || isRootAppStoreMetadata(norm)) {
            continue;
        }

        const bool isNro = endsWithCI(norm, ".nro");
        const std::string dstPath = singleNroInPlace ? pkg.installedPath : ("sdmc:/" + norm);
        const std::string tmpPath = dstPath + ".hbupd.tmp";
        const std::string bakPath = dstPath + ".hbupd.bak";

        std::error_code ec;
        fs::create_directories(fs::path(dstPath).parent_path(), ec);
        fs::remove(tmpPath, ec);

        if (unzOpenCurrentFile(uf) != UNZ_OK) {
            stageOk = false;
            outErr = "Не удалось открыть запись ZIP.";
            break;
        }

        FILE* out = std::fopen(tmpPath.c_str(), "wb");
        if (!out) {
            unzCloseCurrentFile(uf);
            stageOk = false;
            outErr = "Не удалось создать временный файл на SD.";
            break;
        }

        bool fileOk = true;
        while (true) {
            if (st->stop.load(std::memory_order_acquire) || st->cancel.load(std::memory_order_acquire)) {
                fileOk = false;
                outErr = "Обновление отменено.";
                break;
            }
            const int n = unzReadCurrentFile(uf, buf.data(), static_cast<unsigned>(buf.size()));
            if (n < 0) {
                fileOk = false;
                outErr = "Ошибка распаковки ZIP.";
                break;
            }
            if (n == 0) break;
            if (std::fwrite(buf.data(), 1, static_cast<size_t>(n), out) != static_cast<size_t>(n)) {
                fileOk = false;
                outErr = "Ошибка записи на microSD при распаковке.";
                break;
            }
        }

        const bool flushOk = (std::fflush(out) == 0);
        const bool closeOk = (std::fclose(out) == 0);
        const int crcRes = unzCloseCurrentFile(uf);

        if (!fileOk || !flushOk || !closeOk || crcRes != UNZ_OK) {
            fs::remove(tmpPath, ec);
            stageOk = false;
            if (outErr.empty()) {
                outErr = (crcRes != UNZ_OK) ? "Не совпадает CRC32 в ZIP." : "Ошибка записи на SD.";
            }
            break;
        }

        if (isNro && !verifyNroFileMagic(tmpPath)) {
            fs::remove(tmpPath, ec);
            stageOk = false;
            outErr = "Распакованный NRO не прошёл проверку NRO0.";
            break;
        }

        staged.push_back(StagedFile{tmpPath, dstPath, bakPath, false, false, false});
        ++doneCount;
        const float frac = static_cast<float>(doneCount) / static_cast<float>(std::max<size_t>(1, plan.size()));
        setProgress(st, progStart + frac * progSpan * 0.85f, "Подготовка: " + pkg.title + "...");
    } while (unzGoToNextFile(uf) == UNZ_OK);

    unzClose(uf);

    // If any file failed staging, CRC32, or cancel, delete ALL .hbupd.tmp; ZERO live files modified!
    if (!stageOk || staged.size() != plan.size()) {
        std::error_code ec;
        for (const auto& sf : staged) {
            fs::remove(sf.tmpPath, ec);
            ec.clear();
        }
        if (outErr.empty()) outErr = "Пакет распакован не полностью.";
        return false;
    }

    // Pass 3: Atomic .hbupd.bak backup + promote + checked commitSdCard() with FULL rollback (H-20).
    struct CriticalGuard {
        std::atomic<bool>& flag;
        explicit CriticalGuard(std::atomic<bool>& f) : flag(f) { flag.store(true, std::memory_order_release); }
        ~CriticalGuard() { flag.store(false, std::memory_order_release); }
    } critGuard(st->inCriticalSdCommit);

    setProgress(st, progStart + progSpan * 0.90f, "Установка: " + pkg.title + "...");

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
                fs::rename(it->bakPath, it->dstPath, rbEc);
                rbEc.clear();
            }
        }
        switchu::commitSdCard("hb_updater_rollback");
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
        outErr += " (изменения отменены).";
        return false;
    }

    writePackageInfoMarker(pkg);

    // Commit live promoted files FIRST while .hbupd.bak backups still exist; roll back if commit fails!
    if (!switchu::commitSdCard("hb_updater_install")) {
        rollbackAll();
        outErr = "Ошибка записи на microSD (изменения отменены).";
        return false;
    }

    for (const auto& sf : staged) {
        if (sf.backedUp) {
            std::error_code ec;
            fs::remove(sf.bakPath, ec);
        }
    }
    switchu::commitSdCard("hb_updater_cleanup");
    return true;
}

bool HbUpdaterService::writePackageInfoMarker(const HbPackageInfo& pkg) {
    if (!isSafePkgName(pkg.pkgName)) return false;
    const fs::path pkgDir = fs::path("sdmc:/switch/appstore/.get/packages") / pkg.pkgName;
    const fs::path infoPath = pkgDir / "info.json";

    nlohmann::json j = nlohmann::json::object();
    std::error_code ec;
    if (fs::is_regular_file(infoPath, ec) && !ec) {
        std::ifstream in(infoPath);
        if (in.is_open()) {
            try {
                nlohmann::json existing;
                in >> existing;
                if (existing.is_object()) j = std::move(existing);
            } catch (...) {}
        }
    }

    j["title"] = pkg.title;
    j["author"] = pkg.author;
    j["category"] = pkg.category;
    j["version"] = pkg.remoteVersion;
    j["description"] = pkg.description;
    j["changelog"] = pkg.changelog;
    j["updated"] = pkg.updated;
    if (!pkg.repoBinary.empty()) {
        j["binary"] = "/" + pkg.repoBinary;
    }

    std::string serialized;
    try {
        serialized = j.dump(2, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
    } catch (...) {
        return false;
    }
    return writeFileAtomicBytes(infoPath.string(), serialized.data(), serialized.size());
}

bool HbUpdaterService::runUpdateSingle(const std::shared_ptr<State>& st, void* curlHandle,
                                       const std::string& pkgName, float progStart, float progSpan) {
    if (!isSafePkgName(pkgName)) {
        setError(st, "Неверное имя пакета.");
        return false;
    }

    HbPackageInfo target;
    bool found = false;
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        for (const auto& p : st->packages) {
            if (p.pkgName == pkgName) {
                target = p;
                found = true;
                break;
            }
        }
    }

    if (!found) {
        setError(st, "Пакет Homebrew не найден: " + pkgName);
        return false;
    }
    if (!isSafePkgName(target.pkgName)) {
        setError(st, "Небезопасное имя пакета.");
        return false;
    }
    if (target.isProtected || isProtectedApp(target.pkgName, target.installedPath)) {
        setError(st, target.title + " — защищённое системное приложение.");
        return false;
    }

    const std::string zipPart = "sdmc:/switch/ChrysalisNX/cache/hb_upd_" + target.pkgName + ".zip.part";
    std::string err;

    setProgress(st, progStart, "Загрузка: " + target.title + "...");
    if (!downloadZip(st, curlHandle, target.pkgName, zipPart, progStart, progSpan * 0.70f, err)) {
        {
            std::lock_guard<std::mutex> lk(st->mutex);
            for (auto& p : st->packages) {
                if (p.pkgName == target.pkgName) {
                    p.lastError = err;
                    break;
                }
            }
        }
        setError(st, err);
        return false;
    }

    setProgress(st, progStart + progSpan * 0.72f, "Проверка: " + target.title + "...");
    const bool ok = validateAndExtractZip(st, zipPart, target, progStart + progSpan * 0.72f, progSpan * 0.28f, err);
    std::error_code ec;
    fs::remove(zipPart, ec);

    if (!ok) {
        {
            std::lock_guard<std::mutex> lk(st->mutex);
            for (auto& p : st->packages) {
                if (p.pkgName == target.pkgName) {
                    p.lastError = err;
                    break;
                }
            }
        }
        setError(st, err);
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(st->mutex);
        for (auto& p : st->packages) {
            if (p.pkgName == target.pkgName) {
                p.installedVersion = p.remoteVersion;
                p.updateAvailable = false;
                p.updatedThisSession = true;
                p.lastError.clear();
                break;
            }
        }
    }
    setProgress(st, progStart + progSpan, "Обновлено: " + target.title + " до " + target.remoteVersion);
    return true;
}

void HbUpdaterService::runUpdateAll(const std::shared_ptr<State>& st, void* curlHandle) {
    std::vector<std::string> targets;
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        for (const auto& p : st->packages) {
            if (p.updateAvailable && !p.isProtected && isSafePkgName(p.pkgName)) {
                targets.push_back(p.pkgName);
            }
        }
    }

    if (targets.empty()) {
        setProgress(st, 100.f, "Нет обновлений Homebrew");
        return;
    }

    const float slice = 100.f / static_cast<float>(targets.size());
    int succeeded = 0;
    int failed = 0;
    for (size_t i = 0; i < targets.size(); ++i) {
        if (st->stop.load(std::memory_order_acquire) || st->cancel.load(std::memory_order_acquire)) {
            setProgress(st, static_cast<float>(i) * slice, "Обновление всех пакетов отменено");
            return;
        }
        if (runUpdateSingle(st, curlHandle, targets[i], static_cast<float>(i) * slice, slice)) {
            ++succeeded;
        } else {
            ++failed;
        }
    }

    if (failed == 0) {
        setProgress(st, 100.f, "Обновлено: " + std::to_string(succeeded) +
                               countForm(succeeded, " приложение", " приложения", " приложений"));
    } else {
        setProgress(st, 100.f, "Обновлено: " + std::to_string(succeeded) + ", ошибок: " + std::to_string(failed));
    }
}

} // namespace chrysalis
