#include "services/BackupService.hpp"
#include "core/ClockWrap.hpp"
#include "core/Config.hpp"

#include <nlohmann/json.hpp>
#include <switch.h>
#include <switchu/sd_commit.hpp>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace chrysalis {

namespace {

// Buffered stdio copy (devkitA64 std::filesystem::copy_file can fail on Switch FAT32 sdmc:/)
bool copyFileBuffered(const std::string& srcPath, const std::string& dstPath, uint64_t* outBytes = nullptr) {
    if (outBytes) *outBytes = 0;
    FILE* in = std::fopen(srcPath.c_str(), "rb");
    if (!in) return false;

    std::error_code ec;
    fs::create_directories(fs::path(dstPath).parent_path(), ec);

    FILE* out = std::fopen(dstPath.c_str(), "wb");
    if (!out) {
        std::fclose(in);
        return false;
    }

    std::vector<uint8_t> buf(32 * 1024);
    uint64_t total = 0;
    bool ok = true;
    while (true) {
        const size_t n = std::fread(buf.data(), 1, buf.size(), in);
        if (n > 0) {
            if (std::fwrite(buf.data(), 1, n, out) != n) {
                ok = false;
                break;
            }
            total += n;
        }
        if (n < buf.size()) {
            if (std::ferror(in)) ok = false;
            break;
        }
    }
    const bool flushOk = (std::fflush(out) == 0);
    const bool closeOk = (std::fclose(out) == 0);
    std::fclose(in);

    if (!ok || !flushOk || !closeOk) {
        fs::remove(dstPath, ec);
        return false;
    }
    if (outBytes) *outBytes = total;
    return true;
}

bool writeTextAtomic(const std::string& path, const std::string& content,
                     const char* commitReason = nullptr) {
    std::error_code ec;
    fs::create_directories(fs::path(path).parent_path(), ec);
    const std::string tmpPath = path + ".tmp";
    const std::string bakPath = path + ".bak";
    FILE* f = std::fopen(tmpPath.c_str(), "wb");
    if (!f) return false;
    bool ok = true;
    if (!content.empty()) {
        ok = (std::fwrite(content.data(), 1, content.size(), f) == content.size());
    }
    const bool flushOk = (std::fflush(f) == 0);
    const bool closeOk = (std::fclose(f) == 0);
    if (!ok || !flushOk || !closeOk) {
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
            switchu::commitSdCard("atomic_write_rollback");
            return false;
        }
    }

    if (hadExisting) {
        ec.clear();
        fs::remove(bakPath, ec);
    }
    return true;
}

bool readFileToString(const std::string& path, std::string& out) {
    out.clear();
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    char buf[8192];
    while (true) {
        const size_t n = std::fread(buf, 1, sizeof(buf), f);
        if (n > 0) {
            if (out.size() + n > 4 * 1024 * 1024) { // 4 MiB safety cap for INI/JSON files
                std::fclose(f);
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

bool isSafeBackupId(const std::string& id) {
    if (id.empty() || id.size() > 96) return false;
    if (id == "." || id == "..") return false;
    for (unsigned char c : id) {
        if (c == '/' || c == '\\' || c == ':' || c < 0x20) return false;
    }
    if (id.find("..") != std::string::npos) return false;
    return true;
}

std::string sanitizeLabel(const std::string& raw) {
    std::string out;
    out.reserve(std::min<size_t>(raw.size(), 32));
    for (unsigned char c : raw) {
        if (std::isalnum(c) || c == '_' || c == '-') {
            out.push_back(static_cast<char>(c));
        } else if (std::isspace(c)) {
            if (!out.empty() && out.back() != '_') out.push_back('_');
        }
        if (out.size() >= 32) break;
    }
    while (!out.empty() && (out.back() == '_' || out.back() == '-')) out.pop_back();
    if (out.empty()) return "manual";
    return out;
}

const char* monthShort(int mon1to12) {
    static constexpr const char* kM[12] = {
        "янв", "фев", "мар", "апр", "май", "июн",
        "июл", "авг", "сен", "окт", "ноя", "дек"
    };
    return (mon1to12 >= 1 && mon1to12 <= 12) ? kM[mon1to12 - 1] : "---";
}

std::string formatLocalDateLabel(uint64_t utcSec) {
    if (utcSec == 0) return "Дата неизвестна";
    std::tm tmBuf{};
    if (!chrysalis::clock::toLocalTm(utcSec, tmBuf)) return "Дата неизвестна";
    int hr12 = tmBuf.tm_hour % 12;
    if (hr12 == 0) hr12 = 12;
    char buf[48]{};
    std::snprintf(buf, sizeof(buf), "%s %d, %04d %d:%02d %s",
                  monthShort(tmBuf.tm_mon + 1),
                  tmBuf.tm_mday,
                  tmBuf.tm_year + 1900,
                  hr12,
                  tmBuf.tm_min,
                  (tmBuf.tm_hour >= 12) ? "PM" : "AM");
    return buf;
}

std::string formatTimestampPrefix(uint64_t utcSec) {
    std::tm tmBuf{};
    if (utcSec != 0 && chrysalis::clock::toLocalTm(utcSec, tmBuf)) {
        char buf[80]{};
        std::snprintf(buf, sizeof(buf), "%04d%02d%02d_%02d%02d%02d",
                      tmBuf.tm_year + 1900, tmBuf.tm_mon + 1, tmBuf.tm_mday,
                      tmBuf.tm_hour, tmBuf.tm_min, tmBuf.tm_sec);
        return buf;
    }
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(utcSec));
    return buf;
}

std::string trimAscii(std::string_view sv) {
    size_t s = 0;
    while (s < sv.size() && (sv[s] == ' ' || sv[s] == '\t' || sv[s] == '\r' || sv[s] == '\n')) ++s;
    size_t e = sv.size();
    while (e > s && (sv[e - 1] == ' ' || sv[e - 1] == '\t' || sv[e - 1] == '\r' || sv[e - 1] == '\n')) --e;
    return std::string(sv.substr(s, e - s));
}

std::string toLowerAscii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// Parse an INI section header like "[usb]" (ignoring inline comments after ']').
bool parseSectionHeader(std::string_view line, std::string& outSectionLower) {
    const std::string t = trimAscii(line);
    if (t.size() < 3 || t.front() != '[') return false;
    const size_t close = t.find(']');
    if (close == std::string::npos || close <= 1) return false;
    outSectionLower = toLowerAscii(trimAscii(std::string_view(t).substr(1, close - 1)));
    return !outSectionLower.empty();
}

// Parse active key=value line (not starting with ';' or '#').
bool parseKeyValueLine(std::string_view line, std::string& outKeyLower, std::string& outValue,
                       std::string& outTrailingComment) {
    outKeyLower.clear();
    outValue.clear();
    outTrailingComment.clear();

    const std::string t = trimAscii(line);
    if (t.empty() || t[0] == ';' || t[0] == '#' || t[0] == '[') return false;
    const size_t eq = t.find('=');
    if (eq == std::string::npos) return false;

    outKeyLower = toLowerAscii(trimAscii(std::string_view(t).substr(0, eq)));
    std::string rhs = t.substr(eq + 1);
    const size_t cpos = rhs.find_first_of(";#");
    if (cpos != std::string::npos) {
        outTrailingComment = rhs.substr(cpos);
        rhs.erase(cpos);
    }
    outValue = trimAscii(rhs);
    return !outKeyLower.empty();
}

// Check if a commented-out line inside [usb] looks like "; usb30_force_enabled = ..."
bool isCommentedUsb30Line(std::string_view line) {
    std::string t = trimAscii(line);
    if (t.empty() || (t[0] != ';' && t[0] != '#')) return false;
    size_t i = 0;
    while (i < t.size() && (t[i] == ';' || t[i] == '#' || t[i] == ' ' || t[i] == '\t')) ++i;
    std::string rest = t.substr(i);
    const size_t eq = rest.find('=');
    if (eq == std::string::npos) return false;
    const std::string key = toLowerAscii(trimAscii(std::string_view(rest).substr(0, eq)));
    return key == "usb30_force_enabled";
}

bool parseAtmosphereBoolValue(const std::string& val) {
    const std::string lv = toLowerAscii(trimAscii(val));
    if (lv == "1" || lv == "true" || lv == "u8!0x1" || lv == "u8!0x01" || lv == "u8!1") {
        return true;
    }
    if (lv.rfind("u8!", 0) == 0 && lv.size() > 3) {
        try {
            const unsigned long n = std::stoul(lv.substr(3), nullptr, 0);
            return n != 0;
        } catch (...) {}
    }
    return false;
}

struct SnapshotSource {
    const char* backupFilename;
    const char* sourcePath;
    bool isConfig;
    bool isSgdbOverrides;
};

// Covers both standard Chrysalis paths (sdmc:/switch/ChrysalisNX/config.json) and
// sdmc:/config/ChrysalisNX/{config.json,sgdb_overrides.json} seamlessly.
std::vector<SnapshotSource> discoverSnapshotSources() {
    std::vector<SnapshotSource> out;
    std::error_code ec;

    const char* configPaths[] = {
        Config::kConfigPath,                       // Active ChrysalisNX config (sdmc:/switch/ChrysalisNX/config.json)
        "sdmc:/config/ChrysalisNX/config.json",    // Alternate config location if present
    };
    bool addedPrimaryConfig = false;
    for (const char* p : configPaths) {
        ec.clear();
        if (fs::is_regular_file(p, ec) && !ec) {
            out.push_back({addedPrimaryConfig ? "config_secondary.json" : "config.json", p, true, false});
            addedPrimaryConfig = true;
        }
    }

    const char* sgdbOverridePaths[] = {
        "sdmc:/config/ChrysalisNX/sgdb_overrides.json",
        "sdmc:/switch/ChrysalisNX/sgdb_overrides.json",
        "sdmc:/switch/ChrysalisNX/cache/sgdb/sgdb_overrides.json",
    };
    int ovIdx = 0;
    for (const char* p : sgdbOverridePaths) {
        ec.clear();
        if (fs::is_regular_file(p, ec) && !ec) {
            const char* bname = (ovIdx == 0) ? "sgdb_overrides.json"
                              : (ovIdx == 1) ? "sgdb_overrides_2.json"
                                             : "sgdb_overrides_3.json";
            out.push_back({bname, p, false, true});
            ++ovIdx;
        }
    }
    return out;
}

bool isSafeRestoreTarget(const std::string& targetPath) {
    // Strictly whitelist only the exact 5 known config / sgdb_overrides paths (L-04).
    const std::string lower = toLowerAscii(targetPath);
    const char* const kAllowed[] = {
        Config::kConfigPath,
        "sdmc:/config/ChrysalisNX/config.json",
        "sdmc:/config/ChrysalisNX/sgdb_overrides.json",
        "sdmc:/switch/ChrysalisNX/sgdb_overrides.json",
        "sdmc:/switch/ChrysalisNX/cache/sgdb/sgdb_overrides.json",
    };
    for (const char* allowed : kAllowed) {
        if (lower == toLowerAscii(allowed)) return true;
    }
    return false;
}

} // namespace

bool BackupService::createBackup(const std::string& label,
                                 std::string* outId,
                                 std::string* outError) const {
    return createBackupInternal(label, outId, outError, true);
}

bool BackupService::createBackupInternal(const std::string& label,
                                         std::string* outId,
                                         std::string* outError,
                                         bool commitSd) const {
    if (outId) outId->clear();
    if (outError) outError->clear();

    const auto sources = discoverSnapshotSources();
    if (sources.empty()) {
        if (outError) *outError = "Нет настроек Chrysalis для копирования.";
        return false;
    }

    const uint64_t nowUtc = chrysalis::clock::nowUtcSec();
    const std::string safeLbl = sanitizeLabel(label);
    const std::string baseId = formatTimestampPrefix(nowUtc) + "_" + safeLbl;

    std::error_code ec;
    fs::create_directories(kBackupsRoot, ec);
    if (ec) {
        if (outError) *outError = "Не удалось создать папку копий на SD.";
        return false;
    }

    std::string finalId = baseId;
    fs::path backupDir = fs::path(kBackupsRoot) / finalId;
    for (int suffix = 2; suffix <= 99; ++suffix) {
        ec.clear();
        if (!fs::exists(backupDir, ec)) break;
        finalId = baseId + "_" + std::to_string(suffix);
        backupDir = fs::path(kBackupsRoot) / finalId;
    }

    ec.clear();
    fs::create_directories(backupDir, ec);
    if (ec) {
        if (outError) *outError = "Не удалось создать папку снимка на SD.";
        return false;
    }

    nlohmann::json manifest;
    manifest["version"] = 1;
    manifest["id"] = finalId;
    manifest["label"] = label.empty() ? safeLbl : label;
    manifest["timestamp_utc"] = nowUtc;
    manifest["files"] = nlohmann::json::array();

    uint64_t totalBytes = 0;
    int copiedCount = 0;

    for (const auto& src : sources) {
        const fs::path dstFile = backupDir / src.backupFilename;
        uint64_t bytes = 0;
        if (!copyFileBuffered(src.sourcePath, dstFile.string(), &bytes)) {
            fs::remove_all(backupDir, ec);
            if (outError) *outError = std::string("Не удалось сохранить копию: ") + src.backupFilename;
            return false;
        }
        totalBytes += bytes;
        ++copiedCount;
        manifest["files"].push_back({
            {"backup_name", src.backupFilename},
            {"original_path", src.sourcePath},
            {"size", bytes},
            {"is_config", src.isConfig},
            {"is_sgdb_overrides", src.isSgdbOverrides}
        });
    }
    manifest["total_bytes"] = totalBytes;
    manifest["file_count"] = copiedCount;

    if (!writeTextAtomic((backupDir / "manifest.json").string(),
                         manifest.dump(2, ' ', false, nlohmann::json::error_handler_t::replace) + "\n")) {
        fs::remove_all(backupDir, ec);
        if (outError) *outError = "Ошибка записи описания копии.";
        return false;
    }

    if (commitSd && !switchu::commitSdCard("backup_create")) {
        if (outError) *outError = "Не удалось завершить запись копии на SD.";
        return false;
    }
    if (outId) *outId = finalId;
    return true;
}

std::vector<BackupEntry> BackupService::listBackups() const {
    std::vector<BackupEntry> entries;
    std::error_code ec;
    if (!fs::is_directory(kBackupsRoot, ec) || ec) return entries;

    fs::directory_iterator dirIt(kBackupsRoot, fs::directory_options::skip_permission_denied, ec);
    const fs::directory_iterator dirEnd;
    while (!ec && dirIt != dirEnd) {
        const auto& dirEnt = *dirIt;
        std::error_code itemEc;
        if (dirEnt.is_directory(itemEc) && !itemEc) {
            const std::string id = dirEnt.path().filename().string();
            if (isSafeBackupId(id)) {
                BackupEntry be;
                be.id = id;
                be.dirPath = dirEnt.path().string();

                // Default label parsed from "<YYYYMMDD_HHMMSS>_<label>"
                if (id.size() > 16 && id[8] == '_' && id[15] == '_') {
                    be.label = id.substr(16);
                } else {
                    be.label = id;
                }

                const fs::path manifestPath = dirEnt.path() / "manifest.json";
                bool parsedManifest = false;
                itemEc.clear();
                if (fs::is_regular_file(manifestPath, itemEc) && !itemEc) {
                    std::string raw;
                    if (readFileToString(manifestPath.string(), raw)) {
                        try {
                            auto j = nlohmann::json::parse(raw);
                            if (j.is_object()) {
                                parsedManifest = true;
                                if (j.contains("label") && j["label"].is_string() && !j["label"].get<std::string>().empty()) {
                                    be.label = j["label"].get<std::string>();
                                }
                                if (j.contains("timestamp_utc") && j["timestamp_utc"].is_number_unsigned()) {
                                    be.timestampUtc = j["timestamp_utc"].get<uint64_t>();
                                }
                                if (j.contains("files") && j["files"].is_array()) {
                                    for (const auto& f : j["files"]) {
                                        if (!f.is_object()) continue;
                                        ++be.fileCount;
                                        if (f.contains("size") && f["size"].is_number_unsigned()) {
                                            be.totalBytes += f["size"].get<uint64_t>();
                                        }
                                        if (f.value("is_config", false)) be.hasConfig = true;
                                        if (f.value("is_sgdb_overrides", false)) be.hasSgdbOverrides = true;
                                    }
                                }
                            }
                        } catch (...) {}
                    }
                }

                if (!parsedManifest) {
                    // Fallback inspection for backups created manually or without manifest.json
                    std::error_code subEc;
                    fs::directory_iterator subIt(dirEnt.path(), fs::directory_options::skip_permission_denied, subEc);
                    while (!subEc && subIt != dirEnd) {
                        const auto& f = *subIt;
                        std::error_code fEc;
                        if (f.is_regular_file(fEc) && !fEc) {
                            const std::string fn = f.path().filename().string();
                            if (fn != "manifest.json") {
                                ++be.fileCount;
                                std::error_code szEc;
                                const uintmax_t sz = f.file_size(szEc);
                                if (!szEc && sz != static_cast<uintmax_t>(-1)) {
                                    be.totalBytes += static_cast<uint64_t>(sz);
                                }
                                if (fn == "config.json") be.hasConfig = true;
                                if (fn == "sgdb_overrides.json") be.hasSgdbOverrides = true;
                            }
                        }
                        subEc.clear();
                        subIt.increment(subEc);
                    }
                }

                if (be.fileCount > 0) {
                    be.dateLabel = (be.timestampUtc > 0) ? formatLocalDateLabel(be.timestampUtc) : id.substr(0, std::min<size_t>(15, id.size()));
                    entries.push_back(std::move(be));
                }
            }
        }
        ec.clear();
        dirIt.increment(ec);
    }

    std::sort(entries.begin(), entries.end(), [](const BackupEntry& a, const BackupEntry& b) {
        if (a.timestampUtc != b.timestampUtc) return a.timestampUtc > b.timestampUtc;
        return a.id > b.id;
    });
    return entries;
}

bool BackupService::restoreBackup(const std::string& id, std::string* outError) const {
    if (outError) outError->clear();
    if (!isSafeBackupId(id)) {
        if (outError) *outError = "Неверный ID копии.";
        return false;
    }

    const fs::path backupDir = fs::path(kBackupsRoot) / id;
    std::error_code ec;
    if (!fs::is_directory(backupDir, ec) || ec) {
        if (outError) *outError = "Копия не найдена.";
        return false;
    }

    // Build restore plan first so we validate every source file before touching live config!
    struct RestoreItem {
        std::string srcFile;
        std::string dstPath;
        std::string tmpPath;
        std::string bakPath;
        bool hadOrig = false;
        bool swapped = false;
    };
    std::vector<RestoreItem> plan;

    const fs::path manifestPath = backupDir / "manifest.json";
    if (fs::is_regular_file(manifestPath, ec) && !ec) {
        std::string raw;
        if (readFileToString(manifestPath.string(), raw)) {
            try {
                auto j = nlohmann::json::parse(raw);
                if (j.is_object() && j.contains("files") && j["files"].is_array()) {
                    for (const auto& f : j["files"]) {
                        if (!f.is_object()) continue;
                        const std::string bname = f.value("backup_name", "");
                        const std::string origPath = f.value("original_path", "");
                        if (!isSafeBackupId(bname) || !isSafeRestoreTarget(origPath)) continue;
                        const fs::path src = backupDir / bname;
                        std::error_code fec;
                        if (fs::is_regular_file(src, fec) && !fec) {
                            plan.push_back({src.string(), origPath, origPath + ".restore.tmp", origPath + ".restore.bak", false, false});
                        }
                    }
                }
            } catch (...) {}
        }
    }

    if (plan.empty()) {
        // Fallback plan without manifest.json
        const fs::path cfgSrc = backupDir / "config.json";
        ec.clear();
        if (fs::is_regular_file(cfgSrc, ec) && !ec) {
            plan.push_back({cfgSrc.string(), Config::kConfigPath,
                            std::string(Config::kConfigPath) + ".restore.tmp",
                            std::string(Config::kConfigPath) + ".restore.bak", false, false});
            ec.clear();
            if (fs::is_regular_file("sdmc:/config/ChrysalisNX/config.json", ec) && !ec) {
                const std::string alt = "sdmc:/config/ChrysalisNX/config.json";
                plan.push_back({cfgSrc.string(), alt, alt + ".restore.tmp", alt + ".restore.bak", false, false});
            }
        }
        const fs::path ovSrc = backupDir / "sgdb_overrides.json";
        ec.clear();
        if (fs::is_regular_file(ovSrc, ec) && !ec) {
            const std::string ov = "sdmc:/config/ChrysalisNX/sgdb_overrides.json";
            plan.push_back({ovSrc.string(), ov, ov + ".restore.tmp", ov + ".restore.bak", false, false});
        }
    }

    if (plan.empty()) {
        if (outError) *outError = "В копии нет файлов для восстановления.";
        return false;
    }

    // Pre-validate every JSON file in the restore plan BEFORE modifying live config (H-15).
    for (const auto& item : plan) {
        std::string raw;
        if (!readFileToString(item.srcFile, raw)) {
            if (outError) *outError = "Не удалось прочитать файл копии: " + fs::path(item.srcFile).filename().string();
            return false;
        }
        try {
            auto parsed = nlohmann::json::parse(raw);
            if (!parsed.is_object()) {
                if (outError) *outError = "Повреждён JSON (ожидался объект): " + fs::path(item.srcFile).filename().string();
                return false;
            }
        } catch (...) {
            if (outError) *outError = "Повреждён JSON копии: " + fs::path(item.srcFile).filename().string();
            return false;
        }
    }

    // Safety auto-snapshot of current state before restoring (deferred commit avoids double UI commit, L-04).
    if (!discoverSnapshotSources().empty()) {
        std::string preId, preErr;
        if (!createBackupInternal("pre_restore", &preId, &preErr, false)) {
            if (outError) *outError = "Ошибка создания страховочной копии: " + preErr;
            return false;
        }
    }

    // Stage 1: copy all validated files to .restore.tmp first.
    for (auto& item : plan) {
        if (!copyFileBuffered(item.srcFile, item.tmpPath)) {
            for (const auto& cleanup : plan) {
                std::error_code rmEc;
                fs::remove(cleanup.tmpPath, rmEc);
            }
            if (outError) *outError = "Ошибка подготовки: " + fs::path(item.dstPath).filename().string();
            return false;
        }
    }

    auto rollbackAll = [&]() {
        for (auto it = plan.rbegin(); it != plan.rend(); ++it) {
            std::error_code rbEc;
            if (it->swapped) {
                fs::remove(it->dstPath, rbEc);
                if (it->hadOrig) {
                    rbEc.clear();
                    fs::rename(it->bakPath, it->dstPath, rbEc);
                }
            }
            rbEc.clear();
            fs::remove(it->tmpPath, rbEc);
        }
        switchu::commitSdCard("backup_restore_rollback");
    };

    // Stage 2: swap dst -> .restore.bak, then .restore.tmp -> dst with multi-file rollback (H-15).
    for (auto& item : plan) {
        ec.clear();
        item.hadOrig = fs::is_regular_file(item.dstPath, ec) && !ec;
        if (item.hadOrig) {
            ec.clear();
            fs::remove(item.bakPath, ec);
            ec.clear();
            fs::rename(item.dstPath, item.bakPath, ec);
            if (ec) {
                rollbackAll();
                if (outError) *outError = "Ошибка копирования текущего файла: " + fs::path(item.dstPath).filename().string();
                return false;
            }
        }
        ec.clear();
        fs::rename(item.tmpPath, item.dstPath, ec);
        if (ec) {
            if (item.hadOrig) {
                std::error_code rbEc;
                fs::rename(item.bakPath, item.dstPath, rbEc);
            }
            rollbackAll();
            if (outError) *outError = "Ошибка восстановления: " + fs::path(item.dstPath).filename().string();
            return false;
        }
        item.swapped = true;
    }

    // Stage 3: commit SD before removing .restore.bak; roll back all files if commit fails (H-15).
    if (!switchu::commitSdCard("backup_restore")) {
        rollbackAll();
        if (outError) *outError = "Не удалось сохранить восстановленные настройки на SD.";
        return false;
    }

    for (const auto& item : plan) {
        if (item.hadOrig) {
            std::error_code rmEc;
            fs::remove(item.bakPath, rmEc);
        }
    }
    return true;
}

bool BackupService::deleteBackup(const std::string& id, std::string* outError) const {
    if (outError) outError->clear();
    if (!isSafeBackupId(id)) {
        if (outError) *outError = "Неверный ID копии.";
        return false;
    }
    const fs::path backupDir = fs::path(kBackupsRoot) / id;
    std::error_code ec;
    if (!fs::is_directory(backupDir, ec) || ec) {
        if (outError) *outError = "Копия не найдена.";
        return false;
    }
    fs::remove_all(backupDir, ec);
    if (ec) {
        if (outError) *outError = "Не удалось удалить папку копии с SD.";
        return false;
    }
    if (!switchu::commitSdCard("backup_delete")) {
        if (outError) *outError = "Не удалось завершить удаление копии с SD.";
        return false;
    }
    return true;
}

bool BackupService::isUsb30Enabled() const {
    std::string raw;
    if (!readFileToString(kSystemSettingsPath, raw)) {
        // Crash-recovery fallback to .bak if system_settings.ini was interrupted mid-swap (H-15).
        if (!readFileToString(std::string(kSystemSettingsPath) + ".bak", raw)) return false;
    }

    size_t pos = 0;
    // Strip UTF-8 BOM if present
    if (raw.size() >= 3 &&
        static_cast<unsigned char>(raw[0]) == 0xEF &&
        static_cast<unsigned char>(raw[1]) == 0xBB &&
        static_cast<unsigned char>(raw[2]) == 0xBF) {
        pos = 3;
    }

    std::string currentSection;
    bool result = false;

    while (pos < raw.size()) {
        size_t nl = raw.find('\n', pos);
        const std::string_view line = (nl == std::string::npos)
            ? std::string_view(raw).substr(pos)
            : std::string_view(raw).substr(pos, nl - pos);
        pos = (nl == std::string::npos) ? raw.size() : (nl + 1);

        std::string sec;
        if (parseSectionHeader(line, sec)) {
            currentSection = std::move(sec);
            continue;
        }
        if (currentSection == "usb") {
            std::string key, val, comment;
            if (parseKeyValueLine(line, key, val, comment) && key == "usb30_force_enabled") {
                result = parseAtmosphereBoolValue(val);
            }
        }
    }
    return result;
}

bool BackupService::isUsb30ActiveInHos() const {
    bool active = false;
    const bool alreadyInit = serviceIsActive(setsysGetServiceSession());
    bool openedHere = false;
    if (!alreadyInit) {
        if (R_FAILED(setsysInitialize())) return false;
        openedHere = true;
    }

    u8 val = 0;
    u64 outSize = 0;
    if (R_SUCCEEDED(setsysGetSettingsItemValue("usb", "usb30_force_enabled", &val, sizeof(val), &outSize)) &&
        outSize >= 1) {
        active = (val != 0);
    }

    if (openedHere) {
        setsysExit();
    }
    return active;
}

bool BackupService::setUsb30Enabled(bool enabled, std::string* outError) {
    if (outError) outError->clear();

    std::error_code ec;
    fs::create_directories(fs::path(kSystemSettingsPath).parent_path(), ec);
    if (ec) {
        if (outError) *outError = "Не удалось создать папку /atmosphere/config.";
        return false;
    }

    const std::string sysBakPath = std::string(kSystemSettingsPath) + ".bak";
    bool hadOriginalFile = fs::is_regular_file(kSystemSettingsPath, ec) && !ec;
    if (!hadOriginalFile) {
        ec.clear();
        if (fs::is_regular_file(sysBakPath, ec) && !ec) {
            ec.clear();
            fs::rename(sysBakPath, kSystemSettingsPath, ec);
            if (!ec) hadOriginalFile = true;
        }
    }
    ec.clear();
    const bool hasOriginalBackup = fs::is_regular_file(kSystemSettingsOriginalPath, ec) && !ec;

    // One-time untouched original backup before first edit!
    if (hadOriginalFile && !hasOriginalBackup) {
        if (!copyFileBuffered(kSystemSettingsPath, kSystemSettingsOriginalPath)) {
            if (outError) *outError = "Не удалось сохранить system_settings.original.ini.";
            return false;
        }
        if (!switchu::commitSdCard("usb30_orig_backup")) {
            if (outError) *outError = "Не удалось завершить запись system_settings.original.ini.";
            return false;
        }
    }

    std::string raw;
    if (hadOriginalFile) {
        if (!readFileToString(kSystemSettingsPath, raw)) {
            if (outError) *outError = "Не удалось прочитать system_settings.ini.";
            return false;
        }
    }

    // Preserve UTF-8 BOM and line-ending style (CRLF vs LF).
    std::string bom;
    size_t pos = 0;
    if (raw.size() >= 3 &&
        static_cast<unsigned char>(raw[0]) == 0xEF &&
        static_cast<unsigned char>(raw[1]) == 0xBB &&
        static_cast<unsigned char>(raw[2]) == 0xBF) {
        bom.assign(raw, 0, 3);
        pos = 3;
    }

    const std::string eol = (raw.find("\r\n") != std::string::npos) ? "\r\n" : "\n";
    const std::string targetLine = enabled ? "usb30_force_enabled = u8!0x1"
                                           : "usb30_force_enabled = u8!0x0";

    std::vector<std::string> lines;
    while (pos < raw.size()) {
        size_t nl = raw.find('\n', pos);
        std::string line = (nl == std::string::npos) ? raw.substr(pos) : raw.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(std::move(line));
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }

    int usbSectionStart = -1;
    int usbSectionEnd = -1; // Index of last line belonging to [usb] (inclusive)
    int activeKeyIdx = -1;
    int commentedKeyIdx = -1;
    std::string activeTrailingComment;

    std::string curSec;
    for (int i = 0; i < static_cast<int>(lines.size()); ++i) {
        std::string sec;
        if (parseSectionHeader(lines[i], sec)) {
            if (curSec == "usb" && usbSectionEnd < 0) {
                usbSectionEnd = i - 1;
            }
            curSec = std::move(sec);
            if (curSec == "usb" && usbSectionStart < 0) {
                usbSectionStart = i;
            }
            continue;
        }
        if (curSec == "usb") {
            std::string key, val, comment;
            if (parseKeyValueLine(lines[i], key, val, comment) && key == "usb30_force_enabled") {
                activeKeyIdx = i;
                activeTrailingComment = comment;
            } else if (commentedKeyIdx < 0 && isCommentedUsb30Line(lines[i])) {
                commentedKeyIdx = i;
            }
        }
    }
    if (curSec == "usb" && usbSectionEnd < 0) {
        usbSectionEnd = static_cast<int>(lines.size()) - 1;
    }

    if (activeKeyIdx >= 0) {
        lines[activeKeyIdx] = activeTrailingComment.empty()
                            ? targetLine
                            : (targetLine + " " + activeTrailingComment);
    } else if (commentedKeyIdx >= 0) {
        lines.insert(lines.begin() + commentedKeyIdx + 1, targetLine);
    } else if (usbSectionStart >= 0) {
        // Insert at the end of the [usb] section, right before trailing blank lines if any.
        int insertAt = usbSectionEnd + 1;
        while (insertAt > usbSectionStart + 1 && trimAscii(lines[insertAt - 1]).empty()) {
            --insertAt;
        }
        lines.insert(lines.begin() + insertAt, targetLine);
    } else {
        if (!lines.empty() && !trimAscii(lines.back()).empty()) {
            lines.push_back("");
        }
        lines.push_back("[usb]");
        lines.push_back(targetLine);
    }

    std::string rebuilt = bom;
    rebuilt.reserve(raw.size() + 64);
    for (size_t i = 0; i < lines.size(); ++i) {
        rebuilt += lines[i];
        rebuilt += eol;
    }

    if (!writeTextAtomic(kSystemSettingsPath, rebuilt, "usb30_toggle")) {
        if (outError) *outError = "Не удалось записать обновлённый system_settings.ini.";
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_usb30RebootNeeded = true;
    }
    return true;
}

bool BackupService::usb30RebootNeeded() const {
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_usb30RebootNeeded;
}

void BackupService::clearUsb30RebootNeeded() {
    std::lock_guard<std::mutex> lk(m_mutex);
    m_usb30RebootNeeded = false;
}

} // namespace chrysalis
