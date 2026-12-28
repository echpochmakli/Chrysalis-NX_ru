#include "services/AlbumManager.hpp"
#include "core/WorkerAffinity.hpp"
#include <switchu/sd_commit.hpp>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <new>
#include <utility>

namespace fs = std::filesystem;

namespace chrysalis {

namespace {
constexpr const char* kAlbumIndexPath = "sdmc:/switch/ChrysalisNX/cache/album_index.bin";
constexpr const char* kAlbumIndexTmp  = "sdmc:/switch/ChrysalisNX/cache/album_index.bin.tmp";
constexpr const char* kAlbumIndexBak  = "sdmc:/switch/ChrysalisNX/cache/album_index.bin.bak";
constexpr uint32_t kAlbumIndexMagic   = 0x414C4232u; // "ALB2"
constexpr uint32_t kAlbumIndexVersion = 1u;
constexpr size_t   kMaxAlbumShots     = 2000;

struct AlbumIndexHeader {
    uint32_t magic;
    uint32_t version;
    uint64_t sdCount;
    uint64_t nandCount;
    uint32_t shotCount;
    uint32_t checksum;
};

int64_t albumNowSec() {
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

uint32_t fnv1a32(const uint8_t* data, size_t len) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < len; ++i) {
        h ^= data[i];
        h *= 16777619u;
    }
    return h;
}

const char* monthShort(int m) {
    static constexpr const char* kM[12] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };
    return (m >= 1 && m <= 12) ? kM[m - 1] : "---";
}

// Find the real .mp4 file on SD for a caps:a movie entry by matching its YYYYMMDDHHMMSS prefix.
std::string findAlbumMovieOnSd(const CapsAlbumFileId& fid) {
    const auto& dt = fid.datetime;
    char prefix[24]{};
    std::snprintf(prefix, sizeof(prefix), "%04u%02u%02u%02u%02u%02u%02u",
                  dt.year, dt.month, dt.day, dt.hour, dt.minute, dt.second, dt.id);
    char subDir[32]{};
    std::snprintf(subDir, sizeof(subDir), "/%04u/%02u/%02u", dt.year, dt.month, dt.day);

    std::error_code ec;
    const char* roots[] = {
        "sdmc:/Nintendo/Album",
        "sdmc:/emuMMC/RAW1/Nintendo/Album",
        "sdmc:/emuMMC/SD00/Nintendo/Album",
    };
    for (const char* root : roots) {
        fs::path dir = std::string(root) + subDir;
        ec.clear();
        if (!fs::is_directory(dir, ec) || ec) continue;
        fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec);
        fs::directory_iterator end;
        for (; !ec && it != end; it.increment(ec)) {
            std::error_code fec;
            if (!it->is_regular_file(fec) || fec) continue;
            std::string fn = it->path().filename().string();
            auto ext = it->path().extension().string();
            std::transform(ext.begin(), ext.end(), ext.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (ext == ".mp4" && fn.rfind(prefix, 0) == 0) {
                return it->path().string();
            }
        }
    }
    return {};
}

bool saveAlbumIndexCache(uint64_t sdCount, uint64_t nandCount, const std::vector<AlbumShot>& shots) {
    std::vector<uint8_t> payload;
    payload.reserve(shots.size() * (sizeof(CapsAlbumFileId) + 2));
    const size_t count = std::min(shots.size(), kMaxAlbumShots);
    for (size_t i = 0; i < count; ++i) {
        const auto& s = shots[i];
        const uint8_t flags = (s.useCapsa ? 1u : 0u) | (s.isVideo ? 2u : 0u);
        payload.push_back(flags);
        if (s.useCapsa) {
            const auto* raw = reinterpret_cast<const uint8_t*>(&s.fileId);
            payload.insert(payload.end(), raw, raw + sizeof(CapsAlbumFileId));
        } else {
            const uint16_t len = static_cast<uint16_t>(std::min<size_t>(s.path.size(), 1024));
            payload.push_back(static_cast<uint8_t>(len & 0xFF));
            payload.push_back(static_cast<uint8_t>((len >> 8) & 0xFF));
            payload.insert(payload.end(), s.path.data(), s.path.data() + len);
        }
    }

    AlbumIndexHeader hdr{};
    hdr.magic     = kAlbumIndexMagic;
    hdr.version   = kAlbumIndexVersion;
    hdr.sdCount   = sdCount;
    hdr.nandCount = nandCount;
    hdr.shotCount = static_cast<uint32_t>(count);
    hdr.checksum  = fnv1a32(payload.data(), payload.size());

    std::error_code ec;
    fs::create_directories("sdmc:/switch/ChrysalisNX/cache", ec);
    {
        std::ofstream f(kAlbumIndexTmp, std::ios::binary | std::ios::trunc);
        if (!f.is_open()) return false;
        f.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
        if (!payload.empty()) {
            f.write(reinterpret_cast<const char*>(payload.data()), static_cast<std::streamsize>(payload.size()));
        }
        f.flush();
        f.close();
        if (f.fail()) {
            fs::remove(kAlbumIndexTmp, ec);
            return false;
        }
    }
    ec.clear();
    const bool hadOld = fs::exists(kAlbumIndexPath, ec) && !ec;
    if (hadOld) {
        ec.clear();
        fs::remove(kAlbumIndexBak, ec);
        ec.clear();
        fs::rename(kAlbumIndexPath, kAlbumIndexBak, ec);
    }
    ec.clear();
    fs::rename(kAlbumIndexTmp, kAlbumIndexPath, ec);
    if (ec) {
        if (hadOld) {
            std::error_code rec;
            fs::rename(kAlbumIndexBak, kAlbumIndexPath, rec);
        }
        std::error_code tec;
        fs::remove(kAlbumIndexTmp, tec);
        return false;
    }
    if (hadOld) {
        ec.clear();
        fs::remove(kAlbumIndexBak, ec);
    }
    return true;
}
} // namespace

AlbumShot AlbumManager::makeCapsaShot(const CapsAlbumEntry& ent, bool isVideo) {
    AlbumShot s;
    s.useCapsa = true;
    s.isVideo = isVideo;
    s.fileId = ent.file_id;
    s.titleId = ent.file_id.application_id;

    const auto& dt = ent.file_id.datetime;
    char sortBuf[24]{};
    std::snprintf(sortBuf, sizeof(sortBuf), "%04u%02u%02u%02u%02u%02u%02u",
                  dt.year, dt.month, dt.day, dt.hour, dt.minute, dt.second, dt.id);
    s.sortKey = sortBuf;

    char uniqBuf[64]{};
    std::snprintf(uniqBuf, sizeof(uniqBuf), "capsa:%u:%u:%016lX:%s",
                  static_cast<unsigned>(ent.file_id.storage),
                  static_cast<unsigned>(ent.file_id.content),
                  static_cast<unsigned long>(s.titleId),
                  sortBuf);
    s.uniqueKey = uniqBuf;

    char dBuf[32]{};
    std::snprintf(dBuf, sizeof(dBuf), "%s %u, %04u", monthShort(dt.month), dt.day, dt.year);
    s.dateLabel = dBuf;

    int hr12 = dt.hour % 12;
    if (hr12 == 0) hr12 = 12;
    char tBuf[24]{};
    std::snprintf(tBuf, sizeof(tBuf), "%d:%02u %s", hr12, dt.minute, (dt.hour >= 12) ? "PM" : "AM");
    s.timeLabel = tBuf;
    return s;
}

AlbumShot AlbumManager::parseFsShotPath(const std::string& path, bool isVideo) {
    AlbumShot s;
    s.useCapsa = false;
    s.isVideo = isVideo;
    s.path = path;
    s.uniqueKey = "fs:" + path;
    std::string fname = fs::path(path).filename().string();

    if (fname.size() >= 14) {
        bool allDigits = true;
        for (int i = 0; i < 14; ++i) {
            if (fname[i] < '0' || fname[i] > '9') { allDigits = false; break; }
        }
        if (allDigits) {
            s.sortKey = fname.substr(0, 14);
            int yr = std::stoi(fname.substr(0, 4));
            int mo = std::stoi(fname.substr(4, 2));
            int dy = std::stoi(fname.substr(6, 2));
            int hr = std::stoi(fname.substr(8, 2));
            int mn = std::stoi(fname.substr(10, 2));

            char dBuf[32]{};
            std::snprintf(dBuf, sizeof(dBuf), "%s %d, %04d", monthShort(mo), dy, yr);
            s.dateLabel = dBuf;

            int hr12 = hr % 12;
            if (hr12 == 0) hr12 = 12;
            char tBuf[24]{};
            std::snprintf(tBuf, sizeof(tBuf), "%d:%02d %s", hr12, mn, (hr >= 12) ? "PM" : "AM");
            s.timeLabel = tBuf;
            return s;
        }
    }

    s.sortKey = fname;
    s.dateLabel = isVideo ? "Switch Video" : "Switch Capture";
    return s;
}

void AlbumManager::rebuildTitleIndexLocked() {
    m_byTitleId.clear();
    for (int i = 0; i < static_cast<int>(m_shots.size()); ++i) {
        if (m_shots[i].titleId != 0) {
            m_byTitleId[m_shots[i].titleId].push_back(i);
        }
    }
}

void AlbumManager::startScan() {
    if (m_scanning.exchange(true)) return;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_stop.store(false);
    }

    if (m_scanThread.joinable()) m_scanThread.join();
    m_scanThread = std::thread([this]() {
        struct ScanGuard {
            std::atomic<bool>& flag;
            ~ScanGuard() { flag.store(false); }
        } scanGuard{m_scanning};

        moveToWorkerCores();
        std::vector<AlbumShot> found;

        // 0. Fast O(1) caps:a count probe (~1 ms) + persistent index cache (H-02).
        // Avoids the 1.1–3.65 s uninterruptible capsaGetAlbumFileList() IPC whenever counts match!
        u64 sdCount = 0;
        u64 nandCount = 0;
        Result rcSd = MAKERESULT(Module_Libnx, LibnxError_NotFound);
        {
            std::lock_guard<std::mutex> capsaLk(m_capsaMutex);
            rcSd = capsaGetAlbumFileCount(CapsAlbumStorage_Sd, &sdCount);
        }
        if (m_stop.load()) return;
        Result rcNand = MAKERESULT(Module_Libnx, LibnxError_NotFound);
        {
            std::lock_guard<std::mutex> capsaLk(m_capsaMutex);
            rcNand = capsaGetAlbumFileCount(CapsAlbumStorage_Nand, &nandCount);
        }
        if (m_stop.load()) return;

        const bool sdOk = R_SUCCEEDED(rcSd);
        const bool nandOk = R_SUCCEEDED(rcNand);
        const bool capsaOk = sdOk || nandOk;
        if (!sdOk) sdCount = 0;
        if (!nandOk) nandCount = 0;

        if (capsaOk && (sdCount > 0 || nandCount > 0)) {
            // Fast in-RAM hit: already scanned with identical SD+NAND counts this session.
            {
                std::lock_guard<std::mutex> lk(m_mutex);
                if (m_hasCachedCounts && m_cachedSdCount == sdCount && m_cachedNandCount == nandCount) {
                    return;
                }
            }
            // Fast disk cache hit (~3–5 ms instead of 1.1–3.65 s caps:a IPC).
            auto tryLoadCache = [&](const char* path) -> bool {
                std::ifstream f(path, std::ios::binary | std::ios::ate);
                if (!f.is_open()) return false;
                const std::streamoff totalSize = f.tellg();
                constexpr size_t kMaxIndexFileBytes = sizeof(AlbumIndexHeader) + kMaxAlbumShots * 1040u;
                if (totalSize < static_cast<std::streamoff>(sizeof(AlbumIndexHeader)) ||
                    static_cast<size_t>(totalSize) > kMaxIndexFileBytes) {
                    return false;
                }
                f.seekg(0, std::ios::beg);
                AlbumIndexHeader hdr{};
                f.read(reinterpret_cast<char*>(&hdr), sizeof(hdr));
                if (!f || hdr.magic != kAlbumIndexMagic || hdr.version != kAlbumIndexVersion ||
                    hdr.sdCount != sdCount || hdr.nandCount != nandCount || hdr.shotCount > kMaxAlbumShots) {
                    return false;
                }
                const size_t payloadSize = static_cast<size_t>(totalSize) - sizeof(AlbumIndexHeader);
                std::vector<uint8_t> payload(payloadSize);
                if (payloadSize > 0) {
                    f.read(reinterpret_cast<char*>(payload.data()), static_cast<std::streamsize>(payloadSize));
                    if (!f) return false;
                }
                if (fnv1a32(payload.data(), payload.size()) != hdr.checksum) return false;
                std::vector<AlbumShot> parsed;
                parsed.reserve(hdr.shotCount);
                size_t pos = 0;
                for (uint32_t i = 0; i < hdr.shotCount; ++i) {
                    if (m_stop.load()) return false;
                    if (pos >= payload.size()) return false;
                    const uint8_t flags = payload[pos++];
                    const bool useCapsa = (flags & 1u) != 0;
                    const bool isVideo  = (flags & 2u) != 0;
                    if (useCapsa) {
                        if (pos + sizeof(CapsAlbumFileId) > payload.size()) return false;
                        CapsAlbumEntry ent{};
                        std::memcpy(&ent.file_id, payload.data() + pos, sizeof(CapsAlbumFileId));
                        pos += sizeof(CapsAlbumFileId);
                        parsed.push_back(makeCapsaShot(ent, isVideo));
                    } else {
                        if (pos + 2 > payload.size()) return false;
                        const uint16_t len = static_cast<uint16_t>(payload[pos]) |
                                             (static_cast<uint16_t>(payload[pos + 1]) << 8);
                        pos += 2;
                        if (len > 1024 || pos + len > payload.size()) return false;
                        std::string p(reinterpret_cast<const char*>(payload.data() + pos), len);
                        pos += len;
                        parsed.push_back(parseFsShotPath(p, isVideo));
                    }
                }
                if (pos != payload.size()) return false;
                found = std::move(parsed);
                return true;
            };

            if (tryLoadCache(kAlbumIndexPath) || tryLoadCache(kAlbumIndexBak)) {
                if (m_stop.load()) return;
                std::lock_guard<std::mutex> lk(m_mutex);
                m_shots = std::move(found);
                m_failedUntil.clear();
                rebuildTitleIndexLocked();
                m_cachedSdCount = sdCount;
                m_cachedNandCount = nandCount;
                m_hasCachedCounts = true;
                return;
            }
        }

        // 1. Primary: Horizon OS caps:a service (gives exact ApplicationId per screenshot & movie!)
        // P1 FIX: capsaGetAlbumFileList returns entries oldest-first! Read the full list (up to 20,000
        // entries ~= 640 KiB transient buffer) and sort newest-first BEFORE capping at 2000 so recent
        // screenshots/videos are NEVER dropped on large albums.
        constexpr u64 kMaxRawCapsaEntries = 20000;
        const std::pair<CapsAlbumStorage, u64> storages[2] = {
            {CapsAlbumStorage_Sd, sdCount},
            {CapsAlbumStorage_Nand, nandCount}
        };
        for (const auto& [stor, count] : storages) {
            if (m_stop.load()) return;
            if (count == 0) continue;
            const u64 fetchCap = std::min<u64>(count, kMaxRawCapsaEntries);
            std::vector<CapsAlbumEntry> entries;
            try {
                entries.resize(fetchCap);
            } catch (const std::bad_alloc&) {
                continue;
            }
            u64 outCount = 0;
            Result listRc = MAKERESULT(Module_Libnx, LibnxError_NotFound);
            {
                std::lock_guard<std::mutex> capsaLk(m_capsaMutex);
                listRc = capsaGetAlbumFileList(stor, &outCount, entries.data(), fetchCap);
            }
            if (R_SUCCEEDED(listRc)) {
                found.reserve(found.size() + static_cast<size_t>(outCount));
                for (u64 i = 0; i < outCount && !m_stop.load(); ++i) {
                    const u8 c = entries[i].file_id.content;
                    if (c == CapsAlbumFileContents_ScreenShot ||
                        c == CapsAlbumFileContents_ExtraScreenShot) {
                        found.push_back(makeCapsaShot(entries[i], false));
                    } else if (c == CapsAlbumFileContents_Movie ||
                               c == CapsAlbumFileContents_ExtraMovie) {
                        found.push_back(makeCapsaShot(entries[i], true));
                    }
                }
            }
        }

        // 2. Fallback: filesystem scan if caps:a returned nothing (collect before sorting newest-first!)
        if (found.empty() && !m_stop.load()) {
            std::error_code ec;
            const char* roots[] = {
                "sdmc:/Nintendo/Album",
                "sdmc:/emuMMC/RAW1/Nintendo/Album",
                "sdmc:/emuMMC/SD00/Nintendo/Album"
            };
            for (const char* root : roots) {
                if (m_stop.load()) return;
                ec.clear();
                if (!fs::is_directory(root, ec) || ec) continue;
                fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
                fs::recursive_directory_iterator end;
                for (; !ec && it != end; it.increment(ec)) {
                    if (m_stop.load()) return;
                    std::error_code fec;
                    if (!it->is_regular_file(fec) || fec) continue;
                    auto ext = it->path().extension().string();
                    std::transform(ext.begin(), ext.end(), ext.begin(),
                                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                    if (ext == ".jpg" || ext == ".jpeg" || ext == ".png") {
                        found.push_back(parseFsShotPath(it->path().string(), false));
                    } else if (ext == ".mp4") {
                        found.push_back(parseFsShotPath(it->path().string(), true));
                    }
                    if (found.size() >= kMaxRawCapsaEntries) break;
                }
                if (!found.empty()) break;
            }
        }

        // Skip expensive O(N log N) sort & publish when stop was requested (L-09).
        if (m_stop.load()) return;

        std::sort(found.begin(), found.end(),
                  [](const AlbumShot& a, const AlbumShot& b) {
                      return a.sortKey > b.sortKey;
                  });
        if (found.size() > kMaxAlbumShots) {
            found.resize(kMaxAlbumShots);
        }

        if (m_stop.load()) return;

        std::vector<AlbumShot> cacheCopy;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            bool changed = (found.size() != m_shots.size());
            if (!changed) {
                for (size_t i = 0; i < found.size(); ++i) {
                    if (found[i].uniqueKey != m_shots[i].uniqueKey) {
                        changed = true;
                        break;
                    }
                }
            }
            if (changed || m_shots.empty()) {
                m_shots = std::move(found);
                m_failedUntil.clear();
                rebuildTitleIndexLocked();
            }
            if (capsaOk) {
                m_cachedSdCount = sdCount;
                m_cachedNandCount = nandCount;
                m_hasCachedCounts = true;
                cacheCopy = m_shots;
            }
        }
        if (capsaOk && !m_stop.load()) {
            saveAlbumIndexCache(sdCount, nandCount, cacheCopy);
        }
    });

    if (!m_decodeThread.joinable()) {
        m_decodeThread = std::thread(&AlbumManager::workerLoop, this);
    }
}

void AlbumManager::requestStop() {
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_stop.store(true);
    }
    m_decodeCv.notify_all();
}

void AlbumManager::shutdown() {
    requestStop();
    if (m_scanThread.joinable()) m_scanThread.join();
    if (m_decodeThread.joinable()) m_decodeThread.join();
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_jobs.clear();
        m_ready.clear();
        m_inFlight.clear();
        m_failedUntil.clear();
    }
    m_previewMap.clear();
    m_previewLru.clear();
    m_fullMap.clear();
    m_fullLru.clear();
}

std::vector<AlbumShot> AlbumManager::shotsSnapshot() const {
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_shots;
}

int AlbumManager::totalCount() const {
    std::lock_guard<std::mutex> lk(m_mutex);
    return static_cast<int>(m_shots.size());
}

bool AlbumManager::getShot(int index, AlbumShot& out) const {
    std::lock_guard<std::mutex> lk(m_mutex);
    if (index < 0 || index >= static_cast<int>(m_shots.size())) return false;
    out = m_shots[index];
    return true;
}

std::vector<int> AlbumManager::shotIndicesForTitle(uint64_t titleId) const {
    if (titleId == 0) return {};
    std::lock_guard<std::mutex> lk(m_mutex);
    auto it = m_byTitleId.find(titleId);
    if (it == m_byTitleId.end()) return {};
    return it->second;
}

int AlbumManager::shotCountForTitle(uint64_t titleId) const {
    if (titleId == 0) return 0;
    std::lock_guard<std::mutex> lk(m_mutex);
    auto it = m_byTitleId.find(titleId);
    return (it != m_byTitleId.end()) ? static_cast<int>(it->second.size()) : 0;
}

std::string AlbumManager::deleteShot(int index) {
    AlbumShot target;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (index < 0 || index >= static_cast<int>(m_shots.size()))
            return "Invalid album capture index.";
        target = m_shots[index];
    }

    if (target.useCapsa) {
        Result rc = MAKERESULT(Module_Libnx, LibnxError_NotFound);
        {
            std::lock_guard<std::mutex> capsaLk(m_capsaMutex);
            rc = capsaDeleteAlbumFile(&target.fileId);
        }
        if (R_FAILED(rc)) {
            char buf[64]{};
            std::snprintf(buf, sizeof(buf), "Delete failed (0x%08X)", rc);
            return buf;
        }
    } else if (!target.path.empty()) {
        std::error_code ec;
        if (!fs::remove(target.path, ec) || ec) {
            return "Could not delete file from microSD.";
        }
    } else {
        return "Nothing to delete.";
    }

    switchu::commitSdCard("album_delete");

    const std::string pKey = "P:" + target.uniqueKey;
    const std::string fKey = "F:" + target.uniqueKey;
    if (auto it = m_previewMap.find(pKey); it != m_previewMap.end()) {
        m_previewLru.erase(it->second);
        m_previewMap.erase(it);
    }
    if (auto it = m_fullMap.find(fKey); it != m_fullMap.end()) {
        m_fullLru.erase(it->second);
        m_fullMap.erase(it);
    }

    bool updateCache = false;
    uint64_t sdCnt = 0, nandCnt = 0;
    std::vector<AlbumShot> cacheShots;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (index >= 0 && index < static_cast<int>(m_shots.size()) &&
            m_shots[index].uniqueKey == target.uniqueKey) {
            m_shots.erase(m_shots.begin() + index);
            rebuildTitleIndexLocked();
            if (m_hasCachedCounts && target.useCapsa) {
                const auto stg = static_cast<CapsAlbumStorage>(target.fileId.storage);
                if (stg == CapsAlbumStorage_Sd && m_cachedSdCount > 0) --m_cachedSdCount;
                else if (stg == CapsAlbumStorage_Nand && m_cachedNandCount > 0) --m_cachedNandCount;
                sdCnt = m_cachedSdCount;
                nandCnt = m_cachedNandCount;
                cacheShots = m_shots;
                updateCache = true;
            }
        }
    }
    if (updateCache) {
        saveAlbumIndexCache(sdCnt, nandCnt, cacheShots);
    } else {
        std::error_code ec;
        fs::remove(kAlbumIndexPath, ec);
    }
    return {};
}

std::string AlbumManager::resolveVideoPath(int index) const {
    AlbumShot shot;
    if (!getShot(index, shot) || !shot.isVideo) return {};
    if (!shot.path.empty()) return shot.path;
    if (shot.useCapsa) return findAlbumMovieOnSd(shot.fileId);
    return {};
}

void AlbumManager::workerLoop() {
    moveToWorkerCores();
    std::vector<uint8_t> capsaBuf;

    while (!m_stop.load()) {
        DecodeJob job;
        try {
        {
            std::unique_lock<std::mutex> lk(m_mutex);
            if (m_jobs.empty() && !capsaBuf.empty()) {
                // Free 1 MiB scratch buffer after 3s idle so memory stays tiny outside Snapshots
                if (!m_decodeCv.wait_for(lk, std::chrono::seconds(3), [this] { return m_stop.load() || !m_jobs.empty(); })) {
                    std::vector<uint8_t>().swap(capsaBuf);
                }
            }
            m_decodeCv.wait(lk, [this] { return m_stop.load() || !m_jobs.empty(); });
            if (m_stop.load()) break;
            job = std::move(m_jobs.front());
            m_jobs.pop_front();
        }

        img::DecodedImage decoded;
        if (job.useCapsa) {
            constexpr size_t kMaxCapsaImageBytes = 4u * 1024u * 1024u; // 4 MiB cap for high-res/custom PNGs
            constexpr size_t kFallbackCapsaBytes = 512u * 1024u;
            const bool wantThumbOnly = (job.isVideo || job.maxSide <= 640);

            auto loadFullViaCapsa = [&](u64& outSize) -> Result {
                u64 fileSize = 0;
                Result szRc = MAKERESULT(Module_Libnx, LibnxError_NotFound);
                {
                    std::lock_guard<std::mutex> capsaLk(m_capsaMutex);
                    szRc = capsaGetAlbumFileSize(&job.fileId, &fileSize);
                }
                const bool knownSize = R_SUCCEEDED(szRc) && fileSize > 32 && fileSize <= kMaxCapsaImageBytes;
                const size_t needBuf = knownSize ? static_cast<size_t>(fileSize) : kFallbackCapsaBytes;
                if (capsaBuf.size() < needBuf) capsaBuf.resize(needBuf);

                Result loadRc = MAKERESULT(Module_Libnx, LibnxError_NotFound);
                {
                    std::lock_guard<std::mutex> capsaLk(m_capsaMutex);
                    loadRc = capsaLoadAlbumFile(&job.fileId, &outSize, capsaBuf.data(), capsaBuf.size());
                }
                if ((R_FAILED(loadRc) || outSize <= 32) && !knownSize && capsaBuf.size() < kMaxCapsaImageBytes) {
                    capsaBuf.resize(kMaxCapsaImageBytes);
                    outSize = 0;
                    std::lock_guard<std::mutex> capsaLk(m_capsaMutex);
                    loadRc = capsaLoadAlbumFile(&job.fileId, &outSize, capsaBuf.data(), capsaBuf.size());
                }
                return loadRc;
            };

            u64 outSize = 0;
            Result rc = MAKERESULT(Module_Libnx, LibnxError_NotFound);
            if (wantThumbOnly) {
                // Fast Horizon native thumbnail (~12 KB, 15x faster than full 1280x720 decode!)
                constexpr size_t kThumbBufBytes = 256u * 1024u;
                if (capsaBuf.size() < kThumbBufBytes) capsaBuf.resize(kThumbBufBytes);
                {
                    std::lock_guard<std::mutex> capsaLk(m_capsaMutex);
                    rc = capsaLoadAlbumFileThumbnail(&job.fileId, &outSize, capsaBuf.data(), capsaBuf.size());
                }
                if ((R_FAILED(rc) || outSize <= 32) && !job.isVideo) {
                    outSize = 0;
                    rc = loadFullViaCapsa(outSize);
                }
            } else {
                rc = loadFullViaCapsa(outSize);
            }
            if (R_SUCCEEDED(rc) && outSize > 32 && outSize <= capsaBuf.size()) {
                decoded = img::decodeMemory(capsaBuf.data(), static_cast<size_t>(outSize), job.maxSide);
            }
            if (capsaBuf.capacity() > kFallbackCapsaBytes) {
                std::vector<uint8_t>().swap(capsaBuf);
            }
        } else if (!job.isVideo) {
            decoded = img::decodeFile(job.path, job.maxSide);
        }

        {
            std::lock_guard<std::mutex> lk(m_mutex);
            const bool isFull = (job.maxSide > 640);
            if (decoded.valid() && !m_stop.load()) {
                m_ready.push_back({job.key, isFull, std::move(decoded), 0});
            } else {
                m_inFlight.erase(job.key);
                if (!m_stop.load()) {
                    // Never ban full-res for 5 minutes: short 5s backoff allows quick recovery from transient errors.
                    m_failedUntil[job.key] = albumNowSec() + (isFull ? 5 : 300);
                }
            }
        }
        } catch (const std::bad_alloc&) {
            std::vector<uint8_t>().swap(capsaBuf);
            if (!job.key.empty()) {
                const bool isFull = (job.maxSide > 640);
                std::lock_guard<std::mutex> lk(m_mutex);
                m_inFlight.erase(job.key);
                m_failedUntil[job.key] = albumNowSec() + (isFull ? 3 : 15);
            }
            svcSleepThread(50'000'000ULL);
        } catch (...) {
            if (!job.key.empty()) {
                const bool isFull = (job.maxSide > 640);
                std::lock_guard<std::mutex> lk(m_mutex);
                m_inFlight.erase(job.key);
                m_failedUntil[job.key] = albumNowSec() + (isFull ? 5 : 30);
            }
            svcSleepThread(20'000'000ULL);
        }
    }
}

void AlbumManager::pumpUploads(nxui::GpuDevice& gpu, nxui::Renderer& ren, int maxPerFrame) {
    for (int i = 0; i < maxPerFrame; ++i) {
        DecodedReady item;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            if (m_ready.empty()) break;
            item = std::move(m_ready.front());
            m_ready.pop_front();
            // Keep m_inFlight[item.key] active while deferred for retry; erase on upload or final drop.
        }

        if (item.fullRes) {
            // Evict older full-res textures BEFORE uploading so deko3d VRAM headroom is freed first.
            while (m_fullLru.size() > kMaxFullCached - 1) {
                m_fullMap.erase(m_fullLru.back().key);
                m_fullLru.pop_back();
            }
        }

        auto tex = std::make_unique<nxui::Texture>();
        if (!tex->loadFromPixels(gpu, ren, item.img.rgba.data(), item.img.width, item.img.height)) {
            if (item.fullRes) {
                m_fullMap.clear();
                m_fullLru.clear();
                if (item.key.size() > 2 && item.key[0] == 'F' && item.key[1] == ':') {
                    const std::string keepPreview = "P:" + item.key.substr(2);
                    if (auto pit = m_previewMap.find(keepPreview); pit != m_previewMap.end()) {
                        m_previewLru.splice(m_previewLru.begin(), m_previewLru, pit->second);
                    }
                }
                while (m_previewLru.size() > 8) {
                    m_previewMap.erase(m_previewLru.back().key);
                    m_previewLru.pop_back();
                }
                if (item.uploadRetries < 3) {
                    ++item.uploadRetries;
                    std::lock_guard<std::mutex> lk(m_mutex);
                    m_ready.push_front(std::move(item));
                    // Break so deko3d finishes the frame and retires freed MemBlocks before retrying next frame.
                    break;
                }
                std::lock_guard<std::mutex> lk(m_mutex);
                m_inFlight.erase(item.key);
                m_failedUntil[item.key] = albumNowSec() + 3;
                continue;
            }
            // Back off 30s on preview VRAM exhaustion so failed uploads don't trigger 60 FPS decode storms (M-04).
            std::lock_guard<std::mutex> lk(m_mutex);
            m_inFlight.erase(item.key);
            m_failedUntil[item.key] = albumNowSec() + 30;
            continue;
        }

        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_inFlight.erase(item.key);
        }

        auto& lru = item.fullRes ? m_fullLru : m_previewLru;
        auto& map = item.fullRes ? m_fullMap : m_previewMap;
        const size_t maxKeep = item.fullRes ? kMaxFullCached : kMaxPreviewCached;

        auto it = map.find(item.key);
        if (it != map.end()) {
            it->second->tex = std::move(tex);
            lru.splice(lru.begin(), lru, it->second);
        } else {
            lru.push_front({item.key, std::move(tex)});
            map[item.key] = lru.begin();
            while (lru.size() > maxKeep) {
                map.erase(lru.back().key);
                lru.pop_back();
            }
        }
    }
}

void AlbumManager::prioritizeFullscreen(int index) {
    bool wakeDecode = false;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (index < 0 || index >= static_cast<int>(m_shots.size())) return;
        const std::string fKey = "F:" + m_shots[index].uniqueKey;
        m_failedUntil.erase(fKey);

        for (auto it = m_jobs.begin(); it != m_jobs.end();) {
            if (it->key.rfind("F:", 0) == 0 && it->key != fKey) {
                m_inFlight.erase(it->key);
                it = m_jobs.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = m_jobs.begin(); it != m_jobs.end(); ++it) {
            if (it->key == fKey) {
                if (it != m_jobs.begin()) {
                    DecodeJob promoted = std::move(*it);
                    m_jobs.erase(it);
                    m_jobs.push_front(std::move(promoted));
                    wakeDecode = true;
                }
                break;
            }
        }
    }
    if (wakeDecode) m_decodeCv.notify_one();
}

const nxui::Texture* AlbumManager::getTexture(int index, bool fullRes) {
    AlbumShot shot;
    if (!getShot(index, shot)) return nullptr;

    const int maxSide = fullRes ? 1280 : 640;
    const std::string key = (fullRes ? "F:" : "P:") + shot.uniqueKey;
    auto& lru = fullRes ? m_fullLru : m_previewLru;
    auto& map = fullRes ? m_fullMap : m_previewMap;

    auto it = map.find(key);
    if (it != map.end()) {
        lru.splice(lru.begin(), lru, it->second);
        return it->second->tex.get();
    }

    bool wakeDecode = false;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        const int64_t nowSec = albumNowSec();
        auto evictOneQueuedLocked = [&](bool allowEvictFull) -> bool {
            // Evict the oldest "P:" thumbnail job first so active "F:" jobs are never dropped behind previews.
            for (auto rit = m_jobs.rbegin(); rit != m_jobs.rend(); ++rit) {
                if (rit->key.rfind("P:", 0) == 0) {
                    auto fwd = std::next(rit).base();
                    m_inFlight.erase(fwd->key);
                    m_jobs.erase(fwd);
                    return true;
                }
            }
            if (allowEvictFull && !m_jobs.empty()) {
                m_inFlight.erase(m_jobs.back().key);
                m_jobs.pop_back();
                return true;
            }
            return false;
        };

        auto enqueuePriority = [&](const std::string& jkey, int jmax, bool placeBehindFull) {
            if (auto fit = m_failedUntil.find(jkey); fit != m_failedUntil.end()) {
                if (nowSec < fit->second) return;
                m_failedUntil.erase(fit);
            }
            if (m_inFlight.find(jkey) != m_inFlight.end()) {
                if (jmax > 640) {
                    for (auto jit = m_jobs.begin(); jit != m_jobs.end(); ++jit) {
                        if (jit->key == jkey) {
                            if (jit != m_jobs.begin()) {
                                DecodeJob promoted = std::move(*jit);
                                m_jobs.erase(jit);
                                m_jobs.push_front(std::move(promoted));
                                wakeDecode = true;
                            }
                            break;
                        }
                    }
                }
                return;
            }
            if (m_jobs.size() >= 10) {
                if (!evictOneQueuedLocked(jmax > 640)) {
                    return;
                }
            }
            m_inFlight[jkey] = true;
            DecodeJob job{jkey, shot.useCapsa, shot.isVideo, shot.fileId, shot.path, jmax};
            if (placeBehindFull) {
                auto insPos = m_jobs.begin();
                while (insPos != m_jobs.end() && insPos->key.rfind("F:", 0) == 0) {
                    ++insPos;
                }
                m_jobs.insert(insPos, std::move(job));
            } else {
                m_jobs.push_front(std::move(job));
            }
            wakeDecode = true;
        };

        enqueuePriority(key, maxSide, !fullRes);
        // When requesting full-res and preview isn't cached yet, queue preview BEHIND full-res
        // so full-res decodes immediately and never gets evicted behind thumbnails.
        if (fullRes) {
            const std::string pKey = "P:" + shot.uniqueKey;
            if (m_previewMap.find(pKey) == m_previewMap.end()) {
                enqueuePriority(pKey, 640, true);
            }
        }
    }
    if (wakeDecode) m_decodeCv.notify_one();

    // Never flash black in fullscreen while full-res decodes: return preview texture as fallback!
    if (fullRes) {
        const std::string pKey = "P:" + shot.uniqueKey;
        auto pit = m_previewMap.find(pKey);
        if (pit != m_previewMap.end()) {
            m_previewLru.splice(m_previewLru.begin(), m_previewLru, pit->second);
            return pit->second->tex.get();
        }
    }
    return nullptr;
}

void AlbumManager::trimTextures() {
    // Only trim large 1280x720 fullscreen textures; keep tiny 320x180 preview thumbnails warm for instant reopen!
    m_fullMap.clear();
    m_fullLru.clear();
}

} // namespace chrysalis
