#include "services/LibraryManager.hpp"
#include "core/WorkerAffinity.hpp"
#include <switchu/control_cache.hpp>
#include <switchu/ns_ext.hpp>
#include <switchu/sd_commit.hpp>
#include <switchu/smi_protocol.hpp>
#include <switchu/software_move.hpp>
#include <nlohmann/json.hpp>
#include <switch.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <set>
#include <unordered_set>

namespace fs = std::filesystem;

namespace chrysalis {

namespace {

std::string toLowerStr(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string normAlphaNum(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (std::isalnum(c)) out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

std::string firstExisting(const std::vector<std::string>& paths) {
    struct stat st{};
    for (const auto& p : paths) {
        if (!p.empty() && ::stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 64)
            return p;
    }
    return {};
}

// One-pass POSIX readdir index for a directory: maps lowercase stem -> full file path
// Preferred extensions (earlier in exts) win over later ones. Turns 24 stat() calls/ROM into 1 readdir!
std::unordered_map<std::string, std::string> indexAssetDirByStem(
    const std::string& dir, std::initializer_list<const char*> exts) {
    std::unordered_map<std::string, std::string> bestPath;
    std::unordered_map<std::string, int> bestRank;
    DIR* d = ::opendir(dir.c_str());
    if (!d) return bestPath;
    while (struct dirent* de = ::readdir(d)) {
        const char* name = de->d_name;
        if (!name || name[0] == '.') continue;
        const char* dot = std::strrchr(name, '.');
        if (!dot || dot == name) continue;
        std::string ext = toLowerStr(dot);
        int rank = -1;
        int idx = 0;
        for (const char* want : exts) {
            if (ext == want) { rank = idx; break; }
            ++idx;
        }
        if (rank < 0) continue;
        std::string stemLow = toLowerStr(std::string(name, static_cast<size_t>(dot - name)));
        auto it = bestRank.find(stemLow);
        if (it == bestRank.end() || rank < it->second) {
            bestRank[stemLow] = rank;
            bestPath[stemLow] = dir + "/" + name;
        }
    }
    ::closedir(d);
    return bestPath;
}

struct DaemonCatalogRow {
    uint64_t titleId = 0;
    uint32_t viewFlags = 0;
    std::string name;
};

bool loadDaemonAppCatalog(std::vector<DaemonCatalogRow>& out) {
    out.clear();
    static constexpr const char* kPaths[] = {
        "sdmc:/config/ChrysalisNX/applist.bin",
        "sdmc:/config/ChrysalisNX/applist.bak",
        "sdmc:/config/SwitchU/applist.bin",
        "sdmc:/config/SwitchU/applist.bak",
    };
    std::string bytes;
    for (const char* p : kPaths) {
        std::ifstream f(p, std::ios::binary | std::ios::ate);
        if (!f.is_open()) continue;
        const std::streamoff sz = f.tellg();
        if (sz < static_cast<std::streamoff>(sizeof(uint32_t)) || sz > 8 * 1024 * 1024)
            continue;
        f.seekg(0, std::ios::beg);
        bytes.resize(static_cast<size_t>(sz));
        if (f.read(bytes.data(), sz)) break;
        bytes.clear();
    }
    if (bytes.size() < sizeof(uint32_t)) return false;

    uint32_t count = 0;
    std::memcpy(&count, bytes.data(), sizeof(count));
    if (count == 0 || count > 2048 ||
        bytes.size() < sizeof(count) + static_cast<size_t>(count) * sizeof(switchu::smi::AppEntryHeader))
        return false;

    out.reserve(count);
    size_t pos = sizeof(count);
    for (uint32_t i = 0; i < count; ++i) {
        switchu::smi::AppEntryHeader eh{};
        if (pos + sizeof(eh) > bytes.size()) break;
        std::memcpy(&eh, bytes.data() + pos, sizeof(eh));
        pos += sizeof(eh);
        const size_t payload = static_cast<size_t>(eh.name_len) + eh.icon_data_len;
        if (eh.name_len > 0x200 || eh.icon_data_len > 0x40000 || pos + payload > bytes.size())
            break;
        DaemonCatalogRow row;
        row.titleId = eh.title_id;
        row.viewFlags = eh.view_flags;
        if (eh.name_len > 0) {
            row.name.assign(bytes.data() + pos, eh.name_len);
        }
        pos += payload;
        if (row.titleId != 0) out.push_back(std::move(row));
    }
    return !out.empty();
}

std::string cleanSingleLineStr(const char* raw, size_t maxLen) {
    std::string s;
    bool prevSp = true;
    for (size_t k = 0; k < maxLen && raw[k] != '\0'; ++k) {
        unsigned char c = static_cast<unsigned char>(raw[k]);
        if (c == '\r' || c == '\n' || c == '\t') {
            if (!prevSp) { s.push_back(' '); prevSp = true; }
        } else if (c >= 0x20) {
            s.push_back(static_cast<char>(c));
            prevSp = (c == ' ');
        }
    }
    while (!s.empty() && s.back() == ' ') s.pop_back();
    return s;
}

bool isHexTidString(const std::string& s, uint64_t tid) {
    if (s.empty()) return true;
    char hex[20]{};
    std::snprintf(hex, sizeof(hex), "%016lX", static_cast<unsigned long>(tid));
    return s == hex;
}

void applyViewFlagsToEntry(LibraryEntry& e, uint32_t flags) {
    e.viewFlags        = flags;
    e.isGameCard       = switchu::ns::viewHasFlag(flags, switchu::ns::AppViewFlag_IsGameCard);
    e.gameCardInserted = switchu::ns::viewHasFlag(flags, switchu::ns::AppViewFlag_IsGameCardInserted);
    e.isDownloading    = switchu::ns::viewHasFlag(flags, switchu::ns::AppViewFlag_IsDownloading);
    e.needsUpdate      = switchu::ns::viewHasFlag(flags, switchu::ns::AppViewFlag_NeedsUpdate);
}

struct IconRawHeader {
    uint32_t magic = 0x4349434Eu; // "NCIC"
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t pad = 0;
    uint64_t sourceSize = 0;
};
static_assert(sizeof(IconRawHeader) == 24);

std::string iconRawCachePath(uint64_t titleId) {
    char buf[96]{};
    std::snprintf(buf, sizeof(buf), "sdmc:/config/ChrysalisNX/icon_cache/%016lX.raw",
                  static_cast<unsigned long>(titleId));
    return buf;
}

uint64_t extraIconCacheId(const std::string& key) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : key) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h | (1ULL << 63); // Bit 63 avoids any collision with Switch retail Title IDs
}

struct CachedExtraRecord {
    uint8_t kind = 0;
    uint8_t hasForwarder = 0;
    uint64_t fileSize = 0;
    int64_t fileMtime = 0;
    std::string key;
    std::string title;
    std::string englishTitle;
    std::string publisher;
    std::string version;
    std::string platform;
    std::string ticoSystem;
    std::string nroPath;
    std::string romPath;
    std::string customIconPath;
    std::string customHeroPath;
    std::string customLogoPath;
    std::string customCoverPath;

    bool operator==(const CachedExtraRecord& o) const {
        return kind == o.kind && hasForwarder == o.hasForwarder &&
               fileSize == o.fileSize && fileMtime == o.fileMtime &&
               key == o.key && title == o.title && englishTitle == o.englishTitle &&
               publisher == o.publisher && version == o.version && platform == o.platform &&
               ticoSystem == o.ticoSystem && nroPath == o.nroPath &&
               romPath == o.romPath && customIconPath == o.customIconPath &&
               customHeroPath == o.customHeroPath && customLogoPath == o.customLogoPath &&
               customCoverPath == o.customCoverPath;
    }
};

constexpr const char* kExtrasCachePath = "sdmc:/config/ChrysalisNX/extras_cache.bin";
constexpr uint32_t kExtrasCacheMagic = 0x58454843u; // "CHEX"
constexpr uint32_t kExtrasCacheVer   = 2u;

bool writeBinStr(FILE* f, const std::string& s) {
    const uint32_t len = static_cast<uint32_t>(std::min<size_t>(s.size(), 4096));
    if (std::fwrite(&len, sizeof(len), 1, f) != 1) return false;
    return len == 0 || std::fwrite(s.data(), 1, len, f) == len;
}

bool readBinStr(FILE* f, std::string& s) {
    uint32_t len = 0;
    if (std::fread(&len, sizeof(len), 1, f) != 1 || len > 4096) return false;
    s.resize(len);
    return len == 0 || std::fread(s.data(), 1, len, f) == len;
}

bool loadExtrasCache(std::vector<CachedExtraRecord>& out) {
    out.clear();
    FILE* f = std::fopen(kExtrasCachePath, "rb");
    if (!f) return false;
    uint32_t hdr[3]{};
    if (std::fread(hdr, sizeof(uint32_t), 3, f) != 3 ||
        hdr[0] != kExtrasCacheMagic || hdr[1] != kExtrasCacheVer || hdr[2] > 4096) {
        std::fclose(f);
        return false;
    }
    const uint32_t count = hdr[2];
    out.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        CachedExtraRecord r{};
        uint8_t flags[2]{};
        if (std::fread(flags, 1, 2, f) != 2 ||
            std::fread(&r.fileSize, sizeof(r.fileSize), 1, f) != 1 ||
            std::fread(&r.fileMtime, sizeof(r.fileMtime), 1, f) != 1 ||
            !readBinStr(f, r.key) || !readBinStr(f, r.title) || !readBinStr(f, r.englishTitle) ||
            !readBinStr(f, r.publisher) || !readBinStr(f, r.version) ||
            !readBinStr(f, r.platform) || !readBinStr(f, r.ticoSystem) ||
            !readBinStr(f, r.nroPath) || !readBinStr(f, r.romPath) ||
            !readBinStr(f, r.customIconPath) || !readBinStr(f, r.customHeroPath) ||
            !readBinStr(f, r.customLogoPath) || !readBinStr(f, r.customCoverPath)) {
            std::fclose(f);
            out.clear();
            return false;
        }
        r.kind = flags[0];
        r.hasForwarder = flags[1];
        out.push_back(std::move(r));
    }
    std::fclose(f);
    return !out.empty();
}

void saveExtrasCache(const std::vector<CachedExtraRecord>& recs) {
    std::error_code ec;
    fs::create_directories("sdmc:/config/ChrysalisNX", ec);
    const std::string tmp = std::string(kExtrasCachePath) + ".tmp";
    FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) return;
    const uint32_t hdr[3] = {kExtrasCacheMagic, kExtrasCacheVer, static_cast<uint32_t>(recs.size())};
    bool ok = (std::fwrite(hdr, sizeof(uint32_t), 3, f) == 3);
    for (const auto& r : recs) {
        if (!ok) break;
        const uint8_t flags[2] = {r.kind, r.hasForwarder};
        ok = (std::fwrite(flags, 1, 2, f) == 2) &&
             (std::fwrite(&r.fileSize, sizeof(r.fileSize), 1, f) == 1) &&
             (std::fwrite(&r.fileMtime, sizeof(r.fileMtime), 1, f) == 1) &&
             writeBinStr(f, r.key) && writeBinStr(f, r.title) && writeBinStr(f, r.englishTitle) &&
             writeBinStr(f, r.publisher) && writeBinStr(f, r.version) &&
             writeBinStr(f, r.platform) && writeBinStr(f, r.ticoSystem) &&
             writeBinStr(f, r.nroPath) && writeBinStr(f, r.romPath) &&
             writeBinStr(f, r.customIconPath) && writeBinStr(f, r.customHeroPath) &&
             writeBinStr(f, r.customLogoPath) && writeBinStr(f, r.customCoverPath);
    }
    const bool flushOk = (std::fflush(f) == 0);
    const bool closeOk = (std::fclose(f) == 0);
    if (ok && flushOk && closeOk) {
        fs::remove(kExtrasCachePath, ec);
        ec.clear();
        fs::rename(tmp, kExtrasCachePath, ec);
    } else {
        fs::remove(tmp, ec);
    }
}

std::unique_ptr<LibraryEntry> entryFromCachedExtra(const CachedExtraRecord& r) {
    auto ent = std::make_unique<LibraryEntry>();
    ent->kind = (r.kind == static_cast<uint8_t>(EntryKind::TicoRom))
              ? EntryKind::TicoRom : EntryKind::HomebrewNro;
    ent->hasForwarder = (r.hasForwarder != 0);
    ent->key = r.key;
    ent->title = r.title;
    ent->englishTitle = r.englishTitle;
    ent->publisher = r.publisher;
    ent->version = r.version;
    ent->platform = r.platform;
    ent->ticoSystem = r.ticoSystem;
    ent->nroPath = r.nroPath;
    ent->romPath = r.romPath;
    ent->customIconPath = r.customIconPath;
    ent->customHeroPath = r.customHeroPath;
    ent->customLogoPath = r.customLogoPath;
    ent->customCoverPath = r.customCoverPath;
    return ent;
}

bool tryLoadIconRawCache(uint64_t titleId, uint64_t expectedSrcSize, img::DecodedImage& out) {
    if (titleId == 0) return false;
    const std::string p = iconRawCachePath(titleId);
    const int fd = ::open(p.c_str(), O_RDONLY);
    if (fd < 0) return false;
    IconRawHeader hdr{};
    if (::read(fd, &hdr, sizeof(hdr)) != static_cast<ssize_t>(sizeof(hdr)) ||
        hdr.magic != 0x4349434Eu || hdr.width == 0 || hdr.height == 0 ||
        hdr.width > 256 || hdr.height > 256 ||
        (expectedSrcSize != 0 && hdr.sourceSize != expectedSrcSize)) {
        ::close(fd);
        return false;
    }
    const size_t bytes = static_cast<size_t>(hdr.width) * hdr.height * 4u;
    std::vector<uint8_t> rgba(bytes);
    size_t gotTotal = 0;
    while (gotTotal < bytes) {
        const ssize_t n = ::read(fd, rgba.data() + gotTotal, bytes - gotTotal);
        if (n <= 0) { ::close(fd); return false; }
        gotTotal += static_cast<size_t>(n);
    }
    ::close(fd);
    out.width = static_cast<int>(hdr.width);
    out.height = static_cast<int>(hdr.height);
    out.rgba = std::move(rgba);
    return out.valid();
}

void saveIconRawCache(uint64_t titleId, uint64_t srcSize, const img::DecodedImage& im) {
    if (titleId == 0 || !im.valid() || im.width > 256 || im.height > 256) return;
    static bool s_dirMade = false;
    if (!s_dirMade) {
        std::error_code ec;
        fs::create_directories("sdmc:/config/ChrysalisNX/icon_cache", ec);
        s_dirMade = true;
    }
    const std::string dst = iconRawCachePath(titleId);
    const std::string tmp = dst + ".tmp";
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    IconRawHeader hdr{};
    hdr.width = static_cast<uint32_t>(im.width);
    hdr.height = static_cast<uint32_t>(im.height);
    hdr.sourceSize = srcSize;
    bool ok = (::write(fd, &hdr, sizeof(hdr)) == static_cast<ssize_t>(sizeof(hdr)));
    if (ok) {
        size_t sent = 0;
        const size_t total = im.rgba.size();
        while (sent < total) {
            const ssize_t n = ::write(fd, im.rgba.data() + sent, total - sent);
            if (n <= 0) { ok = false; break; }
            sent += static_cast<size_t>(n);
        }
    }
    ::close(fd);
    std::error_code ec;
    if (ok) {
        fs::remove(dst, ec);
        ec.clear();
        fs::rename(tmp, dst, ec);
    } else {
        fs::remove(tmp, ec);
    }
}

uint64_t makeIconSourceSig(const std::string& path, uint64_t fileSize, int64_t mtime) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : path) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    h ^= fileSize + 0x9E3779B97F4A7C15ULL;
    h *= 1099511628211ULL;
    h ^= static_cast<uint64_t>(mtime);
    h *= 1099511628211ULL;
    return h ? h : 1ULL;
}

std::string sanitizeArtKeyLib(const std::string& key) {
    std::string out;
    out.reserve(key.size());
    for (unsigned char c : key) {
        if (std::isalnum(c) || c == '_' || c == '-') out.push_back(static_cast<char>(c));
        else out.push_back('_');
    }
    if (out.size() > 64) out = out.substr(out.size() - 64);
    return out;
}

std::string findCustomArtIconByKey(const std::string& key) {
    if (key.empty()) return {};
    const std::string dir = std::string(Config::kCustomArtDir) + "/" + sanitizeArtKeyLib(key);
    return firstExisting({
        dir + "/icon.img",
        dir + "/icon.png",
        dir + "/icon.jpg",
        dir + "/icon.jpeg",
        dir + "/icon.webp",
    });
}

std::string findSwitchCustomIcon(uint64_t titleId) {
    if (titleId == 0) return {};
    char tidHex[20]{};
    std::snprintf(tidHex, sizeof(tidHex), "%016lX", static_cast<unsigned long>(titleId));
    const std::string caDir = std::string(Config::kCustomArtDir) + "/" + tidHex;
    const std::string suDir = std::string("sdmc:/config/SwitchU/steamgriddb/") + tidHex;
    const std::string cxDir = std::string("sdmc:/config/CardsNX/steamgriddb/") + tidHex;
    const std::string cnDir = std::string(Config::kSgdbCacheDir) + "/" + tidHex;
    return firstExisting({
        caDir + "/icon.img",
        caDir + "/icon.png",
        caDir + "/icon.jpg",
        caDir + "/icon.jpeg",
        caDir + "/icon.webp",
        cnDir + "/icon.img",
        suDir + "/gridsquare.img",
        suDir + "/icon.img",
        cxDir + "/gridsquare.img",
        cxDir + "/icon.img",
        switchu::control_cache::iconPath(titleId),
    });
}

std::vector<std::string> splitAlphaNumTokens(const std::string& s) {
    std::vector<std::string> tokens;
    std::string cur;
    for (unsigned char c : s) {
        if (std::isalnum(c)) {
            cur.push_back(static_cast<char>(std::tolower(c)));
        } else if (!cur.empty()) {
            tokens.push_back(std::move(cur));
            cur.clear();
        }
    }
    if (!cur.empty()) tokens.push_back(std::move(cur));
    return tokens;
}

bool hasExactToken(const std::vector<std::string>& tokens,
                   std::initializer_list<const char*> needles) {
    for (const auto& t : tokens) {
        for (const char* n : needles) {
            if (t == n) return true;
        }
    }
    return false;
}

bool hasTokenPhrase(const std::vector<std::string>& tokens,
                    std::initializer_list<const char*> phrase) {
    const size_t n = phrase.size();
    if (n == 0 || tokens.size() < n) return false;
    for (size_t i = 0; i + n <= tokens.size(); ++i) {
        size_t j = 0;
        bool ok = true;
        for (const char* w : phrase) {
            if (tokens[i + j] != w) { ok = false; break; }
            ++j;
        }
        if (ok) return true;
    }
    return false;
}

std::string cleanRomStemTitle(const std::string& stem) {
    std::string cleaned;
    cleaned.reserve(stem.size());
    int pDepth = 0, bDepth = 0;
    for (char c : stem) {
        if (c == '(') { ++pDepth; continue; }
        if (c == ')' && pDepth > 0) { --pDepth; continue; }
        if (c == '[') { ++bDepth; continue; }
        if (c == ']' && bDepth > 0) { --bDepth; continue; }
        if (pDepth > 0 || bDepth > 0) continue;
        cleaned.push_back(c == '_' ? ' ' : c);
    }
    std::string out;
    bool prevSpace = true;
    for (unsigned char c : cleaned) {
        if (std::isspace(c)) {
            if (!prevSpace) { out.push_back(' '); prevSpace = true; }
        } else {
            out.push_back(static_cast<char>(c));
            prevSpace = false;
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out.empty() ? stem : out;
}

bool isValidRomExt(const std::string& extLower) {
    static const std::set<std::string> kExts = {
        ".nds", ".3ds", ".cci", ".cxi", ".3dsx", ".zcci", ".zcxi",
        ".gba", ".gbc", ".gb", ".sfc", ".smc", ".nes", ".n64", ".z64", ".v64",
        ".iso", ".cso", ".zso", ".gz", ".chd", ".cue", ".bin", ".pbp", ".mdf", ".img", ".nrg",
        ".rvz", ".gcm", ".wbfs", ".wia", ".gcz", ".ciso", ".m3u",
        ".md", ".gen", ".sms", ".gg", ".pce", ".ngp", ".ngc", ".ws", ".wsc",
        ".zip", ".7z"
    };
    return kExts.count(extLower) > 0;
}

struct SystemMeta {
    const char* displayName;
    uint32_t colTop;
    uint32_t colBot;
    uint32_t glyph;
};

SystemMeta metaForTicoSystem(const std::string& sys) {
    if (sys == "nds")     return {"Nintendo DS",  0xFF6B8BFFu, 0xE2456EFFu, 0xE338u}; // Coral pink
    if (sys == "3ds")     return {"Nintendo 3DS", 0xFF7B54FFu, 0xE55039FFu, 0xEA28u}; // Sunset coral-red
    if (sys == "gba")     return {"Game Boy Adv", 0x7A68F8FFu, 0x5846DCFFu, 0xE338u}; // Indigo
    if (sys == "gbc" || sys == "gb")
                          return {"Game Boy",     0xFFD04DFFu, 0xEE9F1CFFu, 0xE338u}; // Butter gold
    if (sys == "psp")     return {"PSP",          0x4BA6F8FFu, 0x2A7CE2FFu, 0xEA28u}; // Sky blue
    if (sys == "psx" || sys == "ps1")
                          return {"PlayStation",  0x667892FFu, 0x45566EFFu, 0xEA28u}; // Steel blue
    if (sys == "ps2")     return {"PlayStation 2",0x3D6CF8FFu, 0x2246C4FFu, 0xEA28u}; // Cobalt
    if (sys == "n64")     return {"Nintendo 64",  0x36D98BFFu, 0x1BAE68FFu, 0xEA28u}; // Emerald
    if (sys == "snes")    return {"SNES",         0x9B72F8FFu, 0x744CD8FFu, 0xEA28u}; // Lavender
    if (sys == "nes")     return {"NES",          0xF05E68FFu, 0xC93844FFu, 0xE338u}; // Retro red
    if (sys == "gc" || sys == "gamecube")
                          return {"GameCube",     0x7E5CEEFFu, 0x5B39CCFFu, 0xEA28u}; // Cube purple
    if (sys == "wii")     return {"Wii",          0x58C6F8FFu, 0x329ED8FFu, 0xEA28u}; // Wii cyan
    if (sys == "dc" || sys == "dreamcast")
                          return {"Dreamcast",    0xFF9F48FFu, 0xEE7220FFu, 0xEA28u}; // Dreamcast orange
    if (sys == "md" || sys == "genesis")
                          return {"Genesis / MD", 0x4A5B78FFu, 0x2E3C52FFu, 0xEA28u}; // Slate
    return {nullptr, 0x2CE0A6FFu, 0x16B882FFu, 0xE338u};
}

// Known port/homebrew aliases so forwarder SwitchTitles accurately suppress duplicate .nros
bool matchesKnownForwarderAlias(const std::string& nroNorm, const std::string& titleNorm) {
    struct AliasGroup { std::initializer_list<const char*> tokens; };
    static const AliasGroup kGroups[] = {
        {{"mm3dre", "mm3d", "majorasmask", "majora"}},
        {{"oot3dre", "oot3d", "triaevum", "ocarinaoftime", "ocarina"}},
        {{"shipofharkinian", "soh"}},
        {{"2ship2harkinian", "2ship", "2s2h"}},
        {{"sm64", "supermario64"}},
        {{"re3", "gta3"}},
        {{"revc", "gtavc", "vicecity"}},
        {{"xash3d", "halflife"}},
        {{"gzdoom", "prboom", "doom"}},
        {{"quake"}},
        {{"devilutionx", "diablo"}},
        {{"openmw", "morrowind"}},
        {{"am2r"}},
        {{"street12", "fifastreet"}},
        {{"3dshome", "3dshomemenu"}},
        {{"tico"}},
        {{"sphaira"}},
        {{"retroarch"}},
        {{"chromiumnx", "chromium"}},
        {{"browsenx"}},
        {{"netsurf"}},
        {{"brewser"}},
        {{"dbi"}},
        {{"tinfoil"}},
        {{"melonds"}},
        {{"drastic"}},
        {{"ppsspp"}},
        {{"nethersx2"}},
        {{"dolphin"}},
        {{"azahar", "citra", "dekopon"}},
        {{"mgba"}},
        {{"snes9x"}},
        {{"mupen64"}},
        {{"duckstation"}},
        {{"flycast"}},
        {{"goldleaf"}},
        {{"jksv"}},
        {{"checkpoint"}},
        {{"daybreak"}},
        {{"moonlight"}},
        {{"chiaki"}},
        {{"nxshell"}},
        {{"nxmp"}},
        {{"pplay"}},
        {{"switchwave"}},
        {{"appstore", "hbappstore"}},
        {{"nxthemes"}},
        {{"edizon"}},
        {{"awoo"}},
        {{"linkalho"}},
        {{"fizeau"}},
        {{"sysclk"}},
        {{"hbmenu"}},
    };
    for (const auto& g : kGroups) {
        bool nroHit = false, titleHit = false;
        for (const char* tok : g.tokens) {
            if (nroNorm.find(tok) != std::string::npos) nroHit = true;
            if (titleNorm.find(tok) != std::string::npos) titleHit = true;
        }
        if (nroHit && titleHit) return true;
    }
    return false;
}

} // namespace

bool LibraryManager::isRetroOrPort(const LibraryEntry& e) {
    if (e.kind == EntryKind::TicoRom) return true;
    if (e.kind == EntryKind::Folder) return false;

    // Exact platform/system tag check (never matches retail "Switch" titles)
    if (!e.ticoSystem.empty()) return true;
    const std::string platLow = toLowerStr(e.platform);
    if (platLow == "port / retro") return true;

    const auto titleTokens = splitAlphaNumTokens(e.title);

    // P0 FIX: Retail Switch titles (EntryKind::SwitchTitle / titleId != 0) must NEVER be
    // classified as retro/NDS by loose substrings like "nds" (Pokémon Legends, Borderlands,
    // Rayman Legends, Apex Legends, Minecraft Legends, Friends of Mineral Town, Wonderlands).
    // Only unmistakable standalone emulator/homebrew-port forwarder names match SwitchTitle.
    if (e.kind == EntryKind::SwitchTitle) {
        if (hasExactToken(titleTokens, {
                "retroarch", "ppsspp", "melonds", "drastic", "mgba", "gambatte",
                "snes9x", "mupen64", "mupen64plus", "duckstation", "nethersx2",
                "flycast", "dolphin", "citra", "azahar", "dekopon", "scummvm",
                "dosbox", "tico", "oot3d", "oot3dre", "mm3d", "mm3dre", "triaevum",
                "2ship", "2ship2harkinian", "sm64nx", "revc", "xash3d", "gzdoom",
                "prboom", "devilutionx", "openmw", "am2r", "street12", "3dshome",
                "pcsx", "desmume", "bsnes", "fceux", "nestopia", "mednafen"
            })) {
            return true;
        }
        if (hasTokenPhrase(titleTokens, {"ship", "of", "harkinian"}) ||
            hasTokenPhrase(titleTokens, {"2", "ship", "2", "harkinian"})) {
            return true;
        }
        // Only classify standalone "re3" (GTA III port) when not published by Capcom
        if (hasExactToken(titleTokens, {"re3"}) &&
            toLowerStr(e.publisher).find("capcom") == std::string::npos) {
            return true;
        }
        return false;
    }

    // HomebrewNro: check exact delimited tokens in title & path plus explicit retro directories
    const std::string pathLow = toLowerStr(e.nroPath);
    if (pathLow.find("/tico/") != std::string::npos ||
        pathLow.find("/retroarch/") != std::string::npos ||
        pathLow.find("/roms/") != std::string::npos) {
        return true;
    }

    const auto allTokens = splitAlphaNumTokens(e.title + " " + e.nroPath);
    if (hasExactToken(allTokens, {
            "retroarch", "ppsspp", "melonds", "drastic", "mgba", "gambatte",
            "snes9x", "mupen", "mupen64", "mupen64plus", "duckstation", "nethersx2",
            "flycast", "dolphin", "citra", "azahar", "dekopon", "scummvm",
            "dosbox", "tico", "oot3d", "oot3dre", "mm3d", "mm3dre", "triaevum",
            "2ship", "2ship2harkinian", "sm64", "sm64nx", "re3", "revc", "xash3d",
            "gzdoom", "prboom", "devilutionx", "openmw", "am2r", "street12", "3dshome",
            "pcsx", "desmume", "bsnes", "fceux", "nestopia", "mednafen", "vbam",
            "snes", "nes", "gba", "gbc", "nds", "3ds", "n64", "ps1", "psx", "ps2",
            "psp", "gamecube", "dreamcast", "emu", "emulator"
        })) {
        return true;
    }
    return hasTokenPhrase(allTokens, {"ship", "of", "harkinian"}) ||
           hasTokenPhrase(allTokens, {"2", "ship", "2", "harkinian"}) ||
           hasTokenPhrase(allTokens, {"super", "mario", "64"}) ||
           hasTokenPhrase(allTokens, {"fifa", "street"});
}

std::string LibraryManager::findTicoModuleForSystem(const std::string& sys) {
    std::vector<std::string> cands;
    if (sys == "nds") {
        cands = {"sdmc:/tico/modules/drastic/tico-drastic.nro",
                 "sdmc:/tico/modules/melonds/tico-melonds.nro"};
    } else if (sys == "3ds") {
        cands = {"sdmc:/tico/modules/dekopon/tico-dekopon.nro",
                 "sdmc:/tico/modules/azahar/tico-azahar.nro"};
    } else if (sys == "psp") {
        cands = {"sdmc:/tico/modules/ppsspp/tico-ppsspp.nro"};
    } else if (sys == "ps2") {
        cands = {"sdmc:/tico/modules/nethersx2/tico-nethersx2.nro"};
    } else if (sys == "gc" || sys == "wii" || sys == "gamecube") {
        cands = {"sdmc:/tico/modules/dolphin/tico-dolphin.nro"};
    } else if (sys == "gba" || sys == "gbc" || sys == "gb") {
        cands = {"sdmc:/tico/modules/mgba/tico-mgba.nro",
                 "sdmc:/tico/modules/gambatte/tico-gambatte.nro"};
    } else if (sys == "snes") {
        cands = {"sdmc:/tico/modules/snes9x/tico-snes9x.nro"};
    } else if (sys == "n64") {
        cands = {"sdmc:/tico/modules/mupen64plus/tico-mupen64plus.nro"};
    } else if (sys == "psx" || sys == "ps1") {
        cands = {"sdmc:/tico/modules/duckstation/tico-duckstation.nro",
                 "sdmc:/tico/modules/pcsx/tico-pcsx.nro"};
    } else if (sys == "dc" || sys == "dreamcast") {
        cands = {"sdmc:/tico/modules/flycast/tico-flycast.nro"};
    }

    std::string hit = firstExisting(cands);
    if (!hit.empty()) return hit;

    // Dynamic discovery via sdmc:/tico/modules/*/module.json (matches any installed Tico module by system slug!)
    std::error_code ec;
    const fs::path modsRoot = "sdmc:/tico/modules";
    if (fs::is_directory(modsRoot, ec)) {
        for (const auto& sub : fs::directory_iterator(modsRoot, ec)) {
            if (!sub.is_directory(ec)) continue;
            const fs::path modJson = sub.path() / "module.json";
            if (!fs::is_regular_file(modJson, ec)) continue;
            std::ifstream mf(modJson);
            if (!mf.is_open()) continue;
            try {
                // Tico module.json files use JSONC with // comments!
                auto j = nlohmann::json::parse(mf, nullptr, false, /*ignore_comments=*/true);
                if (!j.is_object()) continue;
                const std::string nroFile = j.value("nro", "");
                if (nroFile.empty()) continue;
                bool matched = false;
                if (j.contains("systems") && j["systems"].is_array()) {
                    for (const auto& s : j["systems"]) {
                        if (s.is_object() && toLowerStr(s.value("slug", "")) == sys) {
                            matched = true;
                            break;
                        }
                    }
                }
                if (matched) {
                    const fs::path nroFull = sub.path() / nroFile;
                    if (fs::is_regular_file(nroFull, ec)) return nroFull.string();
                }
            } catch (...) {}
        }
    }

    // Generic lookup inside sdmc:/tico/modules/<sys>/
    fs::path modDir = modsRoot / sys;
    if (fs::is_directory(modDir, ec)) {
        for (const auto& e : fs::directory_iterator(modDir, ec)) {
            if (e.is_regular_file(ec) && toLowerStr(e.path().extension().string()) == ".nro")
                return e.path().string();
        }
    }
    return firstExisting({"sdmc:/switch/tico.nro", "sdmc:/switch/tico/tico.nro"});
}

bool LibraryManager::parseNroEntry(const std::string& path, LibraryEntry& out, bool readIcon) {
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return false;

    NroStart start{};
    NroHeader hdr{};
    f.read(reinterpret_cast<char*>(&start), sizeof(start));
    f.read(reinterpret_cast<char*>(&hdr), sizeof(hdr));
    if (!f || hdr.magic != NROHEADER_MAGIC) return false;

    out.kind = EntryKind::HomebrewNro;
    out.key = "nro:" + path;
    out.nroPath = path;
    out.title = fs::path(path).stem().string();
    out.publisher = "Homebrew";
    out.version = "NRO";
    out.platform = "Homebrew";

    f.seekg(static_cast<std::streamoff>(hdr.size), std::ios::beg);
    NroAssetHeader aset{};
    f.read(reinterpret_cast<char*>(&aset), sizeof(aset));
    if (f && aset.magic == NROASSETHEADER_MAGIC) {
        if (aset.nacp.size >= sizeof(NacpStruct)) {
            NacpStruct nacp{};
            f.seekg(static_cast<std::streamoff>(hdr.size + aset.nacp.offset), std::ios::beg);
            f.read(reinterpret_cast<char*>(&nacp), sizeof(nacp));
            if (f) {
                switchu::control_cache::normalizeNacpTitles(nacp);
                NacpLanguageEntry* lang = nullptr;
                if (R_SUCCEEDED(nacpGetLanguageEntry(&nacp, &lang)) && lang) {
                    if (lang->name[0] != '\0') out.title = cleanSingleLineStr(lang->name, sizeof(lang->name));
                    if (lang->author[0] != '\0') out.publisher = cleanSingleLineStr(lang->author, sizeof(lang->author));
                }
                const auto* entries = switchu::control_cache::titleEntries(nacp);
                for (int langIdx : {0, 1}) {
                    if (entries[langIdx].name[0] != '\0' &&
                        switchu::control_cache::isValidUtf8(entries[langIdx].name, sizeof(entries[langIdx].name))) {
                        std::string en = cleanSingleLineStr(entries[langIdx].name, sizeof(entries[langIdx].name));
                        if (!en.empty()) {
                            out.englishTitle = std::move(en);
                            break;
                        }
                    }
                }
                if (nacp.display_version[0] != '\0')
                    out.version = nacp.display_version;
            }
        }
        if (readIcon && aset.icon.size > 16 && aset.icon.size <= 512 * 1024) {
            out.rawIcon.resize(aset.icon.size);
            f.seekg(static_cast<std::streamoff>(hdr.size + aset.icon.offset), std::ios::beg);
            f.read(reinterpret_cast<char*>(out.rawIcon.data()), static_cast<std::streamsize>(aset.icon.size));
            if (!f) out.rawIcon.clear();
        }
    }

    if (isRetroOrPort(out)) {
        out.platform = "Port / Retro";
    }
    return true;
}

bool LibraryManager::readNroIconBytes(const std::string& path, std::vector<uint8_t>& outBytes) {
    outBytes.clear();
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return false;
    NroStart start{};
    NroHeader hdr{};
    f.read(reinterpret_cast<char*>(&start), sizeof(start));
    f.read(reinterpret_cast<char*>(&hdr), sizeof(hdr));
    if (!f || hdr.magic != NROHEADER_MAGIC) return false;
    f.seekg(static_cast<std::streamoff>(hdr.size), std::ios::beg);
    NroAssetHeader aset{};
    f.read(reinterpret_cast<char*>(&aset), sizeof(aset));
    if (!f || aset.magic != NROASSETHEADER_MAGIC) return false;
    if (aset.icon.size <= 16 || aset.icon.size > 512 * 1024) return false;
    outBytes.resize(aset.icon.size);
    f.seekg(static_cast<std::streamoff>(hdr.size + aset.icon.offset), std::ios::beg);
    f.read(reinterpret_cast<char*>(outBytes.data()), static_cast<std::streamsize>(aset.icon.size));
    if (!f) {
        outBytes.clear();
        return false;
    }
    return true;
}

void LibraryManager::scanTicoRoms(std::vector<std::unique_ptr<LibraryEntry>>& out,
                                  const std::atomic<bool>& stop) {
    std::set<std::string> seenSysStem;

    auto scanDir = [&](const std::string& dir, const std::string& sysSlug) {
        DIR* d = ::opendir(dir.c_str());
        if (!d) return;
        const auto meta = metaForTicoSystem(sysSlug);
        std::string sysLabel = meta.displayName ? meta.displayName : sysSlug;
        std::string modNro = findTicoModuleForSystem(sysSlug);

        // Pre-index Tico asset folders ONCE per system (4 readdirs instead of 24 stat() calls per ROM!)
        const std::string base = "sdmc:/tico/assets/";
        const auto iconMap   = indexAssetDirByStem(base + "icons/" + sysSlug,       {".png", ".jpg", ".webp"});
        const auto coverMap  = indexAssetDirByStem(base + "covers/" + sysSlug,      {".jpg", ".png", ".webp"});
        const auto heroMap   = indexAssetDirByStem(base + "backgrounds/" + sysSlug, {".jpg", ".png", ".webp"});
        const auto logoMap   = indexAssetDirByStem(base + "logos/" + sysSlug,       {".png", ".webp", ".jpg"});

        auto tryAddRomFile = [&](const std::string& fullFilePath, const char* fileName) {
            const char* dot = std::strrchr(fileName, '.');
            if (!dot || dot == fileName) return;
            std::string ext = toLowerStr(dot);
            if (!isValidRomExt(ext)) return;

            std::string stem(fileName, static_cast<size_t>(dot - fileName));
            std::string stemLow = toLowerStr(stem);
            std::string dedupKey = sysSlug + ":" + stemLow;
            if (!seenSysStem.insert(dedupKey).second) return;

            auto ent = std::make_unique<LibraryEntry>();
            ent->kind = EntryKind::TicoRom;
            ent->ticoSystem = sysSlug;
            ent->key = "tico:" + sysSlug + ":" + stem;
            ent->title = cleanRomStemTitle(stem);
            ent->publisher = "Tico • " + sysLabel;
            ent->version = sysSlug;
            ent->platform = sysLabel;
            ent->romPath = fullFilePath;
            ent->nroPath = modNro;

            if (auto it = iconMap.find(stemLow); it != iconMap.end())
                ent->customIconPath = it->second;
            else if (auto it2 = coverMap.find(stemLow); it2 != coverMap.end())
                ent->customIconPath = it2->second;
            if (auto it = coverMap.find(stemLow); it != coverMap.end())
                ent->customCoverPath = it->second;
            if (auto it = heroMap.find(stemLow); it != heroMap.end())
                ent->customHeroPath = it->second;
            if (auto it = logoMap.find(stemLow); it != logoMap.end())
                ent->customLogoPath = it->second;

            out.push_back(std::move(ent));
        };

        while (struct dirent* de = ::readdir(d)) {
            if (stop.load()) break;
            const char* cname = de->d_name;
            if (!cname || cname[0] == '.') continue;
            const std::string fullPath = dir + "/" + cname;
            bool isSubDir = (de->d_type == DT_DIR);
            if (de->d_type == DT_UNKNOWN) {
                struct stat st{};
                isSubDir = (::stat(fullPath.c_str(), &st) == 0 && S_ISDIR(st.st_mode));
            }
            if (isSubDir) {
                // Support 1-level per-game ROM subfolders (common for PS2/PSP/PS1 multi-file titles!)
                if (DIR* sub = ::opendir(fullPath.c_str())) {
                    while (struct dirent* sde = ::readdir(sub)) {
                        if (stop.load()) break;
                        if (sde->d_name[0] == '\0' || sde->d_name[0] == '.' || sde->d_type == DT_DIR) continue;
                        tryAddRomFile(fullPath + "/" + sde->d_name, sde->d_name);
                    }
                    ::closedir(sub);
                }
                continue;
            }
            tryAddRomFile(fullPath, cname);
        }
        ::closedir(d);
    };

    if (DIR* root = ::opendir("sdmc:/tico/roms")) {
        while (struct dirent* de = ::readdir(root)) {
            if (stop.load()) break;
            const char* cname = de->d_name;
            if (!cname || cname[0] == '.') continue;
            std::string subPath = std::string("sdmc:/tico/roms/") + cname;
            bool isDir = (de->d_type == DT_DIR);
            if (de->d_type == DT_UNKNOWN) {
                struct stat st{};
                isDir = (::stat(subPath.c_str(), &st) == 0 && S_ISDIR(st.st_mode));
            }
            if (!isDir) continue;
            scanDir(subPath, toLowerStr(cname));
        }
        ::closedir(root);
    }
    // Also check standard sdmc:/roms/<sys>/ folders when a Tico module is installed (deduped against /tico/roms/)
    if (DIR* romsRoot = ::opendir("sdmc:/roms")) {
        while (struct dirent* de = ::readdir(romsRoot)) {
            if (stop.load()) break;
            const char* cname = de->d_name;
            if (!cname || cname[0] == '.') continue;
            std::string subPath = std::string("sdmc:/roms/") + cname;
            bool isDir = (de->d_type == DT_DIR);
            if (de->d_type == DT_UNKNOWN) {
                struct stat st{};
                isDir = (::stat(subPath.c_str(), &st) == 0 && S_ISDIR(st.st_mode));
            }
            if (!isDir) continue;
            const std::string slug = toLowerStr(cname);
            if (metaForTicoSystem(slug).displayName && !findTicoModuleForSystem(slug).empty()) {
                scanDir(subPath, slug);
            }
        }
        ::closedir(romsRoot);
    }
}

void LibraryManager::rebuildFolders() {
    m_folders.clear();
    auto addFolder = [&](const std::string& id, const std::string& title,
                         uint32_t colTop, uint32_t colBot, uint32_t glyph) {
        auto f = std::make_unique<LibraryEntry>();
        f->kind = EntryKind::Folder;
        f->folderId = id;
        f->key = "fld:" + id;
        f->title = title;
        f->platform = "Folder";
        f->folderColorTop = nxui::Color(colTop);
        f->folderColorBot = nxui::Color(colBot);
        f->folderGlyphCp = glyph;
        m_folders.push_back(std::move(f));
    };

    // Core Chrysalis colored tabbed folders
    addFolder("fav",    "Favorites",     0xFF6B8BFFu, 0xE8476EFFu, 0xE87Du);
    addFolder("switch", "Switch",        0xFF9F48FFu, 0xEE7520FFu, 0xEA28u);
    addFolder("retro",  "Ports & Retro", 0xFFD04DFFu, 0xF0A61EFFu, 0xE338u);

    // Dynamic per-console Tico folders (only created for systems that have ROMs on SD!)
    std::set<std::string> ticoSystems;
    for (const auto& e : m_items) {
        if (e->kind == EntryKind::TicoRom && !e->ticoSystem.empty())
            ticoSystems.insert(e->ticoSystem);
    }
    for (const auto& sys : ticoSystems) {
        const auto m = metaForTicoSystem(sys);
        std::string label = m.displayName ? m.displayName : sys;
        addFolder("tico:" + sys, label, m.colTop, m.colBot, m.glyph);
    }

    addFolder("hb", "Homebrew", 0x2CE0A6FFu, 0x16B882FFu, 0xE86Fu);
}

void LibraryManager::startScan(const Config& cfg) {
    if (m_scanning.exchange(true)) return;
    m_stop.store(false);
    m_stage1Ready.store(false);
    m_stage2Ready.store(false);

    // Never wipe live m_folders during a rescan (m_visible holds raw pointers until update() returns true!)
    if (m_folders.empty()) {
        rebuildFolders();
    }

    if (m_scanThread.joinable()) m_scanThread.join();
    const bool incHb = cfg.showHomebrewFolder;
    m_scanThread = std::thread([this, incHb]() {
        try {
            scanWorker(incHb);
        } catch (...) {
            m_ready.store(true);
        }
    });

    if (!m_iconThread.joinable()) {
        m_iconThread = std::thread(&LibraryManager::iconWorkerLoop, this);
    }
}

void LibraryManager::requestStop() {
    m_stop.store(true);
    m_iconCv.notify_all();
    m_softInfoCv.notify_all();
}

void LibraryManager::shutdown() {
    requestStop();
    if (m_scanThread.joinable()) m_scanThread.join();
    if (m_iconThread.joinable()) m_iconThread.join();
    if (m_softInfoThread.joinable()) m_softInfoThread.join();
    if (m_moveThread.joinable()) m_moveThread.join();
    {
        std::lock_guard<std::mutex> lk(m_softInfoMutex);
        m_softInfoJobs.clear();
        m_softInfoCache.clear();
        m_softInfoInFlight.clear();
    }
    m_items.clear();
    m_folders.clear();
    m_customFolders.clear();
    m_byKey.clear();
    m_byTitleId.clear();
}

void LibraryManager::rebuildIndices() {
    m_byKey.clear();
    m_byTitleId.clear();
    m_switchCount = 0;
    m_homebrewCount = 0;
    m_ticoCount = 0;
    for (auto& e : m_items) {
        m_byKey[e->key] = e.get();
        if (e->titleId != 0) m_byTitleId[e->titleId] = e.get();
        if (e->kind == EntryKind::SwitchTitle) ++m_switchCount;
        else if (e->kind == EntryKind::HomebrewNro) ++m_homebrewCount;
        else if (e->kind == EntryKind::TicoRom) ++m_ticoCount;
    }
}

void LibraryManager::scanWorker(bool includeHomebrew) {
    moveToWorkerCores();
    const uint64_t tStart = armGetSystemTick();
    auto elapsedMs = [](uint64_t t0) -> unsigned long {
        return static_cast<unsigned long>(armTicksToNs(armGetSystemTick() - t0) / 1000000ULL);
    };

    std::vector<std::unique_ptr<LibraryEntry>> switchFound;
    std::vector<std::string> switchNormTitles;

    // ═══════════════════════════════════════════════════════════════════════
    // STAGE 1A: ZERO-NS INSTANT PUBLISH from daemon applist.bin (< 5 ms!)
    // Even if Horizon's ns service is busy during cold boot, games appear
    // on screen immediately from applist.bin with ZERO ns IPC calls!
    // ═══════════════════════════════════════════════════════════════════════
    std::vector<DaemonCatalogRow> catalogRows;
    loadDaemonAppCatalog(catalogRows);
    const unsigned long msApplist = elapsedMs(tStart);

    std::unordered_map<uint64_t, const DaemonCatalogRow*> catalogByTid;
    catalogByTid.reserve(catalogRows.size() * 2 + 1);
    for (const auto& r : catalogRows) {
        catalogByTid[r.titleId] = &r;
    }

    if (!catalogRows.empty() && !m_stop.load()) {
        std::vector<std::unique_ptr<LibraryEntry>> instantFound;
        instantFound.reserve(catalogRows.size());
        for (const auto& r : catalogRows) {
            char tidHex[20]{};
            std::snprintf(tidHex, sizeof(tidHex), "%016lX", static_cast<unsigned long>(r.titleId));
            auto ent = std::make_unique<LibraryEntry>();
            ent->kind = EntryKind::SwitchTitle;
            ent->titleId = r.titleId;
            ent->key = tidHex;
            ent->title = !isHexTidString(r.name, r.titleId)
                ? cleanSingleLineStr(r.name.c_str(), r.name.size())
                : std::string(tidHex);
            if (ent->title.empty()) ent->title = tidHex;
            ent->publisher = "Nintendo Switch";
            ent->version = "1.0.0";
            ent->platform = "Switch";
            applyViewFlagsToEntry(*ent, r.viewFlags);
            instantFound.push_back(std::move(ent));
        }
        std::lock_guard<std::mutex> lk(m_mutex);
        m_pendingSwitchItems = std::move(instantFound);
        m_stage1Ready.store(true);
    }
    const unsigned long msStage1A = elapsedMs(tStart);

    // STAGE 1A-EXTRAS: Instant Homebrew & Tico ROMs publish from extras_cache.bin (< 5 ms!)
    std::vector<CachedExtraRecord> cachedExtras;
    loadExtrasCache(cachedExtras);
    if (!cachedExtras.empty() && !m_stop.load()) {
        std::vector<std::unique_ptr<LibraryEntry>> instantExtras;
        instantExtras.reserve(cachedExtras.size());
        for (const auto& r : cachedExtras) {
            if (!includeHomebrew && r.kind == static_cast<uint8_t>(EntryKind::HomebrewNro))
                continue;
            instantExtras.push_back(entryFromCachedExtra(r));
        }
        if (!instantExtras.empty()) {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_pendingExtraItems = std::move(instantExtras);
            m_stage2Ready.store(true);
        }
    }
    const unsigned long msExtrasCache = elapsedMs(tStart);

    std::unordered_map<std::string, const CachedExtraRecord*> cachedNroByPath;
    cachedNroByPath.reserve(cachedExtras.size() * 2 + 1);
    for (const auto& r : cachedExtras) {
        if (r.kind == static_cast<uint8_t>(EntryKind::HomebrewNro) && !r.nroPath.empty()) {
            cachedNroByPath[r.nroPath] = &r;
        }
    }

    // ═══════════════════════════════════════════════════════════════════════
    // STAGE 1B: Query lightweight nsListApplicationRecord for exact Horizon
    // recent-play order + any brand-new title missing from applist.bin
    // ═══════════════════════════════════════════════════════════════════════
    struct RecOrder { uint64_t tid; uint64_t lastUpdated; };
    std::vector<RecOrder> ordered;
    {
        constexpr s32 kChunk = 32;
        NsApplicationRecord records[kChunk]{};
        s32 offset = 0;
        while (!m_stop.load() && offset < 1024) {
            s32 count = 0;
            Result rc = nsListApplicationRecord(records, kChunk, offset, &count);
            if (R_FAILED(rc) || count <= 0) break;
            for (s32 i = 0; i < count; ++i) {
                if (records[i].application_id != 0)
                    ordered.push_back({records[i].application_id, records[i].last_updated});
            }
            offset += count;
            if (count < kChunk) break;
        }
    }
    const unsigned long msRecords = elapsedMs(tStart);

    // If nsListApplicationRecord returned nothing (cold-boot race), fall back to applist.bin directly
    if (ordered.empty() && !catalogRows.empty()) {
        ordered.reserve(catalogRows.size());
        for (const auto& r : catalogRows) ordered.push_back({r.titleId, 0});
    }

    std::unique_ptr<NsApplicationControlData> lazyControlBuf;
    int controlMetaHits = 0;
    int nsControlFallbacks = 0;

    switchFound.reserve(ordered.size());
    switchNormTitles.reserve(ordered.size());

    for (const auto& rec : ordered) {
        if (m_stop.load()) break;
        const uint64_t tid = rec.tid;
        char tidHex[20]{};
        std::snprintf(tidHex, sizeof(tidHex), "%016lX", static_cast<unsigned long>(tid));

        auto ent = std::make_unique<LibraryEntry>();
        ent->kind = EntryKind::SwitchTitle;
        ent->titleId = tid;
        ent->key = tidHex;
        ent->title = tidHex;
        ent->publisher = "Nintendo Switch";
        ent->version = "1.0.0";
        ent->platform = "Switch";
        ent->lastUpdated = rec.lastUpdated;

        bool hasRealName = false;
        if (auto it = catalogByTid.find(tid); it != catalogByTid.end() && it->second) {
            applyViewFlagsToEntry(*ent, it->second->viewFlags);
            if (!isHexTidString(it->second->name, tid)) {
                std::string nm = cleanSingleLineStr(it->second->name.c_str(), it->second->name.size());
                if (!nm.empty()) {
                    ent->title = std::move(nm);
                    hasRealName = true;
                }
            }
        }

        // Read control_cache .meta whenever present so canonical englishTitle (US/UK NACP),
        // publisher, and display_version are always plumbed (even when applist.bin had a localized title).
        {
            switchu::control_cache::Meta meta{};
            if (switchu::control_cache::readMeta(tid, meta)) {
                ++controlMetaHits;
                if (!hasRealName && meta.name[0] != '\0') {
                    std::string nm = cleanSingleLineStr(meta.name, sizeof(meta.name));
                    if (!nm.empty()) {
                        ent->title = std::move(nm);
                        hasRealName = true;
                    }
                }
                if (meta.english_name[0] != '\0') {
                    std::string en = cleanSingleLineStr(meta.english_name, sizeof(meta.english_name));
                    if (!en.empty()) ent->englishTitle = std::move(en);
                }
                if (meta.publisher[0] != '\0') {
                    std::string au = cleanSingleLineStr(meta.publisher, sizeof(meta.publisher));
                    if (!au.empty()) ent->publisher = std::move(au);
                }
                if (meta.display_version[0] != '\0') {
                    ent->version = meta.display_version;
                }
            }
        }

        // Last-resort single-title fallback ONLY for brand-new titles missing from both applist.bin & control_cache
        if (!hasRealName && !m_stop.load()) {
            if (!lazyControlBuf) lazyControlBuf = std::make_unique<NsApplicationControlData>();
            std::memset(lazyControlBuf.get(), 0, sizeof(NsApplicationControlData));
            u64 actualSize = 0;
            Result crc = nsGetApplicationControlData(
                NsApplicationControlSource_Storage, tid,
                lazyControlBuf.get(), sizeof(NsApplicationControlData), &actualSize);
            ++nsControlFallbacks;
            if (R_SUCCEEDED(crc) && actualSize >= sizeof(NacpStruct)) {
                switchu::control_cache::normalizeNacpTitles(lazyControlBuf->nacp);
                NacpLanguageEntry* lang = nullptr;
                if (R_SUCCEEDED(nacpGetLanguageEntry(&lazyControlBuf->nacp, &lang)) && lang) {
                    std::string nm = cleanSingleLineStr(lang->name, sizeof(lang->name));
                    std::string au = cleanSingleLineStr(lang->author, sizeof(lang->author));
                    if (!nm.empty()) ent->title = std::move(nm);
                    if (!au.empty()) ent->publisher = std::move(au);
                }
                const auto* entries = switchu::control_cache::titleEntries(lazyControlBuf->nacp);
                for (int langIdx : {0, 1}) {
                    if (entries[langIdx].name[0] != '\0' &&
                        switchu::control_cache::isValidUtf8(entries[langIdx].name, sizeof(entries[langIdx].name))) {
                        std::string en = cleanSingleLineStr(entries[langIdx].name, sizeof(entries[langIdx].name));
                        if (!en.empty()) {
                            ent->englishTitle = std::move(en);
                            break;
                        }
                    }
                }
                if (lazyControlBuf->nacp.display_version[0] != '\0')
                    ent->version = lazyControlBuf->nacp.display_version;
                const size_t iconSize = actualSize - sizeof(NacpStruct);
                if (iconSize > 32 && iconSize <= sizeof(lazyControlBuf->icon)) {
                    ent->rawIcon.assign(lazyControlBuf->icon, lazyControlBuf->icon + iconSize);
                }
                // Persist inflated metadata + icon so subsequent boots hit control_cache immediately
                switchu::control_cache::writeFromControlData(tid, *lazyControlBuf, static_cast<size_t>(actualSize));
            }
        }

        switchNormTitles.push_back(normAlphaNum(ent->title));
        switchFound.push_back(std::move(ent));
    }

    const size_t swCount = switchFound.size();
    // PUBLISH STAGE 1 IMMEDIATELY — Switch games show up on frame 1–3!
    if (!m_stop.load()) {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_pendingSwitchItems = std::move(switchFound);
        m_stage1Ready.store(true);
    }
    const unsigned long msStage1 = elapsedMs(tStart);

    // ═══════════════════════════════════════════════════════════════════════
    // STAGE 2: Fast Non-Blocking Incremental Homebrew (.nro) + Tico Retro ROMs
    //          (Stat-cached .nro metadata avoids re-opening unchanged files!)
    // ═══════════════════════════════════════════════════════════════════════
    std::vector<std::unique_ptr<LibraryEntry>> extraFound;
    std::unordered_map<std::string, std::pair<uint64_t, int64_t>> nroStatByKey;
    size_t nroCount = 0;
    int nroCacheHits = 0;

    if (includeHomebrew && !m_stop.load()) {
        std::set<std::string> seenNroNorms;
        auto tryAddNro = [&](const std::string& fullPath, const std::string& filename, const std::string& parentDirName) {
            const size_t dot = filename.rfind('.');
            if (dot == std::string::npos) return;
            if (toLowerStr(filename.substr(dot)) != ".nro") return;
            std::string lowName = toLowerStr(filename);
            if (lowName == "chrysalisnx.nro" || lowName == "chrysalisnx_update.nro" ||
                lowName == "homenx.nro" ||
                lowName.find("loader") != std::string::npos ||
                lowName.find("switchu") != std::string::npos)
                return;

            struct stat st{};
            if (::stat(fullPath.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return;
            const uint64_t fsize = st.st_size > 0 ? static_cast<uint64_t>(st.st_size) : 0ULL;
            const int64_t fmtime = static_cast<int64_t>(st.st_mtime);

            std::unique_ptr<LibraryEntry> ent;
            auto cit = cachedNroByPath.find(fullPath);
            if (cit != cachedNroByPath.end() && cit->second &&
                cit->second->fileSize == fsize && cit->second->fileMtime == fmtime &&
                !cit->second->title.empty()) {
                ent = entryFromCachedExtra(*cit->second);
                ent->hasForwarder = false; // recomputed below against fresh Switch titles
                ++nroCacheHits;
            } else {
                ent = std::make_unique<LibraryEntry>();
                if (!parseNroEntry(fullPath, *ent, false)) return;
            }

            const std::string nroTitleNorm = normAlphaNum(ent->title);
            if (!nroTitleNorm.empty() && !seenNroNorms.insert(nroTitleNorm).second) {
                return;
            }

            const std::string stem = filename.substr(0, dot);
            const std::string nroNorm = normAlphaNum(ent->title + " " + stem + " " + parentDirName);
            for (const auto& swNorm : switchNormTitles) {
                if (swNorm.size() < 3) continue;
                if (nroTitleNorm == swNorm ||
                    (nroTitleNorm.size() >= 5 && swNorm.find(nroTitleNorm) != std::string::npos) ||
                    (swNorm.size() >= 5 && nroTitleNorm.find(swNorm) != std::string::npos) ||
                    matchesKnownForwarderAlias(nroNorm, swNorm)) {
                    ent->hasForwarder = true;
                    break;
                }
            }

            nroStatByKey[ent->key] = {fsize, fmtime};
            extraFound.push_back(std::move(ent));
            ++nroCount;
        };

        if (DIR* root = ::opendir("sdmc:/switch")) {
            while (struct dirent* de = ::readdir(root)) {
                if (m_stop.load()) break;
                const char* cname = de->d_name;
                if (!cname || cname[0] == '.') continue;
                std::string name(cname);
                std::string lowDir = toLowerStr(name);
                std::string entryPath = "sdmc:/switch/" + name;

                bool isDir = (de->d_type == DT_DIR);
                if (de->d_type == DT_UNKNOWN) {
                    struct stat st{};
                    isDir = (::stat(entryPath.c_str(), &st) == 0 && S_ISDIR(st.st_mode));
                }

                if (!isDir) {
                    tryAddNro(entryPath, name, "switch");
                } else {
                    // Skip ChrysalisNX/SwitchU data folders (already excluded & contain lots of asset files)
                    if (lowDir == "chrysalisnx" || lowDir == "switchu" || lowDir == "tinfoil") continue;
                    if (DIR* sub = ::opendir(entryPath.c_str())) {
                        while (struct dirent* sde = ::readdir(sub)) {
                            if (m_stop.load()) break;
                            const char* sname = sde->d_name;
                            if (!sname || sname[0] == '.' || sde->d_type == DT_DIR) continue;
                            // Fast extension pre-filter BEFORE opening/stating!
                            const size_t slen = std::strlen(sname);
                            if (slen < 5) continue;
                            const char* ext = sname + slen - 4;
                            if (!((ext[0] == '.') &&
                                  (ext[1] == 'n' || ext[1] == 'N') &&
                                  (ext[2] == 'r' || ext[2] == 'R') &&
                                  (ext[3] == 'o' || ext[3] == 'O')))
                                continue;
                            tryAddNro(entryPath + "/" + sname, sname, name);
                        }
                        ::closedir(sub);
                    }
                }
            }
            ::closedir(root);
        }

        struct stat hbSt{};
        if (::stat("sdmc:/hbmenu.nro", &hbSt) == 0 && S_ISREG(hbSt.st_mode)) {
            tryAddNro("sdmc:/hbmenu.nro", "hbmenu.nro", "");
        }
    }
    const unsigned long msNro = elapsedMs(tStart);

    const size_t beforeTico = extraFound.size();
    if (!m_stop.load()) {
        scanTicoRoms(extraFound, m_stop);
    }
    const size_t ticoCount = extraFound.size() - beforeTico;
    const unsigned long msTico = elapsedMs(tStart);

    std::sort(extraFound.begin(), extraFound.end(),
        [](const std::unique_ptr<LibraryEntry>& a, const std::unique_ptr<LibraryEntry>& b) {
            if (a->kind != b->kind) return static_cast<int>(a->kind) < static_cast<int>(b->kind);
            if (a->ticoSystem != b->ticoSystem) return a->ticoSystem < b->ticoSystem;
            return toLowerStr(a->title) < toLowerStr(b->title);
        });

    if (!m_stop.load()) {
        // Persist refreshed extras_cache.bin whenever additions/deletions/changes occurred
        if (includeHomebrew) {
            std::vector<CachedExtraRecord> freshRecords;
            freshRecords.reserve(extraFound.size());
            for (const auto& e : extraFound) {
                if (!e) continue;
                CachedExtraRecord r{};
                r.kind = static_cast<uint8_t>(e->kind);
                r.hasForwarder = e->hasForwarder ? 1 : 0;
                if (auto sit = nroStatByKey.find(e->key); sit != nroStatByKey.end()) {
                    r.fileSize = sit->second.first;
                    r.fileMtime = sit->second.second;
                }
                r.key = e->key;
                r.title = e->title;
                r.englishTitle = e->englishTitle;
                r.publisher = e->publisher;
                r.version = e->version;
                r.platform = e->platform;
                r.ticoSystem = e->ticoSystem;
                r.nroPath = e->nroPath;
                r.romPath = e->romPath;
                r.customIconPath = e->customIconPath;
                r.customHeroPath = e->customHeroPath;
                r.customLogoPath = e->customLogoPath;
                r.customCoverPath = e->customCoverPath;
                freshRecords.push_back(std::move(r));
            }
            if (freshRecords != cachedExtras) {
                saveExtrasCache(freshRecords);
            }
        }

        std::lock_guard<std::mutex> lk(m_mutex);
        m_pendingExtraItems = std::move(extraFound);
        m_stage2Ready.store(true);
    }

#ifdef CHRYSALIS_DEBUG_SCAN_LOG
    // Debug-only timing breakdown (disabled in production to avoid per-boot SD log spam)
    if (std::FILE* lf = std::fopen("sdmc:/switch/ChrysalisNX/scan.log", "w")) {
        std::fprintf(lf,
                     "[scan] applist=%lums(%zu) stage1a=%lums extras_cache=%lums(%zu) records=%lums(%zu) "
                     "stage1b=%lums(sw=%zu meta=%d ns_fb=%d) nro=%lums(%zu hit=%d) tico=%lums(%zu) total=%lums\n",
                     msApplist, catalogRows.size(), msStage1A, msExtrasCache, cachedExtras.size(),
                     msRecords, ordered.size(), msStage1, swCount, controlMetaHits, nsControlFallbacks,
                     msNro, nroCount, nroCacheHits, msTico, ticoCount, elapsedMs(tStart));
        std::fclose(lf);
    }
#else
    (void)tStart; (void)elapsedMs; (void)msApplist; (void)msStage1A; (void)msExtrasCache;
    (void)msRecords; (void)msStage1; (void)swCount; (void)controlMetaHits; (void)nsControlFallbacks;
    (void)msNro; (void)nroCount; (void)nroCacheHits; (void)msTico; (void)ticoCount;
#endif
    m_scanning.store(false);
}

void LibraryManager::iconWorkerLoop() {
    moveToWorkerCores();
    std::unique_ptr<NsApplicationControlData> lazyIconBuf;
    while (!m_stop.load()) {
        try {
        IconJob job;
        {
            std::unique_lock<std::mutex> lk(m_mutex);
            m_iconCv.wait(lk, [this]() { return m_stop.load() || !m_iconJobs.empty(); });
            if (m_stop.load()) break;
            job = std::move(m_iconJobs.front());
            m_iconJobs.pop_front();
        }

        img::DecodedImage decoded;
        bool fromIconCache = false;
        uint64_t srcSig = 0;
        const uint64_t cacheId = (job.titleId != 0) ? job.titleId : extraIconCacheId(job.key);

        // Resolve Artwork Studio custom Tile Cover overrides FIRST (works for Switch,
        // Homebrew .nro, and Tico ROMs!), then fall back to SwitchU/CardsNX/control_cache!
        std::string resolvedPath = findCustomArtIconByKey(job.key);
        if (resolvedPath.empty()) {
            resolvedPath = job.filePath;
        }
        if (resolvedPath.empty() && job.titleId != 0) {
            resolvedPath = findSwitchCustomIcon(job.titleId);
        }

        const std::string& sigPath = !resolvedPath.empty() ? resolvedPath : job.nroPath;
        if (!sigPath.empty()) {
            struct stat st{};
            if (::stat(sigPath.c_str(), &st) == 0 && st.st_size > 0) {
                srcSig = makeIconSourceSig(sigPath, static_cast<uint64_t>(st.st_size),
                                           static_cast<int64_t>(st.st_mtime));
            }
        }

        if (srcSig != 0) {
            fromIconCache = tryLoadIconRawCache(cacheId, srcSig, decoded);
        } else if (job.titleId != 0 && job.rawBytes.empty()) {
            // Only fall back to unvalidated .raw cache when no source file exists on SD yet
            fromIconCache = tryLoadIconRawCache(cacheId, 0, decoded);
        }

        if (!decoded.valid() && !resolvedPath.empty()) {
            decoded = img::decodeFile(resolvedPath, 160);
        }
        if (!decoded.valid() && !job.rawBytes.empty()) {
            decoded = img::decodeMemory(job.rawBytes.data(), job.rawBytes.size(), 160);
            if (decoded.valid() && srcSig == 0) {
                srcSig = makeIconSourceSig("raw:" + job.key, static_cast<uint64_t>(job.rawBytes.size()), 0);
            }
        }
        // Lazy on-demand .nro embedded icon extraction (only reads visible .nros!)
        if (!decoded.valid() && !job.nroPath.empty() && !m_stop.load()) {
            std::vector<uint8_t> nroIcon;
            if (readNroIconBytes(job.nroPath, nroIcon)) {
                decoded = img::decodeMemory(nroIcon.data(), nroIcon.size(), 160);
            }
        }
        // Lazy single-title fallback if neither SGDB nor control_cache had the icon yet
        if (!decoded.valid() && job.titleId != 0 && !m_stop.load()) {
            if (!lazyIconBuf) lazyIconBuf = std::make_unique<NsApplicationControlData>();
            std::memset(lazyIconBuf.get(), 0, sizeof(NsApplicationControlData));
            u64 actualSize = 0;
            Result crc = nsGetApplicationControlData(
                NsApplicationControlSource_Storage, job.titleId,
                lazyIconBuf.get(), sizeof(NsApplicationControlData), &actualSize);
            if (R_SUCCEEDED(crc) && actualSize > sizeof(NacpStruct) + 32) {
                const size_t iconSize = actualSize - sizeof(NacpStruct);
                if (iconSize <= sizeof(lazyIconBuf->icon)) {
                    decoded = img::decodeMemory(lazyIconBuf->icon, iconSize, 160);
                    switchu::control_cache::writeIcon(job.titleId, lazyIconBuf->icon, iconSize);
                    const std::string ccIcon = switchu::control_cache::iconPath(job.titleId);
                    struct stat st{};
                    if (::stat(ccIcon.c_str(), &st) == 0 && st.st_size > 0) {
                        srcSig = makeIconSourceSig(ccIcon, static_cast<uint64_t>(st.st_size),
                                                   static_cast<int64_t>(st.st_mtime));
                    } else {
                        srcSig = makeIconSourceSig(ccIcon, static_cast<uint64_t>(iconSize), 0);
                    }
                }
            }
        }
        if (decoded.valid()) {
            const bool shouldSaveCache = (!fromIconCache && cacheId != 0 && srcSig != 0);
            img::DecodedImage toSave;
            if (shouldSaveCache) toSave = decoded;
            {
                std::lock_guard<std::mutex> lk(m_mutex);
                m_iconReady.push_back({job.key, std::move(decoded)});
            }
            if (shouldSaveCache && !m_stop.load()) {
                saveIconRawCache(cacheId, srcSig, toSave);
            }
        }
        } catch (const std::bad_alloc&) {
            lazyIconBuf.reset();
            svcSleepThread(50'000'000ULL);
        } catch (...) {
            svcSleepThread(20'000'000ULL);
        }
    }
}

bool LibraryManager::update(nxui::GpuDevice& gpu, nxui::Renderer& ren, int maxIconUploads) {
    bool listChanged = false;

    // Stage 1: Instant Switch Titles arrival (or seamless in-place update on AppRecordsChanged)
    if (m_stage1Ready.exchange(false)) {
        std::vector<std::unique_ptr<LibraryEntry>> incoming;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            incoming = std::move(m_pendingSwitchItems);
        }

        // Smart in-place merge/reorder when existing items have the EXACT same Switch TID set!
        // Preserves 100% of already-loaded iconTex & non-Switch items with ZERO GPU pool reset!
        bool sameSwitchSet = !m_items.empty();
        if (sameSwitchSet) {
            std::unordered_map<uint64_t, std::unique_ptr<LibraryEntry>> oldSwitchByTid;
            std::vector<std::unique_ptr<LibraryEntry>> oldNonSwitch;
            size_t curSwitchCount = 0;
            for (const auto& e : m_items) {
                if (e && e->kind == EntryKind::SwitchTitle) ++curSwitchCount;
            }
            if (curSwitchCount != incoming.size()) {
                sameSwitchSet = false;
            } else {
                std::unordered_set<uint64_t> curTids;
                curTids.reserve(curSwitchCount * 2 + 1);
                for (const auto& e : m_items) {
                    if (e && e->kind == EntryKind::SwitchTitle) curTids.insert(e->titleId);
                }
                std::unordered_set<uint64_t> seenInc;
                seenInc.reserve(incoming.size() * 2 + 1);
                if (curTids.size() != curSwitchCount) {
                    sameSwitchSet = false;
                } else {
                    for (const auto& inc : incoming) {
                        if (!inc || curTids.find(inc->titleId) == curTids.end() || !seenInc.insert(inc->titleId).second) {
                            sameSwitchSet = false;
                            break;
                        }
                    }
                }
            }
            if (sameSwitchSet) {
                bool orderChanged = false;
                size_t swIdx = 0;
                for (const auto& e : m_items) {
                    if (e && e->kind == EntryKind::SwitchTitle) {
                        if (e->titleId != incoming[swIdx]->titleId) { orderChanged = true; break; }
                        ++swIdx;
                    }
                }
                oldSwitchByTid.reserve(incoming.size() * 2 + 1);
                for (auto& e : m_items) {
                    if (!e) continue;
                    if (e->kind == EntryKind::SwitchTitle)
                        oldSwitchByTid[e->titleId] = std::move(e);
                    else
                        oldNonSwitch.push_back(std::move(e));
                }
                std::vector<std::unique_ptr<LibraryEntry>> reordered;
                reordered.reserve(incoming.size() + oldNonSwitch.size());
                for (auto& inc : incoming) {
                    auto it = oldSwitchByTid.find(inc->titleId);
                    if (it == oldSwitchByTid.end() || !it->second) continue;
                    auto kept = std::move(it->second);
                    if (kept->title != inc->title && !isHexTidString(inc->title, inc->titleId)) {
                        kept->title = inc->title;
                        listChanged = true;
                    }
                    if (kept->englishTitle.empty() && !inc->englishTitle.empty())
                        kept->englishTitle = inc->englishTitle;
                    if (kept->customCoverPath.empty() && !inc->customCoverPath.empty())
                        kept->customCoverPath = inc->customCoverPath;
                    if (kept->publisher == "Nintendo Switch" && inc->publisher != "Nintendo Switch")
                        kept->publisher = inc->publisher;
                    if (kept->version == "1.0.0" && inc->version != "1.0.0")
                        kept->version = inc->version;
                    if (kept->lastUpdated != inc->lastUpdated)
                        kept->lastUpdated = inc->lastUpdated;
                    if (kept->viewFlags != inc->viewFlags) {
                        applyViewFlagsToEntry(*kept, inc->viewFlags);
                        listChanged = true;
                    }
                    reordered.push_back(std::move(kept));
                }
                for (auto& nonSw : oldNonSwitch) reordered.push_back(std::move(nonSw));
                m_items = std::move(reordered);
                rebuildIndices();
                if (orderChanged) {
                    rebuildFolders();
                    listChanged = true;
                }
            }
        }

        if (!sameSwitchSet) {
            std::vector<std::unique_ptr<LibraryEntry>> preservedNonSwitch;
            {
                std::lock_guard<std::mutex> lk(m_mutex);
                m_iconJobs.clear();
                m_iconReady.clear();
            }
            if (!m_items.empty()) {
                gpu.waitIdle();
                for (auto& e : m_items) {
                    if (e && e->kind != EntryKind::SwitchTitle) {
                        e->iconTex.reset();
                        e->iconRequested = false;
                        e->iconFailed = false;
                        preservedNonSwitch.push_back(std::move(e));
                    }
                }
                m_items.clear();
            }
            m_items = std::move(incoming);
            for (auto& nonSw : preservedNonSwitch) m_items.push_back(std::move(nonSw));
            rebuildIndices();
            rebuildFolders();
            m_ready.store(true);
            listChanged = true;
        }
    }

    // Stage 2: Smart delta sync of Homebrew (.nro) + Tico ROMs (preserves existing GPU icons, adds new, removes deleted!)
    if (m_stage2Ready.exchange(false)) {
        std::vector<std::unique_ptr<LibraryEntry>> extras;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            extras = std::move(m_pendingExtraItems);
        }
        std::unordered_map<std::string, std::unique_ptr<LibraryEntry>> oldExtras;
        std::vector<std::unique_ptr<LibraryEntry>> keptSwitch;
        keptSwitch.reserve(m_items.size());
        size_t oldExtraCount = 0;
        for (auto& e : m_items) {
            if (!e) continue;
            if (e->kind == EntryKind::SwitchTitle) {
                keptSwitch.push_back(std::move(e));
            } else {
                ++oldExtraCount;
                oldExtras[e->key] = std::move(e);
            }
        }

        bool changed = (oldExtraCount != extras.size());
        std::vector<std::unique_ptr<LibraryEntry>> mergedExtras;
        mergedExtras.reserve(extras.size());
        for (auto& inc : extras) {
            if (!inc) continue;
            auto it = oldExtras.find(inc->key);
            if (it != oldExtras.end() && it->second) {
                auto kept = std::move(it->second);
                oldExtras.erase(it);
                if (kept->title != inc->title || kept->englishTitle != inc->englishTitle ||
                    kept->publisher != inc->publisher || kept->version != inc->version ||
                    kept->platform != inc->platform || kept->hasForwarder != inc->hasForwarder ||
                    kept->nroPath != inc->nroPath || kept->romPath != inc->romPath ||
                    kept->customIconPath != inc->customIconPath || kept->customHeroPath != inc->customHeroPath ||
                    kept->customLogoPath != inc->customLogoPath || kept->customCoverPath != inc->customCoverPath) {
                    const bool iconSrcChanged = (kept->customIconPath != inc->customIconPath ||
                                                 kept->nroPath != inc->nroPath);
                    kept->title = inc->title;
                    kept->englishTitle = inc->englishTitle;
                    kept->publisher = inc->publisher;
                    kept->version = inc->version;
                    kept->platform = inc->platform;
                    kept->hasForwarder = inc->hasForwarder;
                    kept->nroPath = inc->nroPath;
                    kept->romPath = inc->romPath;
                    kept->customIconPath = inc->customIconPath;
                    kept->customHeroPath = inc->customHeroPath;
                    kept->customLogoPath = inc->customLogoPath;
                    kept->customCoverPath = inc->customCoverPath;
                    if (iconSrcChanged) {
                        kept->iconTex.reset();
                        kept->iconRequested = false;
                        kept->iconFailed = false;
                    }
                    changed = true;
                }
                mergedExtras.push_back(std::move(kept));
            } else {
                changed = true;
                mergedExtras.push_back(std::move(inc));
            }
        }
        if (!oldExtras.empty()) changed = true; // Some cached ROMs/.nros were deleted from SD

        m_items = std::move(keptSwitch);
        for (auto& ex : mergedExtras) m_items.push_back(std::move(ex));
        rebuildIndices();
        if (changed || !m_ready.load()) {
            rebuildFolders();
            m_ready.store(true);
            listChanged = true;
        }
    }

    std::vector<IconReady> batch;
    batch.reserve(static_cast<size_t>(std::max(1, maxIconUploads)));
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        while (static_cast<int>(batch.size()) < maxIconUploads && !m_iconReady.empty()) {
            batch.push_back(std::move(m_iconReady.front()));
            m_iconReady.pop_front();
        }
    }
    if (!batch.empty()) {
        // Evictable LRU icon VRAM pool (right-sized for heap budget so icons never
        // crowd out heroes, fonts, or CPU worker decodes). Evict BEFORE beginning the upload batch!
        const uint64_t gpuBudget = gpu.imageMemoryBudget();
        const size_t kMaxLiveIconTextures = (gpuBudget >= 50ull * 1024ull * 1024ull) ? 96u
                                          : (gpuBudget >= 36ull * 1024ull * 1024ull) ? 64u
                                                                                     : 48u;
        constexpr size_t kMinProtectedVisibleIcons = 32;

        std::unordered_set<std::string> incomingKeys;
        incomingKeys.reserve(batch.size() * 2 + 1);
        size_t incomingNew = 0;
        for (const auto& ready : batch) {
            incomingKeys.insert(ready.key);
            auto it = m_byKey.find(ready.key);
            if (it != m_byKey.end() && it->second && !it->second->iconTex) {
                ++incomingNew;
            }
        }

        std::vector<LibraryEntry*> liveIcons;
        liveIcons.reserve(kMaxLiveIconTextures + 16);
        for (auto& e : m_items) {
            if (e && e->iconTex && incomingKeys.find(e->key) == incomingKeys.end()) {
                liveIcons.push_back(e.get());
            }
        }

        size_t needEvict = 0;
        if (liveIcons.size() + incomingNew > kMaxLiveIconTextures) {
            needEvict = (liveIcons.size() + incomingNew) - kMaxLiveIconTextures;
        }
#ifdef NXUI_BACKEND_DEKO3D
        const uint64_t availBytes = gpu.imageMemoryAvailableEffective();
        if (availBytes < 4u * 1024u * 1024u && liveIcons.size() > kMinProtectedVisibleIcons) {
            needEvict = std::max<size_t>(needEvict, std::min<size_t>(8, liveIcons.size() - kMinProtectedVisibleIcons));
        }
#endif
        if (needEvict > 0 && liveIcons.size() > kMinProtectedVisibleIcons) {
            needEvict = std::min(needEvict, liveIcons.size() - kMinProtectedVisibleIcons);
            std::nth_element(liveIcons.begin(),
                             liveIcons.begin() + static_cast<std::ptrdiff_t>(needEvict),
                             liveIcons.end(),
                             [](const LibraryEntry* a, const LibraryEntry* b) {
                                 return a->iconLastUsed < b->iconLastUsed;
                             });
            // Texture::~Texture() now defers GPU memory + descriptor retirement
            // by 4 frames — no synchronous gpu.waitIdle() stall during scrolling!
            for (size_t i = 0; i < needEvict; ++i) {
                liveIcons[i]->iconTex.reset();
                liveIcons[i]->iconRequested = false;
                liveIcons[i]->iconFailed = false;
            }
        }

        gpu.beginTextureUploadBatch();
        for (auto& ready : batch) {
            auto it = m_byKey.find(ready.key);
            if (it == m_byKey.end() || !it->second) continue;
            auto* ent = it->second;
            auto tex = std::make_unique<nxui::Texture>();
            if (tex->loadFromPixels(gpu, ren, ready.img.rgba.data(), ready.img.width, ready.img.height)) {
                ent->iconTex = std::move(tex);
                ent->iconLastUsed = ++m_iconLruCounter;
                ent->iconFailed = false;
            } else {
                // Allow retry later if VRAM pressure clears; only mark permanently failed if VRAM was plentiful
                ent->iconRequested = false;
#ifdef NXUI_BACKEND_DEKO3D
                ent->iconFailed = (gpu.imageMemoryAvailable() >= 1024u * 1024u);
#else
                ent->iconFailed = true;
#endif
            }
            ent->rawIcon.clear();
            ent->rawIcon.shrink_to_fit();
        }
        gpu.endTextureUploadBatch();
    }

    return listChanged;
}

void LibraryManager::requestIcon(LibraryEntry& entry) {
    if (entry.kind == EntryKind::Folder)
        return;
    // Always touch LRU timestamp so currently visible icons stay pinned while off-screen icons evict first!
    entry.iconLastUsed = ++m_iconLruCounter;
    if (entry.iconTex || entry.iconRequested || entry.iconFailed)
        return;
    entry.iconRequested = true;
    const bool canLazySwitchIcon = (entry.kind == EntryKind::SwitchTitle && entry.titleId != 0);
    const bool canLazyNroIcon    = (entry.kind == EntryKind::HomebrewNro && !entry.nroPath.empty());
    if (entry.customIconPath.empty() && entry.rawIcon.empty() && !canLazySwitchIcon && !canLazyNroIcon) {
        const std::string customArt = findCustomArtIconByKey(entry.key);
        if (customArt.empty()) {
            entry.iconFailed = true;
            return;
        }
        entry.customIconPath = customArt;
    }
    // C3 FIX: Move rawIcon bytes into IconJob instead of copying (~20 MiB RAM saved)!
    std::vector<uint8_t> movedRaw = std::move(entry.rawIcon);
    entry.rawIcon.shrink_to_fit();
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_iconJobs.push_back({entry.key, entry.titleId, entry.customIconPath,
                              canLazyNroIcon ? entry.nroPath : std::string{}, std::move(movedRaw)});
    }
    m_iconCv.notify_one();
}

void LibraryManager::reloadIconForKey(const std::string& key) {
    auto it = m_byKey.find(key);
    if (it == m_byKey.end() || !it->second) return;
    auto* entry = it->second;
    const uint64_t cacheId = (entry->titleId != 0) ? entry->titleId : extraIconCacheId(entry->key);
    if (cacheId != 0) {
        std::error_code ec;
        fs::remove(iconRawCachePath(cacheId), ec);
    }
    const std::string overrideIcon = findCustomArtIconByKey(entry->key);
    if (!overrideIcon.empty()) {
        entry->customIconPath = overrideIcon;
    } else if (entry->kind != EntryKind::TicoRom) {
        entry->customIconPath.clear();
    }
    entry->iconTex.reset();
    entry->iconRequested = false;
    entry->iconFailed = false;
    requestIcon(*entry);
}

bool LibraryManager::hasCustomIconForKey(const std::string& key, uint64_t titleId) const {
    if (!findCustomArtIconByKey(key).empty()) return true;
    if (titleId != 0) {
        char tidHex[20]{};
        std::snprintf(tidHex, sizeof(tidHex), "%016lX", static_cast<unsigned long>(titleId));
        const std::string caDir = std::string(Config::kCustomArtDir) + "/" + tidHex;
        const std::string cnDir = std::string(Config::kSgdbCacheDir) + "/" + tidHex;
        if (!firstExisting({
                caDir + "/icon.img", caDir + "/icon.png", caDir + "/icon.jpg",
                caDir + "/icon.jpeg", caDir + "/icon.webp", cnDir + "/icon.img",
            }).empty()) {
            return true;
        }
    }
    return false;
}

bool LibraryManager::clearCustomIconForKey(const std::string& key, uint64_t titleId) {
    bool removedAny = false;
    std::error_code ec;
    auto clearDir = [&](const std::string& dir) {
        for (const char* ext : {".img", ".png", ".jpg", ".jpeg", ".webp"}) {
            if (fs::remove(dir + "/icon" + ext, ec)) removedAny = true;
            ec.clear();
        }
    };
    if (!key.empty()) {
        clearDir(std::string(Config::kCustomArtDir) + "/" + sanitizeArtKeyLib(key));
        clearDir(std::string(Config::kSgdbCacheDir) + "/" + sanitizeArtKeyLib(key));
    }
    if (titleId != 0) {
        char tidHex[20]{};
        std::snprintf(tidHex, sizeof(tidHex), "%016lX", static_cast<unsigned long>(titleId));
        clearDir(std::string(Config::kCustomArtDir) + "/" + tidHex);
        clearDir(std::string(Config::kSgdbCacheDir) + "/" + tidHex);
    }
    if (removedAny) {
        switchu::commitSdCard("art_studio_icon_reset");
    }
    reloadIconForKey(key);
    return removedAny;
}

void LibraryManager::enrichEntryMetadata(const std::string& key) {
    auto it = m_byKey.find(key);
    if (it == m_byKey.end() || !it->second) return;
    auto* e = it->second;
    if (e->kind != EntryKind::SwitchTitle || e->titleId == 0) return;
    if (e->publisher != "Nintendo Switch" && e->version != "1.0.0" && !e->englishTitle.empty()) return;

    switchu::control_cache::Meta meta{};
    if (switchu::control_cache::readMeta(e->titleId, meta)) {
        if (meta.publisher[0] != '\0') {
            std::string au = cleanSingleLineStr(meta.publisher, sizeof(meta.publisher));
            if (!au.empty()) e->publisher = std::move(au);
        }
        if (meta.display_version[0] != '\0') {
            e->version = meta.display_version;
        }
        if (e->englishTitle.empty() && meta.english_name[0] != '\0') {
            std::string en = cleanSingleLineStr(meta.english_name, sizeof(meta.english_name));
            if (!en.empty()) e->englishTitle = std::move(en);
        }
        if (isHexTidString(e->title, e->titleId) && meta.name[0] != '\0') {
            std::string nm = cleanSingleLineStr(meta.name, sizeof(meta.name));
            if (!nm.empty()) e->title = std::move(nm);
        }
    }
}

void LibraryManager::updateViewFlags(uint64_t titleId, uint32_t flags) {
    auto it = m_byTitleId.find(titleId);
    if (it == m_byTitleId.end() || !it->second) return;
    auto* e = it->second;
    e->viewFlags        = flags;
    e->isGameCard       = switchu::ns::viewHasFlag(flags, switchu::ns::AppViewFlag_IsGameCard);
    e->gameCardInserted = switchu::ns::viewHasFlag(flags, switchu::ns::AppViewFlag_IsGameCardInserted);
    e->isDownloading    = switchu::ns::viewHasFlag(flags, switchu::ns::AppViewFlag_IsDownloading);
    e->needsUpdate      = switchu::ns::viewHasFlag(flags, switchu::ns::AppViewFlag_NeedsUpdate);
}

const LibraryEntry* LibraryManager::findByTitleId(uint64_t tid) const {
    if (tid == 0) return nullptr;
    auto it = m_byTitleId.find(tid);
    return (it != m_byTitleId.end()) ? it->second : nullptr;
}

std::vector<ArtTarget> LibraryManager::allArtTargets() const {
    std::vector<ArtTarget> out;
    out.reserve(m_items.size());
    for (const auto& e : m_items) {
        if (e->kind == EntryKind::Folder) continue;
        if (e->kind == EntryKind::HomebrewNro && e->hasForwarder) continue;
        ArtTarget t;
        t.key             = e->key;
        t.titleId         = e->titleId;
        t.title           = e->title;
        t.customHeroPath  = e->customHeroPath;
        t.customLogoPath  = e->customLogoPath;
        t.englishTitle    = e->englishTitle;
        t.platform        = e->platform;
        t.ticoSystem      = e->ticoSystem;
        t.isHomebrew      = (e->kind == EntryKind::HomebrewNro);
        t.customCoverPath = e->customCoverPath;
        out.push_back(std::move(t));
    }
    return out;
}

std::string LibraryManager::displayTitle(const LibraryEntry& e, const Config& cfg) {
    auto it = cfg.customNames.find(e.key);
    if (it != cfg.customNames.end() && !it->second.empty())
        return it->second;
    return e.title;
}

void LibraryManager::rebuildCustomFolders(const Config& cfg) {
    m_customFolders.clear();
    static constexpr uint32_t kPaletteTop[5] = {0x38D4F8FFu, 0xFF7FA8FFu, 0xA884FFFFu, 0xFFC247FFu, 0x4BE088FFu};
    static constexpr uint32_t kPaletteBot[5] = {0x1E9CE0FFu, 0xDF5282FFu, 0x7A54E2FFu, 0xEB8F22FFu, 0x22B862FFu};
    for (size_t i = 0; i < cfg.customFolders.size(); ++i) {
        const auto& cf = cfg.customFolders[i];
        auto f = std::make_unique<LibraryEntry>();
        f->kind = EntryKind::Folder;
        f->folderId = "custom:" + std::to_string(i);
        f->key = "fld:" + f->folderId;
        f->title = cf.name;
        f->platform = "Custom Folder";
        f->folderColorTop = nxui::Color(kPaletteTop[i % 5]);
        f->folderColorBot = nxui::Color(kPaletteBot[i % 5]);
        f->folderGlyphCp  = 0xE2C7u; // Folder glyph
        int cnt = 0;
        for (const auto& k : cf.keys) {
            if (m_byKey.find(k) != m_byKey.end()) ++cnt;
        }
        f->folderItemCount = cnt;
        m_customFolders.push_back(std::move(f));
    }
}

std::string LibraryManager::folderTitleForId(const std::string& folderId, const Config* cfg) const {
    if (folderId.empty()) return "All Games";
    if (folderId == "hidden") return "Hidden Titles";
    for (const auto& f : m_folders) {
        if (f->folderId == folderId) return f->title;
    }
    if (folderId.rfind("custom:", 0) == 0 && cfg) {
        int idx = -1;
        try { idx = std::stoi(folderId.substr(7)); } catch (...) {}
        if (idx >= 0 && idx < static_cast<int>(cfg->customFolders.size()))
            return cfg->customFolders[idx].name;
    }
    return folderId;
}

std::vector<LibraryEntry*> LibraryManager::buildView(const std::string& folderId, const Config& cfg,
                                                     const std::string& searchFilter,
                                                     const std::unordered_map<uint64_t, uint64_t>* playSecByTid) {
    std::vector<LibraryEntry*> out;
    rebuildCustomFolders(cfg);

    // Instant Search mode (Tier A): search across ALL non-folder entries!
    if (!searchFilter.empty()) {
        const std::string qLow = toLowerStr(searchFilter);
        for (auto& e : m_items) {
            if (e->kind == EntryKind::Folder) continue;
            if (e->kind == EntryKind::HomebrewNro && e->hasForwarder) continue;
            const std::string nm = toLowerStr(displayTitle(*e, cfg));
            const std::string pl = toLowerStr(e->platform);
            const std::string pb = toLowerStr(e->publisher);
            if (nm.find(qLow) != std::string::npos ||
                pl.find(qLow) != std::string::npos ||
                pb.find(qLow) != std::string::npos) {
                out.push_back(e.get());
            }
        }
        std::stable_sort(out.begin(), out.end(), [&](const LibraryEntry* a, const LibraryEntry* b) {
            return toLowerStr(displayTitle(*a, cfg)) < toLowerStr(displayTitle(*b, cfg));
        });
        return out;
    }

    // Refresh folder counts accurately (excluding forwarder-duplicated .nros in Ports & Retro!)
    for (auto& f : m_folders) {
        int cnt = 0;
        for (const auto& e : m_items) {
            if (cfg.isHidden(e->key)) continue;
            if (f->folderId == "fav") {
                if (e->titleId != 0 && cfg.isFavorite(e->titleId)) ++cnt;
            } else if (f->folderId == "switch") {
                if (e->kind == EntryKind::SwitchTitle) ++cnt;
            } else if (f->folderId == "retro") {
                if (e->kind == EntryKind::SwitchTitle && isRetroOrPort(*e)) ++cnt;
                else if (e->kind == EntryKind::HomebrewNro && !e->hasForwarder && isRetroOrPort(*e)) ++cnt;
            } else if (f->folderId == "hb") {
                if (e->kind == EntryKind::HomebrewNro) ++cnt;
            } else if (f->folderId.rfind("tico:", 0) == 0) {
                std::string sys = f->folderId.substr(5);
                if (e->kind == EntryKind::TicoRom && e->ticoSystem == sys) ++cnt;
            }
        }
        f->folderItemCount = cnt;
    }

    const int folderPlacement = std::clamp(cfg.folderPlacement, 0, 2);

    std::vector<LibraryEntry*> foldersOut;
    std::vector<LibraryEntry*> gamesOut;

    if (folderId.empty()) {
        if (folderPlacement != 2) { // 2 = Hidden: omit all folders from root HOME view
            for (auto& f : m_folders) {
                if (f->folderId == "hb" && !cfg.showHomebrewFolder) continue;
                foldersOut.push_back(f.get());
            }
            for (auto& cf : m_customFolders) {
                foldersOut.push_back(cf.get());
            }
        }
        for (auto& e : m_items) {
            if (cfg.isHidden(e->key)) continue;
            if (e->kind == EntryKind::SwitchTitle) {
                if (!cfg.showPortsRetroOnHome && isRetroOrPort(*e)) continue;
                gamesOut.push_back(e.get());
            }
        }
        if (cfg.showPortsRetroOnHome) {
            for (auto& e : m_items) {
                if (cfg.isHidden(e->key)) continue;
                if (e->kind == EntryKind::HomebrewNro && !e->hasForwarder && isRetroOrPort(*e)) {
                    gamesOut.push_back(e.get());
                } else if (e->kind == EntryKind::TicoRom) {
                    gamesOut.push_back(e.get());
                }
            }
        }
        if (m_switchCount == 0 && !cfg.showPortsRetroOnHome) {
            for (auto& e : m_items) {
                if (cfg.isHidden(e->key)) continue;
                if (e->kind == EntryKind::HomebrewNro && !e->hasForwarder)
                    gamesOut.push_back(e.get());
            }
        }
    } else if (folderId == "hidden") {
        for (auto& e : m_items) {
            if (cfg.isHidden(e->key)) gamesOut.push_back(e.get());
        }
    } else if (folderId.rfind("custom:", 0) == 0) {
        int idx = -1;
        try { idx = std::stoi(folderId.substr(7)); } catch (...) {}
        if (idx >= 0 && idx < static_cast<int>(cfg.customFolders.size())) {
            for (const auto& k : cfg.customFolders[idx].keys) {
                auto it = m_byKey.find(k);
                if (it != m_byKey.end() && it->second) gamesOut.push_back(it->second);
            }
        }
    } else {
        for (auto& e : m_items) {
            if (cfg.isHidden(e->key)) continue;
            bool match = false;
            if (folderId == "fav") {
                match = (e->titleId != 0 && cfg.isFavorite(e->titleId));
            } else if (folderId == "switch") {
                match = (e->kind == EntryKind::SwitchTitle);
            } else if (folderId == "retro") {
                if (e->kind == EntryKind::SwitchTitle && isRetroOrPort(*e)) match = true;
                else if (e->kind == EntryKind::HomebrewNro && !e->hasForwarder && isRetroOrPort(*e)) match = true;
            } else if (folderId == "hb") {
                match = (e->kind == EntryKind::HomebrewNro);
            } else if (folderId.rfind("tico:", 0) == 0) {
                std::string sys = folderId.substr(5);
                match = (e->kind == EntryKind::TicoRom && e->ticoSystem == sys);
            }
            if (match) gamesOut.push_back(e.get());
        }
    }

    // Apply Sort Mode (Custom Order lets users freely reorder Home folders + games & folder contents!)
    if (cfg.sortMode == SortMode::Custom) {
        const std::vector<std::string>* orderVec = nullptr;
        if (folderId.empty()) {
            if (!cfg.customOrder.empty()) orderVec = &cfg.customOrder;
        } else if (folderId.rfind("custom:", 0) != 0) {
            auto it = cfg.customFolderOrders.find(folderId);
            if (it != cfg.customFolderOrders.end() && !it->second.empty())
                orderVec = &it->second;
        }

        if (orderVec) {
            std::unordered_map<std::string, size_t> rank;
            rank.reserve(orderVec->size());
            for (size_t i = 0; i < orderVec->size(); ++i) {
                rank.emplace((*orderVec)[i], i);
            }
            constexpr size_t kUnranked = std::numeric_limits<size_t>::max();
            auto getRank = [&](const LibraryEntry* e) -> size_t {
                auto it = rank.find(e->key);
                return (it != rank.end()) ? it->second : kUnranked;
            };
            auto cmpRank = [&](const LibraryEntry* a, const LibraryEntry* b) {
                return getRank(a) < getRank(b);
            };

            if (folderId.empty() && folderPlacement == 1) {
                // End placement: all non-folder games first (respecting custom order), then all folders at the end
                std::stable_sort(gamesOut.begin(), gamesOut.end(), cmpRank);
                std::stable_sort(foldersOut.begin(), foldersOut.end(), cmpRank);
                out.reserve(gamesOut.size() + foldersOut.size());
                out.insert(out.end(), gamesOut.begin(), gamesOut.end());
                out.insert(out.end(), foldersOut.begin(), foldersOut.end());
                return out;
            }

            out.reserve(foldersOut.size() + gamesOut.size());
            out.insert(out.end(), foldersOut.begin(), foldersOut.end());
            out.insert(out.end(), gamesOut.begin(), gamesOut.end());
            std::stable_sort(out.begin(), out.end(), cmpRank);
            return out;
        }

        out.reserve(foldersOut.size() + gamesOut.size());
        if (folderId.empty() && folderPlacement == 1) {
            out.insert(out.end(), gamesOut.begin(), gamesOut.end());
            out.insert(out.end(), foldersOut.begin(), foldersOut.end());
        } else {
            out.insert(out.end(), foldersOut.begin(), foldersOut.end());
            out.insert(out.end(), gamesOut.begin(), gamesOut.end());
        }
        return out;
    }

    // Apply Sort Mode to game entries (folders placed per cfg.folderPlacement: Start / End / Hidden)
    if (cfg.sortMode == SortMode::Alphabetical) {
        std::stable_sort(gamesOut.begin(), gamesOut.end(), [&](const LibraryEntry* a, const LibraryEntry* b) {
            return toLowerStr(displayTitle(*a, cfg)) < toLowerStr(displayTitle(*b, cfg));
        });
    } else if (cfg.sortMode == SortMode::MostPlayed && playSecByTid) {
        auto getSec = [&](const LibraryEntry* e) -> uint64_t {
            if (e->titleId == 0) return 0;
            auto it = playSecByTid->find(e->titleId);
            return (it != playSecByTid->end()) ? it->second : 0;
        };
        std::stable_sort(gamesOut.begin(), gamesOut.end(), [&](const LibraryEntry* a, const LibraryEntry* b) {
            uint64_t sa = getSec(a), sb = getSec(b);
            if (sa != sb) return sa > sb;
            return toLowerStr(displayTitle(*a, cfg)) < toLowerStr(displayTitle(*b, cfg));
        });
    } else if (cfg.sortMode == SortMode::FavoritesFirst) {
        std::stable_sort(gamesOut.begin(), gamesOut.end(), [&](const LibraryEntry* a, const LibraryEntry* b) {
            bool fa = (a->titleId != 0 && cfg.isFavorite(a->titleId));
            bool fb = (b->titleId != 0 && cfg.isFavorite(b->titleId));
            if (fa != fb) return fa > fb;
            return false;
        });
    }

    out.reserve(foldersOut.size() + gamesOut.size());
    if (folderId.empty() && folderPlacement == 1) {
        out.insert(out.end(), gamesOut.begin(), gamesOut.end());
        out.insert(out.end(), foldersOut.begin(), foldersOut.end());
    } else {
        out.insert(out.end(), foldersOut.begin(), foldersOut.end());
        out.insert(out.end(), gamesOut.begin(), gamesOut.end());
    }
    return out;
}

std::string LibraryManager::launchEntry(const LibraryEntry& entry, bool& outShouldExit) {
    outShouldExit = false;

    if (entry.kind == EntryKind::TicoRom && !entry.romPath.empty()) {
        if (entry.nroPath.empty()) {
            return "No Tico core installed for " + entry.platform;
        }
        std::string safeTitle = entry.title;
        for (char& c : safeTitle) {
            if (c == '"') c = '\'';
            else if (c == '\r' || c == '\n') c = ' ';
        }
        // Exact Tico launch contract: "\"<module.nro>\" \"<rom_path>\" \"<title>\""
        std::string argv = "\"" + entry.nroPath + "\" \"" + entry.romPath + "\" \"" + safeTitle + "\"";
        Result rc = envSetNextLoad(entry.nroPath.c_str(), argv.c_str());
        if (R_SUCCEEDED(rc)) {
            outShouldExit = true;
            return {};
        }
        return "Could not launch Tico module (" + entry.ticoSystem + ")";
    }

    if (entry.kind == EntryKind::HomebrewNro && !entry.nroPath.empty()) {
        std::string argv = "\"" + entry.nroPath + "\"";
        Result rc = envSetNextLoad(entry.nroPath.c_str(), argv.c_str());
        if (R_SUCCEEDED(rc)) {
            outShouldExit = true;
            return {};
        }
        return "Could not chainload NRO (launch from hbmenu/Sphaira)";
    }

    if (entry.kind == EntryKind::SwitchTitle && entry.titleId != 0) {
#ifdef CHRYSALIS_QLAUNCH
        return "Launching via qlaunch...";
#else
        Result rc = appletRequestLaunchApplication(entry.titleId, nullptr);
        if (R_SUCCEEDED(rc)) {
            outShouldExit = true;
            return {};
        }
        return "Preview .nro mode: Switch game launching unlocks in Phase 2 qlaunch!";
#endif
    }

    return "Nothing to launch";
}

std::string LibraryManager::formatBytes(uint64_t bytes) {
    char buf[48]{};
    if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
        std::snprintf(buf, sizeof(buf), "%.2f GB", bytes / (1024.0 * 1024.0 * 1024.0));
    } else if (bytes >= 1024ULL * 1024ULL) {
        std::snprintf(buf, sizeof(buf), "%.1f MB", bytes / (1024.0 * 1024.0));
    } else if (bytes >= 1024ULL) {
        std::snprintf(buf, sizeof(buf), "%.1f KB", bytes / 1024.0);
    } else {
        std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
    }
    return buf;
}

SoftwareStorageInfo LibraryManager::querySoftwareInfo(const LibraryEntry& entry) {
    SoftwareStorageInfo out;
    if (entry.kind == EntryKind::SwitchTitle && entry.titleId != 0) {
        // 1. Storage location (microSD / System NAND / Game Card)
        NsApplicationContentMetaStatus statuses[32]{};
        s32 count = 0;
        if (R_SUCCEEDED(nsListApplicationContentMetaStatus(entry.titleId, 0, statuses, 32, &count)) && count > 0) {
            for (int i = 0; i < count; ++i) {
                const auto sid = static_cast<NcmStorageId>(statuses[i].storageID);
                if (sid == NcmStorageId_GameCard) {
                    out.location = "Game Card";
                    out.isGameCard = true;
                    break;
                } else if (sid == NcmStorageId_SdCard) {
                    out.location = "microSD Card";
                    out.isOnSd = true;
                } else if (sid == NcmStorageId_BuiltInUser && out.location == "Unknown") {
                    out.location = "System Memory";
                    out.isOnNand = true;
                }
            }
        }
        // 2. Occupied size via ns (same safe parser as SwitchU StorageTab!)
        NsApplicationOccupiedSize occ{};
        if (R_SUCCEEDED(nsCalculateApplicationOccupiedSize(entry.titleId, &occ))) {
            uint64_t bestSize = 0;
            for (size_t off = 0; off + sizeof(uint64_t) <= sizeof(occ.unk_x0); off += sizeof(uint64_t)) {
                uint64_t cand = 0;
                std::memcpy(&cand, &occ.unk_x0[off], sizeof(cand));
                if (cand > bestSize && cand < (1ULL << 40)) bestSize = cand;
            }
            out.sizeBytes = bestSize;
        }
        // 3. Check if save data exists for this Title ID
        FsSaveDataInfoReader reader{};
        FsSaveDataFilter filter{};
        filter.filter_by_application_id = true;
        filter.filter_by_save_data_type = true;
        filter.attr.application_id = entry.titleId;
        filter.attr.save_data_type = FsSaveDataType_Account;
        if (R_SUCCEEDED(fsOpenSaveDataInfoReaderWithFilter(&reader, FsSaveDataSpaceId_User, &filter))) {
            FsSaveDataInfo info{};
            s64 got = 0;
            while (R_SUCCEEDED(fsSaveDataInfoReaderRead(&reader, &info, 1, &got)) && got > 0) {
                out.hasSaveData = true;
                out.saveSizeBytes += info.size;
            }
            fsSaveDataInfoReaderClose(&reader);
        }
        out.valid = true;
        return out;
    }

    const std::string& p = (entry.kind == EntryKind::TicoRom) ? entry.romPath : entry.nroPath;
    if (!p.empty()) {
        std::error_code ec;
        auto sz = fs::file_size(p, ec);
        if (!ec) out.sizeBytes = sz;
        out.location = "microSD Card";
        out.valid = true;
    }
    return out;
}

void LibraryManager::softInfoWorkerLoop() {
    moveToWorkerCores();
    while (!m_stop.load()) {
        try {
        SoftInfoJob job;
        {
            std::unique_lock<std::mutex> lk(m_softInfoMutex);
            m_softInfoCv.wait(lk, [this]() { return m_stop.load() || !m_softInfoJobs.empty(); });
            if (m_stop.load()) break;
            job = std::move(m_softInfoJobs.front());
            m_softInfoJobs.pop_front();
        }

        LibraryEntry tmp;
        tmp.key = job.key;
        tmp.kind = job.kind;
        tmp.titleId = job.titleId;
        tmp.nroPath = job.nroPath;
        tmp.romPath = job.romPath;
        tmp.isGameCard = job.isGameCard;

        SoftwareStorageInfo info = querySoftwareInfo(tmp);

        {
            std::lock_guard<std::mutex> lk(m_softInfoMutex);
            m_softInfoInFlight.erase(job.key);
            if (!m_stop.load()) {
                if (m_softInfoCache.size() >= 256) {
                    m_softInfoCache.erase(m_softInfoCache.begin());
                }
                m_softInfoCache[job.key] = std::move(info);
            }
        }
        } catch (...) {
            svcSleepThread(50'000'000ULL);
        }
    }
}

void LibraryManager::requestSoftwareInfoAsync(const LibraryEntry& entry) {
    if (entry.key.empty() || entry.kind == EntryKind::Folder || m_stop.load()) return;
    bool notify = false;
    {
        std::lock_guard<std::mutex> lk(m_softInfoMutex);
        if (m_softInfoCache.find(entry.key) != m_softInfoCache.end()) return;
        if (!m_softInfoInFlight.insert(entry.key).second) return;

        SoftInfoJob job;
        job.key = entry.key;
        job.kind = entry.kind;
        job.titleId = entry.titleId;
        job.nroPath = entry.nroPath;
        job.romPath = entry.romPath;
        job.isGameCard = entry.isGameCard;
        m_softInfoJobs.push_front(std::move(job));
        if (m_softInfoJobs.size() > 32) {
            m_softInfoInFlight.erase(m_softInfoJobs.back().key);
            m_softInfoJobs.pop_back();
        }
        if (!m_softInfoThread.joinable()) {
            m_softInfoThread = std::thread(&LibraryManager::softInfoWorkerLoop, this);
        }
        notify = true;
    }
    if (notify) m_softInfoCv.notify_one();
}

bool LibraryManager::pollSoftwareInfo(const std::string& key, SoftwareStorageInfo& out) const {
    if (key.empty()) return false;
    std::lock_guard<std::mutex> lk(m_softInfoMutex);
    auto it = m_softInfoCache.find(key);
    if (it == m_softInfoCache.end()) return false;
    out = it->second;
    return true;
}

void LibraryManager::invalidateSoftwareInfo(const std::string& key) {
    std::lock_guard<std::mutex> lk(m_softInfoMutex);
    if (key.empty()) {
        m_softInfoCache.clear();
        m_softInfoJobs.clear();
        m_softInfoInFlight.clear();
        return;
    }
    m_softInfoCache.erase(key);
    m_softInfoInFlight.erase(key);
    for (auto it = m_softInfoJobs.begin(); it != m_softInfoJobs.end(); ) {
        if (it->key == key) it = m_softInfoJobs.erase(it);
        else ++it;
    }
}

std::string LibraryManager::deleteSoftware(const LibraryEntry& entry) {
    if (entry.kind == EntryKind::SwitchTitle && entry.titleId != 0) {
        const auto info = querySoftwareInfo(entry);
        if (info.isGameCard) {
            return "Game Card software cannot be deleted from console.";
        }
        Result rc = nsDeleteApplicationCompletely(entry.titleId);
        if (R_FAILED(rc)) {
            char buf[96]{};
            std::snprintf(buf, sizeof(buf), "Delete failed (0x%08X) — may require Title Takeover/qlaunch.", rc);
            return buf;
        }
        invalidateSoftwareInfo(entry.key);
        m_items.erase(std::remove_if(m_items.begin(), m_items.end(),
                                     [tid = entry.titleId](const std::unique_ptr<LibraryEntry>& e) {
                                         return e && e->kind == EntryKind::SwitchTitle && e->titleId == tid;
                                     }),
                      m_items.end());
        rebuildIndices();
        rebuildFolders();
        return {};
    }

    if (entry.kind == EntryKind::TicoRom && !entry.romPath.empty()) {
        std::error_code ec;
        if (fs::remove(entry.romPath, ec) && !ec) {
            switchu::commitSdCard("delete_tico_rom");
            const std::string delKey = entry.key;
            invalidateSoftwareInfo(delKey);
            m_items.erase(std::remove_if(m_items.begin(), m_items.end(),
                                         [&](const std::unique_ptr<LibraryEntry>& e) {
                                             return e && e->key == delKey;
                                         }),
                          m_items.end());
            rebuildIndices();
            rebuildFolders();
            return {};
        }
        return "Could not delete ROM file from SD card.";
    }

    // H7 FIX: Allow deleting Homebrew .nro files cleanly too!
    if (entry.kind == EntryKind::HomebrewNro && !entry.nroPath.empty()) {
        std::error_code ec;
        if (fs::remove(entry.nroPath, ec) && !ec) {
            switchu::commitSdCard("delete_homebrew_nro");
            const std::string delKey = entry.key;
            invalidateSoftwareInfo(delKey);
            m_items.erase(std::remove_if(m_items.begin(), m_items.end(),
                                         [&](const std::unique_ptr<LibraryEntry>& e) {
                                             return e && e->key == delKey;
                                         }),
                          m_items.end());
            rebuildIndices();
            rebuildFolders();
            return {};
        }
        return "Could not delete Homebrew NRO from SD card.";
    }
    return "Cannot delete this item type.";
}

std::string LibraryManager::deleteSaveData(uint64_t titleId, const AccountUid* specificUid) {
    if (titleId == 0) return "No Switch save data for this title.";

    AccountUid uid{};
    bool hasUid = false;
    if (specificUid && accountUidIsValid(specificUid)) {
        uid = *specificUid;
        hasUid = true;
    } else if (R_SUCCEEDED(accountGetPreselectedUser(&uid)) && accountUidIsValid(&uid)) {
        hasUid = true;
    } else if (R_SUCCEEDED(accountGetLastOpenedUser(&uid)) && accountUidIsValid(&uid)) {
        hasUid = true;
    } else {
        s32 got = 0;
        if (R_SUCCEEDED(accountListAllUsers(&uid, 1, &got)) && got > 0 && accountUidIsValid(&uid))
            hasUid = true;
    }

    // H7 FIX: NEVER delete all users' saves if we couldn't identify an active AccountUid!
    if (!hasUid) {
        return "Could not identify active user profile — aborted to protect other users' saves.";
    }

    FsSaveDataInfoReader reader{};
    FsSaveDataFilter filter{};
    filter.filter_by_application_id = true;
    filter.filter_by_save_data_type = true;
    filter.filter_by_user_id = true;
    filter.attr.application_id = titleId;
    filter.attr.save_data_type = FsSaveDataType_Account;
    filter.attr.uid = uid;

    Result rc = fsOpenSaveDataInfoReaderWithFilter(&reader, FsSaveDataSpaceId_User, &filter);
    if (R_FAILED(rc)) return "Could not query save data.";

    std::vector<u64> saveIds;
    FsSaveDataInfo info{};
    s64 got = 0;
    while (R_SUCCEEDED(fsSaveDataInfoReaderRead(&reader, &info, 1, &got)) && got > 0) {
        saveIds.push_back(info.save_data_id);
    }
    fsSaveDataInfoReaderClose(&reader);

    if (saveIds.empty()) return "No save data found for this user.";

    int deleted = 0;
    Result lastErr = 0;
    for (u64 sid : saveIds) {
        Result drc = fsDeleteSaveDataFileSystemBySaveDataSpaceId(FsSaveDataSpaceId_User, sid);
        if (R_SUCCEEDED(drc)) ++deleted;
        else lastErr = drc;
    }
    if (deleted == 0) {
        char buf[96]{};
        std::snprintf(buf, sizeof(buf), "Save delete failed (0x%08X).", lastErr);
        return buf;
    }
    return {};
}

void LibraryManager::startMoveSoftware(uint64_t titleId, bool toSdCard) {
    if (titleId == 0) return;
    {
        std::lock_guard<std::mutex> lk(m_moveMutex);
        if (m_moveStatus.active) return;
        m_moveStatus = SoftwareMoveStatus{};
        m_moveStatus.active = true;
        m_moveStatus.titleId = titleId;
        m_moveStatus.message = toSdCard ? "Moving software to microSD Card..." : "Moving software to System Memory...";
    }
    if (m_moveThread.joinable()) m_moveThread.join();
    m_moveThread = std::thread([this, titleId, toSdCard]() {
        moveToWorkerCores();
        const NcmStorageId dst = toSdCard ? NcmStorageId_SdCard : NcmStorageId_BuiltInUser;
        Result rc = switchu::storage::moveApplication(titleId, dst);
        std::lock_guard<std::mutex> lk(m_moveMutex);
        m_moveStatus.active = false;
        m_moveStatus.finished = true;
        m_moveStatus.success = R_SUCCEEDED(rc);
        if (R_SUCCEEDED(rc)) {
            char tidHex[20]{};
            std::snprintf(tidHex, sizeof(tidHex), "%016lX", static_cast<unsigned long>(titleId));
            invalidateSoftwareInfo(tidHex);
            m_moveStatus.message = toSdCard ? "Moved to microSD Card!" : "Moved to System Memory!";
        } else {
            char buf[96]{};
            std::snprintf(buf, sizeof(buf), "Move failed (0x%08X — check free space).", rc);
            m_moveStatus.message = buf;
        }
    });
}

SoftwareMoveStatus LibraryManager::moveStatus() const {
    std::lock_guard<std::mutex> lk(m_moveMutex);
    return m_moveStatus;
}

void LibraryManager::clearMoveFinished() {
    std::lock_guard<std::mutex> lk(m_moveMutex);
    m_moveStatus.finished = false;
}

} // namespace chrysalis
