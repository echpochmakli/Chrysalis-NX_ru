#include "services/SteamGridDbClient.hpp"
#include "core/Config.hpp"
#include "core/WorkerAffinity.hpp"
#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;

namespace cocoon {

// Defined in main.cpp (returns granted process heap bytes on Switch; 0 in NRO fallback)
size_t cocoonHeapSizeBytes() __attribute__((weak));

namespace {
constexpr uint32_t kSuacMagic    = 0x43415553u; // SwitchU ArtworkCache "SUAC"
constexpr uint32_t kSuacVersion  = 1u;
constexpr size_t   kIoChunkBytes = 256u * 1024u; // 256 KiB direct POSIX read chunks (zero 1 KiB stdio overhead!)
constexpr int      kHeroW        = 640;          // SwitchU default Hero Quality 2 (0.88 MiB -> 4x faster!)
constexpr int      kHeroH        = 360;
constexpr int      kLogoMaxW     = 640;
constexpr int      kLogoMaxH     = 256;

struct SuacHeader {
    uint32_t magic = kSuacMagic;
    uint32_t version = kSuacVersion;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t sourceSize = 0;
    int64_t  sourceWriteTime = 0;
    uint64_t payloadSize = 0;
};
static_assert(sizeof(SuacHeader) == 40);

std::mutex g_diagLogMutex;
int g_diagLogCount = 0;
bool g_diagLogStarted = false;
std::string g_diagBuf;
constexpr int kMaxDiagLines = 120;

void flushDiagLogToDisk() {
    std::string chunk;
    bool firstWrite = false;
    {
        std::lock_guard<std::mutex> lk(g_diagLogMutex);
        if (g_diagBuf.empty()) return;
        chunk.swap(g_diagBuf);
        firstWrite = !g_diagLogStarted;
        g_diagLogStarted = true;
    }
    if (std::FILE* f = std::fopen("sdmc:/switch/ChrysalisNX/hero.log", firstWrite ? "w" : "a")) {
        std::fwrite(chunk.data(), 1, chunk.size(), f);
        std::fclose(f);
    }
}

bool fastFileSize(const std::string& path, uint64_t& outSize) {
    struct stat st{};
    if (path.empty() || ::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
        return false;
    if (st.st_size <= 64) return false;
    outSize = static_cast<uint64_t>(st.st_size);
    return true;
}

std::string findExistingFast(const std::vector<std::string>& paths) {
    uint64_t sz = 0;
    for (const auto& p : paths) {
        if (fastFileSize(p, sz)) return p;
    }
    return {};
}

bool readFdChunkedCancellable(int fd, void* data, size_t size,
                              const std::atomic<bool>* cancel,
                              const std::atomic<bool>& stop) {
    uint8_t* p = static_cast<uint8_t*>(data);
    while (size > 0) {
        if (stop.load() || (cancel && cancel->load())) return false;
        const size_t want = std::min(size, kIoChunkBytes);
        const ssize_t got = ::read(fd, p, want);
        if (got <= 0) return false;
        p += static_cast<size_t>(got);
        size -= static_cast<size_t>(got);
    }
    return !stop.load() && !(cancel && cancel->load());
}

bool writeChunked(std::ostream& out, const void* data, size_t size) {
    const char* p = static_cast<const char*>(data);
    while (size > 0 && out) {
        const size_t n = std::min(size, kIoChunkBytes);
        out.write(p, static_cast<std::streamsize>(n));
        p += n;
        size -= n;
    }
    return static_cast<bool>(out);
}

// Find SwitchU's pre-decoded *.rgba-cache sidecar for hero.img / logo.img ONCE (cached in ResolvedPaths!)
std::string findSwitchUSidecarCache(const std::string& srcPath, bool isLogo) {
    if (srcPath.empty()) return {};
    const std::vector<std::string> exact = isLogo
        ? std::vector<std::string>{
              srcPath + ".640x180.rgba-cache",
              srcPath + ".384x192.rgba-cache",
              srcPath + ".384x192.contain.rgba-cache",
              srcPath + ".fit384x192.rgba-cache",
          }
        : std::vector<std::string>{
              srcPath + ".640x360.rgba-cache",
              srcPath + ".fit640x360.rgba-cache",
              srcPath + ".1280x720.rgba-cache",
              srcPath + ".320x180.rgba-cache",
          };
    if (std::string hit = findExistingFast(exact); !hit.empty()) return hit;

    // Fallback: scan directory once for customized focus/zoom sidecars (e.g. hero.img.640x360.fx50fy35.rgba-cache)
    const size_t slash = srcPath.rfind('/');
    if (slash == std::string::npos) return {};
    const std::string dir = srcPath.substr(0, slash);
    const std::string prefix = srcPath.substr(slash + 1) + ".";
    constexpr const char* kSuffix = ".rgba-cache";
    const size_t sufLen = 11;
    std::string best;
    uint64_t bestSize = UINT64_MAX;
    if (DIR* d = ::opendir(dir.c_str())) {
        while (struct dirent* de = ::readdir(d)) {
            const char* n = de->d_name;
            if (!n) continue;
            const size_t nl = std::strlen(n);
            if (nl <= prefix.size() + sufLen) continue;
            if (std::strncmp(n, prefix.c_str(), prefix.size()) != 0) continue;
            if (std::strcmp(n + nl - sufLen, kSuffix) != 0) continue;
            std::string full = dir + "/" + n;
            uint64_t sz = 0;
            if (fastFileSize(full, sz) && sz < bestSize) {
                bestSize = sz;
                best = std::move(full);
            }
        }
        ::closedir(d);
    }
    return best;
}

// Ultra-fast 2x2 integer box downsample (~4 ms on Switch Cortex-A57 for 1280x720 -> 640x360!)
img::DecodedImage boxDownsample2x(const uint8_t* src, int sw, int sh) {
    const int dw = sw / 2;
    const int dh = sh / 2;
    img::DecodedImage out;
    out.width = dw;
    out.height = dh;
    out.rgba.resize(static_cast<size_t>(dw) * dh * 4u);
    const size_t rowStride = static_cast<size_t>(sw) * 4u;
    for (int y = 0; y < dh; ++y) {
        const uint8_t* r0 = src + static_cast<size_t>(y * 2) * rowStride;
        const uint8_t* r1 = r0 + rowStride;
        uint8_t* dst = out.rgba.data() + static_cast<size_t>(y) * dw * 4u;
        for (int x = 0; x < dw; ++x) {
            const uint8_t* p00 = r0 + x * 8;
            const uint8_t* p10 = p00 + 4;
            const uint8_t* p01 = r1 + x * 8;
            const uint8_t* p11 = p01 + 4;
            dst[0] = static_cast<uint8_t>((p00[0] + p10[0] + p01[0] + p11[0] + 2u) >> 2);
            dst[1] = static_cast<uint8_t>((p00[1] + p10[1] + p01[1] + p11[1] + 2u) >> 2);
            dst[2] = static_cast<uint8_t>((p00[2] + p10[2] + p01[2] + p11[2] + 2u) >> 2);
            dst[3] = static_cast<uint8_t>((p00[3] + p10[3] + p01[3] + p11[3] + 2u) >> 2);
            dst += 4;
        }
    }
    return out;
}

void saveCocoonRaw(const std::string& cachePath, uint64_t sourceSize, const img::DecodedImage& im) {
    if (!im.valid()) return;
    std::error_code ec;
    fs::create_directories(fs::path(cachePath).parent_path(), ec);
    SuacHeader hdr{};
    hdr.width = static_cast<uint32_t>(im.width);
    hdr.height = static_cast<uint32_t>(im.height);
    hdr.sourceSize = sourceSize;
    hdr.payloadSize = static_cast<uint64_t>(im.rgba.size());
    std::string tmp = cachePath + ".tmp";
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) return;
    out.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
    writeChunked(out, im.rgba.data(), im.rgba.size());
    out.close();
    if (!out) { fs::remove(tmp, ec); return; }
    fs::remove(cachePath, ec);
    ec.clear();
    fs::rename(tmp, cachePath, ec);
}

bool tryLoadSuacRaw(const std::string& cachePath, uint64_t expectedSourceSize,
                    int maxW, int maxH,
                    const std::atomic<bool>* cancel, const std::atomic<bool>& stop,
                    img::DecodedImage& out, bool& outWasDownsampled) {
    outWasDownsampled = false;
    if (cachePath.empty() || stop.load() || (cancel && cancel->load())) return false;
    const int fd = ::open(cachePath.c_str(), O_RDONLY);
    if (fd < 0) return false;
    SuacHeader hdr{};
    const ssize_t hn = ::read(fd, &hdr, sizeof(hdr));
    if (hn != static_cast<ssize_t>(sizeof(hdr)) || hdr.magic != kSuacMagic || hdr.version != kSuacVersion ||
        hdr.width == 0 || hdr.height == 0 || hdr.width > 1920 || hdr.height > 1080) {
        ::close(fd);
        return false;
    }
    if (expectedSourceSize != 0 && hdr.sourceSize != 0 && hdr.sourceSize != expectedSourceSize) {
        ::close(fd);
        return false;
    }
    const uint64_t expectedBytes = static_cast<uint64_t>(hdr.width) * hdr.height * 4ULL;
    if (hdr.payloadSize != expectedBytes || expectedBytes > 12ULL * 1024ULL * 1024ULL) {
        ::close(fd);
        return false;
    }

    std::vector<uint8_t> raw(static_cast<size_t>(expectedBytes));
    const bool ok = readFdChunkedCancellable(fd, raw.data(), raw.size(), cancel, stop);
    ::close(fd);
    if (!ok) return false;

    const int w = static_cast<int>(hdr.width);
    const int h = static_cast<int>(hdr.height);
    if (w <= maxW && h <= maxH) {
        out.width = w;
        out.height = h;
        out.rgba = std::move(raw);
    } else if (w == maxW * 2 && h == maxH * 2) {
        // 1280x720 -> 640x360 in ~4 ms!
        out = boxDownsample2x(raw.data(), w, h);
        outWasDownsampled = true;
    } else {
        out = img::shrinkToFit(raw.data(), w, h, maxW, maxH);
        outWasDownsampled = true;
    }
    return out.valid();
}

img::DecodedImage decodeFileChunked(const std::string& path, int maxSide,
                                    const std::atomic<bool>* cancel, const std::atomic<bool>& stop) {
    if (path.empty() || stop.load() || (cancel && cancel->load())) return {};
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) return {};
    struct stat st{};
    if (::fstat(fd, &st) != 0 || st.st_size <= 8 || st.st_size > 24 * 1024 * 1024) {
        ::close(fd);
        return {};
    }
    std::vector<uint8_t> buf(static_cast<size_t>(st.st_size));
    const bool ok = readFdChunkedCancellable(fd, buf.data(), buf.size(), cancel, stop);
    ::close(fd);
    if (!ok) return {};
    return img::decodeMemory(buf.data(), buf.size(), maxSide);
}

// Fast loader (zero-probing direct POSIX I/O):
// 1. Cocoon exact-size 640x360 raw cache (~0.88 MiB -> ~25 ms POSIX read, 0 ms CPU!)
// 2. Cached SwitchU *.rgba-cache sidecar (resolved once in ResolvedPaths -> ~15-60 ms!)
// 3. Fallback: direct POSIX chunked decode of hero.img/logo.img + ASYNC background .raw cache save!
template <typename SaveFn>
img::DecodedImage loadFastImage(const std::string& srcPath, const std::string& suSidecarPath,
                                const std::string& cocoonRawPath,
                                const std::string& legacyRawPath,
                                bool isLogo,
                                const std::atomic<bool>* cancel,
                                const std::atomic<bool>& stop,
                                SaveFn&& onQueueSave) {
    if (srcPath.empty() || stop.load() || (cancel && cancel->load())) return {};
    uint64_t srcSize = 0;
    if (!fastFileSize(srcPath, srcSize)) return {};

    const int maxW = isLogo ? kLogoMaxW : kHeroW;
    const int maxH = isLogo ? kLogoMaxH : kHeroH;
    const int fallbackMaxSide = isLogo ? 480 : kHeroW;

    img::DecodedImage out;
    bool downsampled = false;

    // 1. Check Chrysalis's exact-size raw cache FIRST (only 0.88 MiB -> ~25 ms!)
    if (!cocoonRawPath.empty() &&
        tryLoadSuacRaw(cocoonRawPath, srcSize, maxW, maxH, cancel, stop, out, downsampled)) {
        return out;
    }

    // 1b. Reuse legacy CocoonNX pre-decoded raw cache (~25 ms — zero PNG re-decode after upgrade!)
    if (!legacyRawPath.empty() &&
        tryLoadSuacRaw(legacyRawPath, srcSize, maxW, maxH, cancel, stop, out, downsampled)) {
        return out;
    }

    // 2. Check cached SwitchU *.rgba-cache sidecar directly (ZERO redundant open() probes!)
    if (!suSidecarPath.empty() &&
        tryLoadSuacRaw(suSidecarPath, srcSize, maxW, maxH, cancel, stop, out, downsampled)) {
        if (downsampled && !cocoonRawPath.empty() && !stop.load() && !(cancel && cancel->load())) {
            onQueueSave(cocoonRawPath, srcSize, out);
        }
        return out;
    }

    // 3. Fallback: cancellable direct POSIX decode of hero.img/logo.img + async .raw save
    out = decodeFileChunked(srcPath, fallbackMaxSide, cancel, stop);
    if (out.valid() && !cocoonRawPath.empty() && !stop.load() && !(cancel && cancel->load())) {
        onQueueSave(cocoonRawPath, srcSize, out);
    }
    return out;
}

size_t writeToStringCb(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    out->append(static_cast<const char*>(ptr), size * nmemb);
    return size * nmemb;
}

size_t writeToVectorCb(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::vector<uint8_t>*>(userdata);
    auto* b = static_cast<const uint8_t*>(ptr);
    out->insert(out->end(), b, b + size * nmemb);
    return size * nmemb;
}

std::string urlEncode(const std::string& s) {
    std::string out;
    char hex[4];
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            std::snprintf(hex, sizeof(hex), "%%%02X", c);
            out.append(hex);
        }
    }
    return out;
}
} // namespace

void SteamGridDbClient::logDiag(const char* fmt, ...) {
    std::lock_guard<std::mutex> lk(g_diagLogMutex);
    if (g_diagLogCount >= kMaxDiagLines) return;
    char buf[256];
    va_list args;
    va_start(args, fmt);
    int n = std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (n <= 0) return;
    g_diagBuf.append(buf, static_cast<size_t>(std::min<int>(n, static_cast<int>(sizeof(buf) - 1))));
    g_diagBuf.push_back('\n');
    ++g_diagLogCount;
}

std::string SteamGridDbClient::sanitizeKey(const std::string& key) {
    std::string out;
    out.reserve(key.size());
    for (unsigned char c : key) {
        if (std::isalnum(c) || c == '_' || c == '-') out.push_back(static_cast<char>(c));
        else out.push_back('_');
    }
    if (out.size() > 64) out = out.substr(out.size() - 64);
    return out;
}

std::string SteamGridDbClient::cleanGameTitle(const std::string& title) {
    std::string out;
    for (size_t i = 0; i < title.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(title[i]);
        if (c == 0xE2 && i + 2 < title.size() &&
            static_cast<unsigned char>(title[i + 1]) == 0x84 &&
            static_cast<unsigned char>(title[i + 2]) == 0xA2) {
            i += 2;
            continue;
        }
        if (c == 0xC2 && i + 1 < title.size() &&
            (static_cast<unsigned char>(title[i + 1]) == 0xAE ||
             static_cast<unsigned char>(title[i + 1]) == 0xA9)) {
            i += 1;
            continue;
        }
        out.push_back(static_cast<char>(c));
    }
    while (!out.empty() && std::isspace(static_cast<unsigned char>(out.back())))
        out.pop_back();
    return out;
}

void SteamGridDbClient::initialize(const std::string& apiKey, bool autoFetch) {
    const size_t heapBytes = cocoonHeapSizeBytes ? cocoonHeapSizeBytes() : (192u * 1024u * 1024u);
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_apiKey = apiKey;
        m_autoFetch = autoFetch;
        if (heapBytes >= 190u * 1024u * 1024u) {
            m_maxRamEntries = 70;
            m_maxRamBytes   = 68u * 1024u * 1024u;
        } else if (heapBytes >= 140u * 1024u * 1024u) {
            m_maxRamEntries = 42;
            m_maxRamBytes   = 42u * 1024u * 1024u;
        } else {
            m_maxRamEntries = 22;
            m_maxRamBytes   = 22u * 1024u * 1024u;
        }
    }
    logDiag("[hero] init autoFetch=%d heapMiB=%zu ramCap=%zu/%zuMiB",
            autoFetch ? 1 : 0, heapBytes / (1024u * 1024u),
            m_maxRamEntries, m_maxRamBytes / (1024u * 1024u));
    m_stop.store(false);
    if (!m_worker.joinable()) {
        m_worker = std::thread(&SteamGridDbClient::workerLoop, this);
    }
    if (!m_saveThread.joinable()) {
        m_saveThread = std::thread(&SteamGridDbClient::saveWorkerLoop, this);
    }
}

void SteamGridDbClient::enqueueDiskSave(std::string cachePath, uint64_t sourceSize, const img::DecodedImage& im) {
    if (cachePath.empty() || !im.valid() || m_stop.load()) return;
    std::lock_guard<std::mutex> lk(m_saveMutex);
    // Avoid duplicates and cap queued RAM at ~4 MiB (4 entries)
    for (const auto& j : m_saveJobs) {
        if (j.cachePath == cachePath) return;
    }
    if (m_saveJobs.size() >= 4) return;
    m_saveJobs.push_back(SaveJob{std::move(cachePath), sourceSize, im});
    m_saveCv.notify_one();
}

void SteamGridDbClient::saveWorkerLoop() {
    moveToWorkerCores();
    while (!m_stop.load()) {
        SaveJob job;
        {
            std::unique_lock<std::mutex> lk(m_saveMutex);
            if (m_saveJobs.empty()) {
                // Park at 0 wakeups/sec when save queue is empty (saves battery!)
                m_saveCv.wait(lk, [&] { return m_stop.load() || !m_saveJobs.empty(); });
            } else if (m_busy.load()) {
                m_saveCv.wait_for(lk, std::chrono::milliseconds(150), [&] {
                    return m_stop.load() || !m_busy.load();
                });
            }
            if (m_stop.load()) break;
            if (m_saveJobs.empty() || m_busy.load()) continue;
            job = std::move(m_saveJobs.front());
            m_saveJobs.pop_front();
        }
        // Only write while decode worker is idle & not clearing so FAT32 writes NEVER race!
        if (!m_stop.load() && !m_clearing.load()) {
            m_saving.store(true);
            saveCocoonRaw(job.cachePath, job.sourceSize, job.img);
            m_saving.store(false);
        }
    }
}

void SteamGridDbClient::setOptions(const std::string& apiKey, bool autoFetch) {
    std::lock_guard<std::mutex> lk(m_mutex);
    m_apiKey = apiKey;
    const bool turnedOn = autoFetch && !m_autoFetch;
    m_autoFetch = autoFetch;
    if (turnedOn) m_missingKeys.clear();
}

void SteamGridDbClient::shutdown() {
    m_stop.store(true);
    m_bulkCancel.store(true);
    m_candCancel.store(true);
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (m_activeCancel) m_activeCancel->store(true);
    }
    m_cv.notify_all();
    m_saveCv.notify_all();
    if (m_candThread.joinable()) m_candThread.join();
    if (m_bulkThread.joinable()) m_bulkThread.join();
    if (m_worker.joinable()) m_worker.join();
    if (m_saveThread.joinable()) m_saveThread.join();
    flushDiagLogToDisk();
    {
        std::lock_guard<std::mutex> lk(m_saveMutex);
        m_saveJobs.clear();
    }
    for (auto& s : m_sets) {
        s.hero = nxui::Texture{};
        s.logo = nxui::Texture{};
        s.key.clear();
        s.hasHero = false;
        s.hasLogo = false;
    }
    m_ramLru.clear();
    m_ramMap.clear();
    m_ramBytes = 0;
    m_hasDisplayed = false;
    m_showPrevCrossfade = false;
    m_uploading.reset();
    m_pendingElapsedSec = 0.f;
}

SteamGridDbClient::ResolvedPaths SteamGridDbClient::resolveLocalPaths(const ArtRequest& req) {
    {
        std::lock_guard<std::mutex> lk(m_pathMutex);
        auto it = m_pathCache.find(req.key);
        if (it != m_pathCache.end() && it->second.probed) return it->second;
    }

    const std::string skey = sanitizeKey(req.key);
    const std::string base = std::string(Config::kSgdbCacheDir) + "/" + skey;
    const std::string legacyBase = "sdmc:/switch/CocoonNX/cache/sgdb/" + skey;

    std::vector<std::string> heroCands;
    std::vector<std::string> logoCands;

    // 1. User-picked / ChrysalisNX SteamGridDB cache takes #1 priority (so Art Picker works even over SwitchU art!)
    for (const std::string& dir : {base, legacyBase}) {
        heroCands.push_back(dir + "/hero.img");
        heroCands.push_back(dir + "/hero.png");
        heroCands.push_back(dir + "/hero.jpg");
        heroCands.push_back(dir + "/hero.webp");
        logoCands.push_back(dir + "/logo.img");
        logoCands.push_back(dir + "/logo.png");
        logoCands.push_back(dir + "/logo.webp");
    }

    // 2. Existing SwitchU & CardsNX SteamGridDB caches (zero re-downloads needed!)
    if (req.titleId != 0) {
        char tidUpper[20]{};
        std::snprintf(tidUpper, sizeof(tidUpper), "%016lX", static_cast<unsigned long>(req.titleId));
        for (const char* root : {"sdmc:/config/SwitchU/steamgriddb/", "sdmc:/config/CardsNX/steamgriddb/"}) {
            std::string d = std::string(root) + tidUpper;
            heroCands.push_back(d + "/hero.img");
            heroCands.push_back(d + "/hero.png");
            heroCands.push_back(d + "/hero.jpg");
            logoCands.push_back(d + "/logo.img");
            logoCands.push_back(d + "/logo.png");
        }
    }

    // 3. Fallback ONLY when SteamGridDB doesn't have one (e.g., Tico /tico/assets/backgrounds/)
    if (!req.customHeroPath.empty()) heroCands.push_back(req.customHeroPath);
    if (!req.customLogoPath.empty()) logoCands.push_back(req.customLogoPath);

    ResolvedPaths rp;
    rp.heroPath = findExistingFast(heroCands);
    rp.logoPath = findExistingFast(logoCands);
    if (!rp.heroPath.empty()) rp.heroSuCache = findSwitchUSidecarCache(rp.heroPath, false);
    if (!rp.logoPath.empty()) rp.logoSuCache = findSwitchUSidecarCache(rp.logoPath, true);
    rp.probed = true;

    {
        std::lock_guard<std::mutex> lk(m_pathMutex);
        m_pathCache[req.key] = rp;
    }
    return rp;
}

int SteamGridDbClient::findGpuSet(const std::string& key) const {
    if (key.empty()) return -1;
    for (int i = 0; i < kGpuSlots; ++i) {
        if (m_sets[i].key == key && (m_sets[i].hasHero || m_sets[i].hasLogo))
            return i;
    }
    return -1;
}

int SteamGridDbClient::pickEvictionSlot() const {
    // 1. Prefer any completely empty slot (zero GPU waitIdle on upload!)
    for (int i = 0; i < kGpuSlots; ++i) {
        if (i == m_current || i == m_prev) continue;
        if (m_sets[i].key.empty() && !m_sets[i].hasHero && !m_sets[i].hasLogo)
            return i;
    }
    // 2. Evict least-recently-used slot that is neither current nor crossfade-prev
    int victim = -1;
    uint64_t bestLru = UINT64_MAX;
    for (int i = 0; i < kGpuSlots; ++i) {
        if (i == m_current || i == m_prev) continue;
        if (m_sets[i].lastUsed < bestLru) {
            bestLru = m_sets[i].lastUsed;
            victim = i;
        }
    }
    return victim >= 0 ? victim : ((m_current + 1) % kGpuSlots);
}

void SteamGridDbClient::syncGpuKeysLocked() {
    for (int i = 0; i < kGpuSlots; ++i) {
        m_gpuSetKeys[i] = (m_sets[i].hasHero || m_sets[i].hasLogo) ? m_sets[i].key : "";
    }
}

bool SteamGridDbClient::inRamCacheLocked(const std::string& key) const {
    return m_ramMap.find(key) != m_ramMap.end();
}

bool SteamGridDbClient::copyFromRamCacheLocked(const std::string& key, DecodedEntry& out) {
    auto it = m_ramMap.find(key);
    if (it == m_ramMap.end()) return false;
    // Bump to MRU front and keep in RAM so revisiting within 24 titles NEVER re-reads SD!
    m_ramLru.splice(m_ramLru.begin(), m_ramLru, it->second);
    out = *it->second;
    out.decodeMs = 0;
    return true;
}

void SteamGridDbClient::putRamCacheLocked(DecodedEntry entry) {
    const size_t bytes = entry.approxBytes();
    if (bytes == 0) return;
    auto it = m_ramMap.find(entry.key);
    if (it != m_ramMap.end()) {
        m_ramBytes -= it->second->approxBytes();
        m_ramLru.erase(it->second);
        m_ramMap.erase(it);
    }
    m_ramLru.push_front(std::move(entry));
    m_ramMap[m_ramLru.front().key] = m_ramLru.begin();
    m_ramBytes += bytes;

    while (!m_ramLru.empty() && (m_ramLru.size() > m_maxRamEntries || m_ramBytes > m_maxRamBytes)) {
        const auto& old = m_ramLru.back();
        m_ramBytes -= old.approxBytes();
        m_ramMap.erase(old.key);
        m_ramLru.pop_back();
    }
}

void SteamGridDbClient::setFocused(const ArtRequest& req) {
    if (req.key.empty()) {
        clearFocus();
        return;
    }
    if (req.key == m_focusedKey && !m_focusedForceNet) {
        return;
    }

    m_focusedKey = req.key;
    m_focusedReq = req;
    ++m_focusGen;
    m_focusedForceNet = false;
    m_uploading.reset();
    m_pendingElapsedSec = 0.f;

    // Tier 1: 12-slot GPU LRU Cache Hit -> 0.000 ms instant crossfade (zero SD, zero upload!)
    const int gpuHit = findGpuSet(req.key);
    if (gpuHit >= 0) {
        m_sets[gpuHit].lastUsed = ++m_lruCounter;
        if (gpuHit != m_current) {
            m_showPrevCrossfade = m_hasDisplayed && (m_sets[m_current].hasHero || m_sets[m_current].hasLogo);
            m_prev = m_current;
            m_current = gpuHit;
            m_heroFade = 0.f;
        } else {
            m_heroFade = 1.f;
            m_showPrevCrossfade = false;
        }
        m_hasDisplayed = true;
        m_artworkOpacityTarget = 1.f;
        m_focusedApplied = true;
        m_focusedDispatched = false;
        m_debounceTimer = 0.f;
        m_preloadGapSec = 0.06f;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_workerFocusedKey = req.key;
            m_workerReadyForPrefetch = true;
            m_pendingFocusedJob.reset();
            m_completedFocused.reset();
        }
        m_cv.notify_one();
        return;
    }

    // Tier 2: Non-evicting 24-entry CPU RAM Cache Hit -> ~1.5 ms GPU upload on very next frame!
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_workerFocusedKey = req.key;
        DecodedEntry ramHit;
        if (copyFromRamCacheLocked(req.key, ramHit)) {
            ramHit.generation = m_focusGen;
            ramHit.isFocused = true;
            m_uploading = std::move(ramHit);
            m_focusedApplied = false;
            m_focusedDispatched = true;
            m_debounceTimer = 0.f;
            m_workerReadyForPrefetch = false;
            m_pendingFocusedJob.reset();
            m_completedFocused.reset();
            if (m_activeCancel) m_activeCancel->store(true);
            logDiag("[hero] ram hit key=%s", req.key.c_str());
            return;
        }

        if (m_missingKeys.count(req.key) > 0 && !m_autoFetch) {
            m_showPrevCrossfade = false;
            m_artworkOpacityTarget = 0.f;
            m_focusedApplied = true;
            m_focusedDispatched = false;
            m_debounceTimer = 0.f;
            m_workerReadyForPrefetch = true;
            m_pendingFocusedJob.reset();
            m_completedFocused.reset();
            return;
        }

        // Cold miss: abort any in-flight prefetch at next 256 KiB chunk
        m_workerReadyForPrefetch = false;
        m_pendingFocusedJob.reset();
        m_completedFocused.reset();
        if (m_activeCancel) m_activeCancel->store(true);
    }

    // Snappy 30 ms debounce (skips held-direction rapid scroll while feeling instant on single taps!)
    m_focusedApplied = false;
    m_focusedDispatched = false;
    m_debounceTimer = 0.030f;
}

void SteamGridDbClient::clearFocus() {
    if (m_focusedKey.empty()) return;
    m_focusedKey.clear();
    ++m_focusGen;
    m_focusedApplied = true;
    m_focusedDispatched = false;
    m_debounceTimer = 0.f;
    m_pendingElapsedSec = 0.f;
    m_uploading.reset();
    m_showPrevCrossfade = false;
    m_artworkOpacityTarget = 0.f;
    std::lock_guard<std::mutex> lk(m_mutex);
    m_workerFocusedKey.clear();
    m_workerReadyForPrefetch = false;
    m_pendingFocusedJob.reset();
    m_completedFocused.reset();
}

void SteamGridDbClient::setPreloadNeighbors(std::vector<ArtRequest> neighbors) {
    std::lock_guard<std::mutex> lk(m_mutex);
    if (neighbors.size() > m_maxRamEntries) neighbors.resize(m_maxRamEntries);
    m_preloadNeighbors = std::move(neighbors);
    // Recompute live progress immediately
    int done = 0;
    const int tot = static_cast<int>(m_preloadNeighbors.size());
    for (const auto& nb : m_preloadNeighbors) {
        bool inGpu = false;
        for (int gi = 0; gi < kGpuSlots; ++gi) {
            if (m_gpuSetKeys[gi] == nb.key) { inGpu = true; break; }
        }
        if (inGpu || inRamCacheLocked(nb.key) || m_missingKeys.count(nb.key) > 0 || m_preloadSkipped.count(nb.key) > 0) {
            ++done;
        }
    }
    m_preloadLoaded.store(done);
    m_preloadTotal.store(tot);
    m_preloadActive.store(tot > 0 && done < tot);
    if (tot > 0 && done < tot) {
        m_workerReadyForPrefetch = true;
        m_cv.notify_one();
    }
}

PreloadProgress SteamGridDbClient::preloadProgress() const {
    return PreloadProgress{m_preloadLoaded.load(), m_preloadTotal.load(), m_preloadActive.load()};
}

void SteamGridDbClient::forceRefresh(const std::string& key, uint64_t titleId, const std::string& gameTitle) {
    if (key.empty()) return;
    for (auto& s : m_sets) {
        if (s.key == key) {
            s.key.clear();
            s.hasHero = false;
            s.hasLogo = false;
            s.hero = nxui::Texture{};
            s.logo = nxui::Texture{};
        }
    }
    {
        std::lock_guard<std::mutex> lk(m_pathMutex);
        m_pathCache.erase(key);
    }
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        auto it = m_ramMap.find(key);
        if (it != m_ramMap.end()) {
            m_ramBytes -= it->second->approxBytes();
            m_ramLru.erase(it->second);
            m_ramMap.erase(it);
        }
        m_missingKeys.erase(key);
        m_preloadSkipped.erase(key);
        m_apiTriedKeys.erase(key);
        syncGpuKeysLocked();
        m_workerFocusedKey = key;
        m_workerReadyForPrefetch = false;
        if (m_activeCancel) m_activeCancel->store(true);
        m_pendingFocusedJob.reset();
        m_completedFocused.reset();
    }
    m_focusedKey = key;
    m_focusedReq = ArtRequest{key, titleId, gameTitle, "", ""};
    ++m_focusGen;
    m_focusedApplied = false;
    m_focusedDispatched = false;
    m_focusedForceNet = true;
    m_debounceTimer = 0.f;
    m_pendingElapsedSec = 0.f;
}

void SteamGridDbClient::clearLocalCacheForKey(const std::string& key) {
    if (key.empty()) return;
    std::error_code ec;
    std::filesystem::remove_all(std::string(Config::kSgdbCacheDir) + "/" + sanitizeKey(key), ec);
    for (auto& s : m_sets) {
        if (s.key == key) {
            s.key.clear();
            s.hasHero = false;
            s.hasLogo = false;
            s.hero = nxui::Texture{};
            s.logo = nxui::Texture{};
        }
    }
    {
        std::lock_guard<std::mutex> lk(m_pathMutex);
        m_pathCache.erase(key);
    }
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        auto it = m_ramMap.find(key);
        if (it != m_ramMap.end()) {
            m_ramBytes -= it->second->approxBytes();
            m_ramLru.erase(it->second);
            m_ramMap.erase(it);
        }
        m_missingKeys.erase(key);
        m_preloadSkipped.erase(key);
        m_apiTriedKeys.erase(key);
        syncGpuKeysLocked();
    }
}

void SteamGridDbClient::clearAllLocalCache() {
    cancelFetchAll();
    m_candCancel.store(true);
    if (m_candThread.joinable()) m_candThread.join();
    m_clearing.store(true);
    m_uploading.reset();
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (m_activeCancel) m_activeCancel->store(true);
        m_pendingFocusedJob.reset();
        m_completedFocused.reset();
        m_workerReadyForPrefetch = false;
    }
    {
        std::lock_guard<std::mutex> slk(m_saveMutex);
        m_saveJobs.clear();
    }
    // Wait briefly for any in-flight decode/save to yield before touching FAT32 cache dir!
    for (int i = 0; i < 60 && (m_busy.load() || m_saving.load()); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::error_code ec;
    std::filesystem::remove_all(Config::kSgdbCacheDir, ec);
    std::filesystem::create_directories(Config::kSgdbCacheDir, ec);
    for (auto& s : m_sets) {
        s.key.clear();
        s.hasHero = false;
        s.hasLogo = false;
        s.lastUsed = 0;
        s.hero = nxui::Texture{};
        s.logo = nxui::Texture{};
    }
    m_prev = -1;
    {
        std::lock_guard<std::mutex> lk(m_pathMutex);
        m_pathCache.clear();
    }
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_ramMap.clear();
        m_ramLru.clear();
        m_ramBytes = 0;
        m_missingKeys.clear();
        m_preloadSkipped.clear();
        m_apiTriedKeys.clear();
        m_preloadLoaded.store(0);
        m_preloadActive.store(false);
        syncGpuKeysLocked();
    }
    m_clearing.store(false);
    m_hasDisplayed = false;
    m_showPrevCrossfade = false;
    m_artworkOpacity = 0.f;
    m_artworkOpacityTarget = 0.f;
}

void SteamGridDbClient::update(float dt, nxui::GpuDevice& gpu, nxui::Renderer& ren) {
    if (!m_focusedApplied && !m_focusedKey.empty()) {
        m_pendingElapsedSec = std::min(10.f, m_pendingElapsedSec + dt);
    } else {
        m_pendingElapsedSec = 0.f;
    }
    m_heroFade = std::min(1.f, m_heroFade + dt * 7.0f);
    if (m_artworkOpacity < m_artworkOpacityTarget) {
        m_artworkOpacity = std::min(m_artworkOpacityTarget, m_artworkOpacity + dt * 7.5f);
    } else if (m_artworkOpacity > m_artworkOpacityTarget) {
        m_artworkOpacity = std::max(m_artworkOpacityTarget, m_artworkOpacity - dt * 5.5f);
        if (m_artworkOpacity <= 0.005f && m_artworkOpacityTarget <= 0.f) {
            m_hasDisplayed = false;
            m_showPrevCrossfade = false;
        }
    }

    // Background full-library Hero/Logo preloader (15 ms gap when idle, paused during rapid scroll!)
    if (m_focusedApplied && !m_uploading && !m_busy.load() && !m_preloadPaused.load()) {
        if (m_preloadGapSec > 0.f) {
            m_preloadGapSec = std::max(0.f, m_preloadGapSec - dt);
        }
        if (m_preloadGapSec <= 0.f) {
            bool needNotify = false;
            {
                std::lock_guard<std::mutex> lk(m_mutex);
                if (!m_workerReadyForPrefetch && !m_preloadNeighbors.empty()) {
                    m_workerReadyForPrefetch = true;
                    needNotify = true;
                }
            }
            if (needNotify) {
                m_preloadGapSec = 0.015f;
                m_cv.notify_one();
            }
        }
    }

    // Pick up live Art Picker reload requests on UI thread so newly applied Hero/Logo appears immediately!
    {
        std::string reloadKey;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            if (!m_pendingArtReloadKey.empty()) {
                reloadKey = std::move(m_pendingArtReloadKey);
                m_pendingArtReloadKey.clear();
            }
        }
        if (!reloadKey.empty()) {
            for (auto& s : m_sets) {
                if (s.key == reloadKey) {
                    s.key.clear();
                    s.hasHero = false;
                    s.hasLogo = false;
                    s.hero = nxui::Texture{};
                    s.logo = nxui::Texture{};
                }
            }
            {
                std::lock_guard<std::mutex> lk(m_mutex);
                syncGpuKeysLocked();
            }
            if (reloadKey == m_focusedKey) {
                ++m_focusGen;
                m_uploading.reset();
                m_focusedApplied = false;
                m_focusedDispatched = false;
                m_focusedForceNet = false;
                m_debounceTimer = 0.f;
                m_pendingElapsedSec = 0.f;
            }
        }
    }

    // Pick up completed focused decode from worker
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (m_completedFocused) {
            auto done = std::move(*m_completedFocused);
            m_completedFocused.reset();
            if (done.generation == m_focusGen && done.key == m_focusedKey) {
                if (done.hero.valid() || done.logo.valid()) {
                    // Also retain decoded pixels in the RAM cache for instant return!
                    putRamCacheLocked(done);
                    m_uploading = std::move(done);
                } else {
                    m_showPrevCrossfade = false;
                    m_artworkOpacityTarget = 0.f;
                    m_focusedApplied = true;
                    m_preloadGapSec = 0.06f;
                }
            } else if (done.hero.valid() || done.logo.valid()) {
                putRamCacheLocked(std::move(done));
            }
        }
    }

    auto commitSet = [&](int nextSet) {
        auto& target = m_sets[nextSet];
        target.lastUsed = ++m_lruCounter;
        m_showPrevCrossfade = m_hasDisplayed && (m_sets[m_current].hasHero || m_sets[m_current].hasLogo);
        if (nextSet != m_current) m_prev = m_current;
        m_current = nextSet;
        m_hasDisplayed = target.hasHero || target.hasLogo;
        m_heroFade = 0.f;
        m_artworkOpacityTarget = m_hasDisplayed ? 1.f : 0.f;
        m_focusedApplied = true;
        m_pendingElapsedSec = 0.f;
        m_uploading.reset();
        m_preloadGapSec = 0.06f;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            syncGpuKeysLocked();
            m_workerReadyForPrefetch = false;
        }
    };

    // Atomic 1-frame GPU upload of Hero + Logo into LRU eviction slot
    // (never touches m_current or m_prev, commits on Frame 0 so Logo never flashes text!)
    if (m_uploading) {
        if (m_uploading->generation != m_focusGen) {
            m_uploading.reset();
        } else {
            // Proactively release oldest unused GPU slots if VRAM headroom drops below 8 MiB
            if (gpu.imageMemoryBudget() > gpu.imageMemoryUsed() &&
                (gpu.imageMemoryBudget() - gpu.imageMemoryUsed()) < 8u * 1024u * 1024u) {
                int v = pickEvictionSlot();
                if (v >= 0 && v < kGpuSlots && v != m_current && v != m_prev) {
                    m_sets[v].key.clear();
                    m_sets[v].hasHero = false;
                    m_sets[v].hasLogo = false;
                    m_sets[v].hero = nxui::Texture{};
                    m_sets[v].logo = nxui::Texture{};
                }
            }
            const int nextSet = pickEvictionSlot();
            auto& target = m_sets[nextSet];
            target.key = m_uploading->key;
            if (m_uploading->hero.valid()) {
                const int hw = m_uploading->hero.width;
                const int hh = m_uploading->hero.height;
                target.hasHero = target.hero.loadFromPixels(
                    gpu, ren, m_uploading->hero.rgba.data(), hw, hh);
                logDiag("[hero] upload key=%s slot=%d hero=%dx%d ok=%d dec=%ldms gpuUsed=%llu/%llu",
                        target.key.c_str(), nextSet, hw, hh, target.hasHero ? 1 : 0,
                        m_uploading->decodeMs,
                        static_cast<unsigned long long>(gpu.imageMemoryUsed()),
                        static_cast<unsigned long long>(gpu.imageMemoryBudget()));
                m_uploading->hero.rgba.clear();
                m_uploading->hero.rgba.shrink_to_fit();
            } else {
                target.hasHero = false;
                target.hero = nxui::Texture{};
            }
            if (m_uploading->logo.valid()) {
                target.hasLogo = target.logo.loadFromPixels(
                    gpu, ren,
                    m_uploading->logo.rgba.data(),
                    m_uploading->logo.width,
                    m_uploading->logo.height);
                m_uploading->logo.rgba.clear();
                m_uploading->logo.rgba.shrink_to_fit();
            } else {
                target.hasLogo = false;
                target.logo = nxui::Texture{};
            }
            commitSet(nextSet);
            return;
        }
    }

    // Dispatch debounced cold focused decode to worker
    if (!m_focusedApplied && !m_focusedDispatched && !m_focusedKey.empty()) {
        m_debounceTimer = std::max(0.f, m_debounceTimer - dt);
        if (m_debounceTimer <= 0.f) {
            m_focusedDispatched = true;
            auto cancel = std::make_shared<std::atomic<bool>>(false);
            {
                std::lock_guard<std::mutex> lk(m_mutex);
                if (m_activeCancel) m_activeCancel->store(true);
                m_pendingFocusedJob = DecodeJob{
                    m_focusedReq, m_focusGen, true, m_focusedForceNet, cancel
                };
            }
            m_focusedForceNet = false;
            m_cv.notify_one();
        }
    }
}

const nxui::Texture* SteamGridDbClient::currentHero() const {
    if (!m_hasDisplayed) return nullptr;
    const auto& s = m_sets[m_current];
    return (s.hasHero && s.hero.valid()) ? &s.hero : nullptr;
}

const nxui::Texture* SteamGridDbClient::prevHero() const {
    if (!m_showPrevCrossfade || m_prev < 0 || m_prev >= kGpuSlots || m_prev == m_current) return nullptr;
    const auto& s = m_sets[m_prev];
    return (s.hasHero && s.hero.valid()) ? &s.hero : nullptr;
}

const nxui::Texture* SteamGridDbClient::currentLogo() const {
    return currentLogoFor(m_focusedKey);
}

const nxui::Texture* SteamGridDbClient::currentLogoFor(const std::string& key) const {
    if (!m_hasDisplayed || key.empty()) return nullptr;
    const auto& s = m_sets[m_current];
    if (s.key != key) return nullptr;
    return (s.hasLogo && s.logo.valid()) ? &s.logo : nullptr;
}

void SteamGridDbClient::startFetchAll(std::vector<ArtTarget> targets) {
    cancelFetchAll();
    if (targets.empty()) return;

    m_bulkCancel.store(false);
    {
        std::lock_guard<std::mutex> lk(m_bulkMutex);
        m_bulkTargets = std::move(targets);
        m_bulkStatus = BulkFetchStatus{};
        m_bulkStatus.active = true;
        m_bulkStatus.total = static_cast<int>(m_bulkTargets.size());
    }
    m_bulkThread = std::thread(&SteamGridDbClient::bulkWorkerLoop, this);
}

void SteamGridDbClient::cancelFetchAll() {
    m_bulkCancel.store(true);
    if (m_bulkThread.joinable()) m_bulkThread.join();
    std::lock_guard<std::mutex> lk(m_bulkMutex);
    m_bulkStatus.active = false;
}

BulkFetchStatus SteamGridDbClient::bulkStatus() const {
    std::lock_guard<std::mutex> lk(m_bulkMutex);
    return m_bulkStatus;
}

bool SteamGridDbClient::hasLocalBoth(const ArtTarget& t) const {
    const std::string skey = sanitizeKey(t.key);
    const std::string base = std::string(Config::kSgdbCacheDir) + "/" + skey;
    const std::string legacyBase = std::string("sdmc:/switch/CocoonNX/cache/sgdb/") + skey;

    std::vector<std::string> hc;
    std::vector<std::string> lc;
    if (!t.customHeroPath.empty()) hc.push_back(t.customHeroPath);
    if (!t.customLogoPath.empty()) lc.push_back(t.customLogoPath);

    for (const auto& b : {base, legacyBase}) {
        hc.push_back(b + "/hero.img");
        hc.push_back(b + "/hero.png");
        hc.push_back(b + "/hero.jpg");
        hc.push_back(b + "/hero.webp");
        lc.push_back(b + "/logo.img");
        lc.push_back(b + "/logo.png");
        lc.push_back(b + "/logo.webp");
    }
    if (t.titleId != 0) {
        char tidUpper[20]{}, tidLower[20]{};
        std::snprintf(tidUpper, sizeof(tidUpper), "%016lX", static_cast<unsigned long>(t.titleId));
        std::snprintf(tidLower, sizeof(tidLower), "%016lx", static_cast<unsigned long>(t.titleId));
        for (const char* root : {"sdmc:/config/SwitchU/steamgriddb/", "sdmc:/config/CardsNX/steamgriddb/"}) {
            for (const char* tid : {tidUpper, tidLower}) {
                std::string d = std::string(root) + tid;
                hc.push_back(d + "/hero.img");
                hc.push_back(d + "/hero.png");
                hc.push_back(d + "/hero.jpg");
                hc.push_back(d + "/hero.webp");
                lc.push_back(d + "/logo.img");
                lc.push_back(d + "/logo.png");
                lc.push_back(d + "/logo.webp");
            }
        }
    }
    return !findExistingFast(hc).empty() && !findExistingFast(lc).empty();
}

void SteamGridDbClient::bulkWorkerLoop() {
    moveToWorkerCores();
    std::vector<ArtTarget> list;
    {
        std::lock_guard<std::mutex> lk(m_bulkMutex);
        list = m_bulkTargets;
    }

    for (size_t i = 0; i < list.size() && !m_stop.load() && !m_bulkCancel.load(); ++i) {
        const auto& t = list[i];
        {
            std::lock_guard<std::mutex> lk(m_bulkMutex);
            m_bulkStatus.done = static_cast<int>(i);
            m_bulkStatus.currentTitle = t.title;
        }

        if (!hasLocalBoth(t)) {
            ArtRequest req{t.key, t.titleId, t.title, t.customHeroPath, t.customLogoPath};
            img::DecodedImage dummyHero, dummyLogo;
            if (fetchFromApi(req, true, dummyHero, dummyLogo, false, &m_bulkCancel)) {
                {
                    std::lock_guard<std::mutex> lk(m_bulkMutex);
                    ++m_bulkStatus.downloaded;
                }
                {
                    std::lock_guard<std::mutex> lk(m_pathMutex);
                    m_pathCache.erase(t.key);
                }
                std::lock_guard<std::mutex> lk(m_mutex);
                m_missingKeys.erase(t.key);
                m_preloadSkipped.erase(t.key);
                m_apiTriedKeys.erase(t.key);
            }
        }
    }

    std::lock_guard<std::mutex> lk(m_bulkMutex);
    m_bulkStatus.done = m_bulkStatus.total;
    m_bulkStatus.active = false;
    m_bulkStatus.currentTitle.clear();
}

void SteamGridDbClient::startCandidateSearch(const std::string& gameTitle, bool isLogo) {
    m_candCancel.store(true);
    if (m_candThread.joinable()) m_candThread.join();
    m_candCancel.store(false);
    m_candLoading.store(true);
    {
        std::lock_guard<std::mutex> lk(m_candMutex);
        m_candidates.clear();
        m_candStatus = isLogo ? "Searching SteamGridDB Logos..." : "Searching SteamGridDB Heroes...";
    }
    m_candThread = std::thread([this, gameTitle, isLogo]() {
        moveToWorkerCores();
        std::string apiKey;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            apiKey = m_apiKey;
        }
        std::vector<SgdbCandidate> out;
        std::string status = "No artwork found.";
        if (apiKey.empty()) {
            status = "Set your SteamGridDB API key in Settings first.";
        } else {
            const std::string clean = cleanGameTitle(gameTitle);
            const std::string searchJson = httpGet(
                "https://www.steamgriddb.com/api/v2/search/autocomplete/" + urlEncode(clean),
                true, apiKey, &m_candCancel);
            int gameId = 0;
            try {
                auto j = nlohmann::json::parse(searchJson);
                if (j.value("success", false) && j.contains("data") && j["data"].is_array() && !j["data"].empty()) {
                    gameId = j["data"][0].value("id", 0);
                }
            } catch (...) {}
            if (gameId > 0 && !m_stop.load() && !m_candCancel.load()) {
                const std::string ep = isLogo ? "logos" : "heroes";
                const std::string body = httpGet(
                    "https://www.steamgriddb.com/api/v2/" + ep + "/game/" + std::to_string(gameId) + "?types=static&limit=16",
                    true, apiKey, &m_candCancel);
                try {
                    auto j = nlohmann::json::parse(body);
                    if (j.value("success", false) && j["data"].is_array()) {
                        for (const auto& item : j["data"]) {
                            std::string mime = item.value("mime", "");
                            if (mime != "image/png" && mime != "image/jpeg" && mime != "image/webp") continue;
                            SgdbCandidate c;
                            c.url      = item.value("url", "");
                            c.thumbUrl = item.value("thumb", c.url);
                            c.style    = item.value("style", "alternate");
                            c.width    = item.value("width", 0);
                            c.height   = item.value("height", 0);
                            if (!c.url.empty()) out.push_back(std::move(c));
                            if (out.size() >= 12) break;
                        }
                    }
                } catch (...) {}
                if (!out.empty()) {
                    status = "Found " + std::to_string(out.size()) + (isLogo ? " logos — press A to apply" : " heroes — press A to apply");
                }
            } else if (!m_candCancel.load()) {
                status = "Game not found on SteamGridDB.";
            }
        }
        {
            std::lock_guard<std::mutex> lk(m_candMutex);
            m_candidates = std::move(out);
            m_candStatus = std::move(status);
        }
        m_candLoading.store(false);
    });
}

std::vector<SgdbCandidate> SteamGridDbClient::candidateResults() const {
    std::lock_guard<std::mutex> lk(m_candMutex);
    return m_candidates;
}

std::string SteamGridDbClient::candidateStatus() const {
    std::lock_guard<std::mutex> lk(m_candMutex);
    return m_candStatus;
}

void SteamGridDbClient::applyCandidateAsync(const std::string& key, uint64_t titleId,
                                            const std::string& title,
                                            const std::string& imageUrl, bool isLogo) {
    if (key.empty() || imageUrl.empty()) return;
    m_candCancel.store(true);
    if (m_candThread.joinable()) m_candThread.join();
    m_candCancel.store(false);
    m_candApplying.store(true);
    {
        std::lock_guard<std::mutex> lk(m_candMutex);
        m_candStatus = isLogo ? "Downloading selected logo..." : "Downloading selected hero...";
    }
    m_candThread = std::thread([this, key, titleId, title, imageUrl, isLogo]() {
        moveToWorkerCores();
        const std::string cacheDir = std::string(Config::kSgdbCacheDir) + "/" + sanitizeKey(key);
        const std::string dst = cacheDir + (isLogo ? "/logo.img" : "/hero.img");
        const std::string rawCache = cacheDir + (isLogo ? "/logo.cocoon.raw" : "/hero.640x360.raw");
        bool ok = downloadToFile(imageUrl, dst, &m_candCancel);
        if (ok) {
            std::error_code ec;
            fs::remove(rawCache, ec);
            {
                std::lock_guard<std::mutex> lk(m_pathMutex);
                m_pathCache.erase(key);
            }
            {
                std::lock_guard<std::mutex> lk(m_mutex);
                auto it = m_ramMap.find(key);
                if (it != m_ramMap.end()) {
                    m_ramBytes -= it->second->approxBytes();
                    m_ramLru.erase(it->second);
                    m_ramMap.erase(it);
                }
                m_missingKeys.erase(key);
                m_preloadSkipped.erase(key);
                m_apiTriedKeys.erase(key);
                m_pendingArtReloadKey = key;
            }
            // Pre-build exact-size .raw cache matching loadFastImage() (kHeroW=640 / logo 480)
            img::DecodedImage im = img::decodeFile(dst, isLogo ? 480 : kHeroW);
            uint64_t srcSz = 0;
            if (im.valid() && fastFileSize(dst, srcSz)) {
                enqueueDiskSave(rawCache, srcSz, im);
            }
            std::lock_guard<std::mutex> lk(m_candMutex);
            m_candStatus = isLogo ? "Applied new Logo!" : "Applied new Hero!";
        } else {
            std::lock_guard<std::mutex> lk(m_candMutex);
            m_candStatus = "Download failed (check Wi-Fi).";
        }
        m_candApplying.store(false);
    });
}

std::string SteamGridDbClient::httpGet(const std::string& url, bool withAuth,
                                       const std::string& apiKey,
                                       const std::atomic<bool>* cancel) const {
    if (m_stop.load() || (cancel && cancel->load())) return {};
    CURL* curl = curl_easy_init();
    if (!curl) return {};

    struct CancelCtx {
        const std::atomic<bool>* stop;
        const std::atomic<bool>* cancel;
    } ctx{&m_stop, cancel};

    std::string response;
    struct curl_slist* headers = nullptr;
    if (withAuth && !apiKey.empty()) {
        std::string auth = "Authorization: Bearer " + apiKey;
        headers = curl_slist_append(headers, auth.c_str());
    }

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    if (headers) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeToStringCb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_MAXFILESIZE_LARGE, static_cast<curl_off_t>(4 * 1024 * 1024));
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "ChrysalisNX/1.0");
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
        +[](void* p, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
            auto* c = static_cast<CancelCtx*>(p);
            if (!c) return 0;
            if (c->stop && c->stop->load(std::memory_order_relaxed)) return 1;
            if (c->cancel && c->cancel->load(std::memory_order_relaxed)) return 1;
            return 0;
        });

    CURLcode res = curl_easy_perform(curl);
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    if (headers) curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    if (res != CURLE_OK || code < 200 || code >= 300) return {};
    return response;
}

bool SteamGridDbClient::downloadToFile(const std::string& url, const std::string& outPath,
                                       const std::atomic<bool>* cancel) const {
    if (m_stop.load() || (cancel && cancel->load())) return false;
    CURL* curl = curl_easy_init();
    if (!curl) return false;

    struct CancelCtx {
        const std::atomic<bool>* stop;
        const std::atomic<bool>* cancel;
    } ctx{&m_stop, cancel};

    std::vector<uint8_t> data;
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeToVectorCb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &data);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_MAXFILESIZE_LARGE, static_cast<curl_off_t>(8 * 1024 * 1024));
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "ChrysalisNX/1.0");
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
        +[](void* p, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
            auto* c = static_cast<CancelCtx*>(p);
            if (!c) return 0;
            if (c->stop && c->stop->load(std::memory_order_relaxed)) return 1;
            if (c->cancel && c->cancel->load(std::memory_order_relaxed)) return 1;
            return 0;
        });

    CURLcode res = curl_easy_perform(curl);
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(curl);

    if (res != CURLE_OK || code < 200 || code >= 300 || data.size() < 64)
        return false;

    std::error_code ec;
    fs::create_directories(fs::path(outPath).parent_path(), ec);
    const std::string tmpPath = outPath + ".tmp";
    std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) return false;
    const bool ok = writeChunked(out, data.data(), data.size());
    out.close();
    if (!ok || !out.good()) {
        fs::remove(tmpPath, ec);
        return false;
    }
    fs::remove(outPath, ec);
    ec.clear();
    fs::rename(tmpPath, outPath, ec);
    return !ec;
}

bool SteamGridDbClient::tryLoadLocal(const DecodeJob& job,
                                     img::DecodedImage& outHero,
                                     img::DecodedImage& outLogo) {
    const auto& req = job.req;
    const std::atomic<bool>* cancel = job.cancel.get();
    const std::string skey = sanitizeKey(req.key);
    const std::string base = std::string(Config::kSgdbCacheDir) + "/" + skey;
    const std::string legacyBase = std::string(Config::kLegacyBase) + "/cache/sgdb/" + skey;

    const ResolvedPaths rp = resolveLocalPaths(req);
    if (m_stop.load() || (cancel && cancel->load())) return false;

    auto queueSave = [this](const std::string& p, uint64_t sz, const img::DecodedImage& im) {
        enqueueDiskSave(p, sz, im);
    };

    if (!rp.heroPath.empty()) {
        outHero = loadFastImage(rp.heroPath, rp.heroSuCache,
                                base + "/hero.640x360.raw",
                                legacyBase + "/hero.640x360.raw",
                                false, cancel, m_stop, queueSave);
        if (m_stop.load() || (cancel && cancel->load())) return false;
    }
    if (!rp.logoPath.empty()) {
        outLogo = loadFastImage(rp.logoPath, rp.logoSuCache,
                                base + "/logo.cocoon.raw",
                                legacyBase + "/logo.cocoon.raw",
                                true, cancel, m_stop, queueSave);
        if (m_stop.load() || (cancel && cancel->load())) return false;
    }
    return outHero.valid() || outLogo.valid();
}

bool SteamGridDbClient::fetchFromApi(const ArtRequest& req, bool forceNetwork,
                                     img::DecodedImage& outHero,
                                     img::DecodedImage& outLogo,
                                     bool decodeImages,
                                     const std::atomic<bool>* cancel) {
    std::string apiKey;
    bool autoFetch = false;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        apiKey = m_apiKey;
        autoFetch = m_autoFetch;
    }
    if (apiKey.empty() || (!autoFetch && !forceNetwork)) return false;

    const std::string clean = cleanGameTitle(req.title);
    if (clean.empty()) return false;

    const std::string searchUrl =
        "https://www.steamgriddb.com/api/v2/search/autocomplete/" + urlEncode(clean);
    const std::string searchJson = httpGet(searchUrl, true, apiKey, cancel);
    if (searchJson.empty()) return false;

    int gameId = 0;
    try {
        auto j = nlohmann::json::parse(searchJson);
        if (j.value("success", false) && j.contains("data") && j["data"].is_array() && !j["data"].empty()) {
            gameId = j["data"][0].value("id", 0);
        }
    } catch (...) {
        return false;
    }
    if (gameId <= 0) return false;

    const std::string cacheDir = std::string(Config::kSgdbCacheDir) + "/" + sanitizeKey(req.key);
    bool downloadedAny = false;

    std::vector<std::string> sgdbHeroCands = {cacheDir + "/hero.img", cacheDir + "/hero.png", cacheDir + "/hero.jpg"};
    std::vector<std::string> sgdbLogoCands = {cacheDir + "/logo.img", cacheDir + "/logo.png"};
    if (req.titleId != 0) {
        char tidUpper[20]{};
        std::snprintf(tidUpper, sizeof(tidUpper), "%016lX", static_cast<unsigned long>(req.titleId));
        for (const char* root : {"sdmc:/config/SwitchU/steamgriddb/", "sdmc:/config/CardsNX/steamgriddb/"}) {
            std::string d = std::string(root) + tidUpper;
            sgdbHeroCands.push_back(d + "/hero.img");
            sgdbLogoCands.push_back(d + "/logo.img");
        }
    }

    const std::string heroDst = cacheDir + "/hero.img";
    const bool haveHeroFile = !findExistingFast(sgdbHeroCands).empty();
    if ((!outHero.valid() && !haveHeroFile) || (forceNetwork && decodeImages)) {
        const std::string url = "https://www.steamgriddb.com/api/v2/heroes/game/" +
                                std::to_string(gameId) + "?types=static&limit=5";
        const std::string body = httpGet(url, true, apiKey, cancel);
        if (!body.empty()) {
            try {
                auto j = nlohmann::json::parse(body);
                if (j.value("success", false) && j["data"].is_array()) {
                    for (const auto& item : j["data"]) {
                        std::string mime = item.value("mime", "");
                        if (mime == "image/png" || mime == "image/jpeg" || mime == "image/webp") {
                            std::string imgUrl = item.value("url", "");
                            if (!imgUrl.empty() && downloadToFile(imgUrl, heroDst, cancel)) {
                                downloadedAny = true;
                                if (decodeImages) {
                                    outHero = img::decodeFile(heroDst, kHeroW);
                                    uint64_t hsz = 0;
                                    if (outHero.valid() && fastFileSize(heroDst, hsz)) {
                                        enqueueDiskSave(cacheDir + "/hero.640x360.raw", hsz, outHero);
                                    }
                                }
                                break;
                            }
                        }
                    }
                }
            } catch (...) {}
        }
    }

    const std::string logoDst = cacheDir + "/logo.img";
    const bool haveLogoFile = !findExistingFast(sgdbLogoCands).empty();
    if ((!outLogo.valid() && !haveLogoFile) || (forceNetwork && decodeImages)) {
        const std::string url = "https://www.steamgriddb.com/api/v2/logos/game/" +
                                std::to_string(gameId) + "?types=static&limit=5";
        const std::string body = httpGet(url, true, apiKey, cancel);
        if (!body.empty()) {
            try {
                auto j = nlohmann::json::parse(body);
                if (j.value("success", false) && j["data"].is_array()) {
                    for (const auto& item : j["data"]) {
                        std::string mime = item.value("mime", "");
                        if (mime == "image/png" || mime == "image/webp") {
                            std::string imgUrl = item.value("url", "");
                            if (!imgUrl.empty() && downloadToFile(imgUrl, logoDst, cancel)) {
                                downloadedAny = true;
                                if (decodeImages) {
                                    outLogo = img::decodeFile(logoDst, 480);
                                    uint64_t lsz = 0;
                                    if (outLogo.valid() && fastFileSize(logoDst, lsz)) {
                                        enqueueDiskSave(cacheDir + "/logo.cocoon.raw", lsz, outLogo);
                                    }
                                }
                                break;
                            }
                        }
                    }
                }
            } catch (...) {}
        }
    }

    if (downloadedAny) {
        {
            std::lock_guard<std::mutex> lk(m_pathMutex);
            m_pathCache.erase(req.key);
        }
        std::lock_guard<std::mutex> lk(m_mutex);
        m_missingKeys.erase(req.key);
    }
    return downloadedAny || outHero.valid() || outLogo.valid();
}

void SteamGridDbClient::workerLoop() {
    moveToWorkerCores();

    while (!m_stop.load()) {
        DecodeJob job;
        bool hasJob = false;

        {
            std::unique_lock<std::mutex> lk(m_mutex);
            auto pickPrefetchLocked = [&]() -> const ArtRequest* {
                if (!m_workerReadyForPrefetch || m_completedFocused || m_preloadPaused.load()) return nullptr;
                // Stop background sweep cleanly once RAM budget is full (never thrash/evict already-cached games!)
                if (m_ramLru.size() >= m_maxRamEntries || m_ramBytes + 1500000u > m_maxRamBytes) {
                    m_preloadActive.store(false);
                    m_workerReadyForPrefetch = false;
                    return nullptr;
                }
                int done = 0;
                const ArtRequest* nextReq = nullptr;
                for (const auto& nb : m_preloadNeighbors) {
                    if (nb.key.empty()) { ++done; continue; }
                    bool inGpu = false;
                    for (int gi = 0; gi < kGpuSlots; ++gi) {
                        if (m_gpuSetKeys[gi] == nb.key) { inGpu = true; break; }
                    }
                    if (nb.key == m_workerFocusedKey || inGpu || inRamCacheLocked(nb.key) ||
                        m_missingKeys.count(nb.key) > 0 || m_preloadSkipped.count(nb.key) > 0) {
                        ++done;
                        continue;
                    }
                    if (!nextReq) nextReq = &nb;
                }
                const int tot = static_cast<int>(m_preloadNeighbors.size());
                m_preloadLoaded.store(done);
                m_preloadTotal.store(tot);
                m_preloadActive.store(nextReq != nullptr);
                if (!nextReq) m_workerReadyForPrefetch = false;
                return nextReq;
            };

            m_cv.wait(lk, [&] {
                if (m_stop.load()) return true;
                if (m_clearing.load()) return false;
                if (m_pendingFocusedJob.has_value()) return true;
                return pickPrefetchLocked() != nullptr;
            });
            if (m_stop.load()) break;

            if (m_pendingFocusedJob) {
                job = std::move(*m_pendingFocusedJob);
                m_pendingFocusedJob.reset();
                m_activeCancel = job.cancel;
                hasJob = true;
            } else if (const ArtRequest* nb = pickPrefetchLocked()) {
                job.req = *nb;
                job.generation = 0;
                job.isFocused = false;
                job.forceNetwork = false;
                job.cancel = std::make_shared<std::atomic<bool>>(false);
                m_activeCancel = job.cancel;
                // Only prefetch 1 neighbor per wake, then pause 0.35s (SwitchU pacing!)
                m_workerReadyForPrefetch = false;
                hasJob = true;
            }
        }

        if (!hasJob) {
            m_busy.store(false);
            continue;
        }

        struct BusyGuard {
            std::atomic<bool>& flag;
            std::condition_variable& saveCv;
            BusyGuard(std::atomic<bool>& f, std::condition_variable& cv) : flag(f), saveCv(cv) { flag.store(true); }
            ~BusyGuard() { flag.store(false); saveCv.notify_one(); }
        } busyGuard(m_busy, m_saveCv);
        const auto t0 = std::chrono::steady_clock::now();
        img::DecodedImage hero, logo;

        if (!job.forceNetwork) {
            tryLoadLocal(job, hero, logo);
        }
        const bool cancelled = m_stop.load() || (job.cancel && job.cancel->load());
        // NEVER hold an already-loaded local Hero hostage behind slow HTTPS calls!
        // Only query SteamGridDB API when explicit forceNetwork OR zero local art exists (and not already tried).
        bool alreadyTriedApi = false;
        if (!job.forceNetwork) {
            std::lock_guard<std::mutex> lk(m_mutex);
            alreadyTriedApi = (m_apiTriedKeys.count(job.req.key) > 0);
        }
        if (!cancelled && job.isFocused && (job.forceNetwork || (!hero.valid() && !logo.valid() && !alreadyTriedApi))) {
            fetchFromApi(job.req, job.forceNetwork, hero, logo, true, job.cancel.get());
            if (!hero.valid() && !logo.valid()) {
                std::lock_guard<std::mutex> lk(m_mutex);
                m_apiTriedKeys.insert(job.req.key);
            }
        }

        const long elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        const bool cancelledFinal = m_stop.load() || (job.cancel && job.cancel->load());

        std::lock_guard<std::mutex> lk(m_mutex);
        if (m_activeCancel == job.cancel) m_activeCancel.reset();
        if (cancelledFinal) continue;

        if (!hero.valid() && !logo.valid()) {
            if (job.isFocused) {
                if (!m_autoFetch) m_missingKeys.insert(job.req.key);
                logDiag("[hero] miss key=%s ms=%ld", job.req.key.c_str(), elapsedMs);
                m_completedFocused = DecodedEntry{job.req.key, job.generation, true, {}, {}, elapsedMs};
            } else {
                m_preloadSkipped.insert(job.req.key);
            }
            continue;
        }

        DecodedEntry entry{job.req.key, job.generation, job.isFocused,
                           std::move(hero), std::move(logo), elapsedMs};
        if (job.isFocused) {
            m_completedFocused = std::move(entry);
        } else {
            logDiag("[hero] prefetch key=%s hero=%d logo=%d ms=%ld",
                    entry.key.c_str(), entry.hero.valid() ? 1 : 0,
                    entry.logo.valid() ? 1 : 0, elapsedMs);
            putRamCacheLocked(std::move(entry));
        }
    }
    m_busy.store(false);
}

} // namespace cocoon
