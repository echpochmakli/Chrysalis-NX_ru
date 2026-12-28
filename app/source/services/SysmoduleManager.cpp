#include "services/SysmoduleManager.hpp"

#include <nlohmann/json.hpp>
#include <switch.h>
#include <switchu/sd_commit.hpp>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string_view>

namespace fs = std::filesystem;

namespace chrysalis {

namespace {

bool parseStrictTidHex(const std::string& s, uint64_t& outTid) {
    if (s.size() != 16) return false;
    uint64_t val = 0;
    for (char c : s) {
        val <<= 4;
        if (c >= '0' && c <= '9') {
            val |= static_cast<uint64_t>(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            val |= static_cast<uint64_t>(10 + (c - 'a'));
        } else if (c >= 'A' && c <= 'F') {
            val |= static_cast<uint64_t>(10 + (c - 'A'));
        } else {
            return false;
        }
    }
    if (val == 0) return false;
    outTid = val;
    return true;
}

std::string toLowerAscii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string trimWhitespace(std::string s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(start, end - start);
}

struct KnownModuleMeta {
    uint64_t tid;
    const char* name;
    const char* desc;
};

constexpr KnownModuleMeta kWellKnownModules[] = {
    {0x0100000000001000ULL, "Chrysalis-NX / QLaunch", "HOME Menu replacement (protected)"},
    {0x010000000000100DULL, "PhotoViewer Applet",     "System Album applet (protected)"},
    {0x010041544D530000ULL, "Atmosphère ams_mitm",    "Core Atmosphère MITM service (protected)"},
    {0x010000000000BD00ULL, "MissionControl",         "Bluetooth controller compatibility"},
    {0x00FF0000636C6BFFULL, "sys-clk",                "CPU/GPU/MEM clock profile manager"},
    {0x0100000000000351ULL, "sys-clk-OC",             "Overclocked sys-clk profile manager"},
    {0x0100000000000F12ULL, "Fizeau",                 "Display color & night-shift filter"},
    {0x420000000007E51AULL, "nx-ovlloader",           "Tesla / Ultrahand overlay loader"},
    {0x0000000000534C56ULL, "SaltyNX",                "FPS & runtime patching sysmodule"},
    {0x420000000000000EULL, "sys-ftpd",               "Background FTP file server"},
    {0x0100000000000352ULL, "emuiibo",                "Virtual amiibo emulation"},
    {0x4200000000000010ULL, "ldn_mitm",               "Local wireless LAN-play bridge"},
    {0x420000000000000BULL, "sys-patch",              "Runtime Atmosphère patches"},
    {0x690000000000000DULL, "sys-con",                "USB third-party controller driver"},
    {0x00FF0000A53BB665ULL, "sys-con",                "USB third-party controller driver"},
    {0x4200000000000000ULL, "sys-tune",               "Background audio player"},
    {0x4200000000000005ULL, "sys-botbase",            "Network automation & memory bridge"},
    {0x0100000000000069ULL, "sys-dvr",                "USB/Network video streaming"},
    {0x00FF747765616BFFULL, "sys-tweak",              "Custom system tweaks"},
    {0x4200000000000013ULL, "TriPlayer",              "Background music sysmodule"},
    {0x00FF0000B378D640ULL, "sys-screenuploader",     "Automatic screenshot uploader"},
};

const KnownModuleMeta* findKnownMeta(uint64_t tid) {
    for (const auto& entry : kWellKnownModules) {
        if (entry.tid == tid) return &entry;
    }
    return nullptr;
}

void parseToolboxJson(const fs::path& jsonPath, SysmoduleInfo& info) {
    std::ifstream in(jsonPath);
    if (!in.is_open()) return;
    try {
        nlohmann::json j;
        in >> j;
        if (!j.is_object()) return;
        info.hasToolboxJson = true;

        if (j.contains("name") && j["name"].is_string()) {
            std::string nm = trimWhitespace(j["name"].get<std::string>());
            if (!nm.empty()) info.name = std::move(nm);
        }
        if (j.contains("description") && j["description"].is_string()) {
            std::string desc = trimWhitespace(j["description"].get<std::string>());
            if (!desc.empty()) info.description = std::move(desc);
        }
        if (j.contains("requires_reboot")) {
            if (j["requires_reboot"].is_boolean()) {
                info.requiresReboot = j["requires_reboot"].get<bool>();
            } else if (j["requires_reboot"].is_number_integer()) {
                info.requiresReboot = (j["requires_reboot"].get<int>() != 0);
            }
        }
    } catch (...) {
        // Ignore malformed toolbox.json; fallback metadata still applies.
    }
}

} // namespace

bool SysmoduleManager::isProtected(uint64_t tid) {
    // Core HOS / Atmosphère sysmodules (0000..005F; keeps 0x0069 sys-dvr toggleable)
    if (tid >= 0x0100000000000000ULL && tid <= 0x010000000000005FULL) return true;
    // HOS System Applets including QLaunch (1000) and PhotoViewer (100D) (1000..1FFF)
    if (tid >= 0x0100000000001000ULL && tid <= 0x0100000000001FFFULL) return true;
    // Atmosphère ams_mitm
    if (tid == 0x010041544D530000ULL) return true;
    return false;
}

std::string SysmoduleManager::wellKnownName(uint64_t tid) {
    if (const auto* meta = findKnownMeta(tid)) {
        return meta->name;
    }
    return {};
}

std::string SysmoduleManager::formatTidHex(uint64_t tid) {
    char buf[20]{};
    std::snprintf(buf, sizeof(buf), "%016llX", static_cast<unsigned long long>(tid));
    return buf;
}

void SysmoduleManager::refresh() {
    std::vector<SysmoduleInfo> found;
    std::error_code ec;

    if (fs::is_directory(kContentsDir, ec) && !ec) {
        fs::directory_iterator it(kContentsDir, fs::directory_options::skip_permission_denied, ec);
        const fs::directory_iterator end;
        while (!ec && it != end) {
            const auto& entry = *it;
            const std::string folderName = entry.path().filename().string();
            uint64_t tid = 0;
            std::error_code itemEc;
            if (parseStrictTidHex(folderName, tid) && entry.is_directory(itemEc) && !itemEc) {
                // Real sysmodules MUST have exefs.nsp AND either toolbox.json or flags/ directory.
                // This strictly filters out retail game LayeredFS mods, cheats, and romfs patches.
                const fs::path exefsNsp = entry.path() / "exefs.nsp";
                const fs::path toolboxPath = entry.path() / "toolbox.json";
                const fs::path flagsDir = entry.path() / "flags";

                itemEc.clear();
                const bool hasExefs = fs::is_regular_file(exefsNsp, itemEc) && !itemEc;
                if (hasExefs) {
                    itemEc.clear();
                    const bool hasToolbox = fs::is_regular_file(toolboxPath, itemEc) && !itemEc;
                    itemEc.clear();
                    const bool hasFlagsDir = fs::is_directory(flagsDir, itemEc) && !itemEc;
                    if (hasToolbox || hasFlagsDir) {
                        SysmoduleInfo info;
                        info.tid = tid;
                        info.tidHex = formatTidHex(tid);
                        info.dirPath = entry.path().string();
                        info.isProtected = isProtected(tid);

                        if (const auto* meta = findKnownMeta(tid)) {
                            info.name = meta->name;
                            info.description = meta->desc;
                        }
                        if (hasToolbox) {
                            parseToolboxJson(toolboxPath, info);
                        }
                        if (info.name.empty()) {
                            info.name = info.tidHex;
                        }

                        itemEc.clear();
                        const fs::path boot2Flag = flagsDir / "boot2.flag";
                        info.bootEnabled = fs::is_regular_file(boot2Flag, itemEc) && !itemEc;

                        found.push_back(std::move(info));
                    }
                }
            }
            ec.clear();
            it.increment(ec);
        }
    }

    // Query live running state in ONE short-lived scoped pm:dmnt session (0 pinned IPC!).
    if (!found.empty()) {
        if (R_SUCCEEDED(pmdmntInitialize())) {
            for (auto& mod : found) {
                u64 pid = 0;
                if (R_SUCCEEDED(pmdmntGetProcessId(&pid, mod.tid)) && pid != 0) {
                    mod.isRunning = true;
                }
            }
            pmdmntExit();
        }
    }

    std::sort(found.begin(), found.end(), [](const SysmoduleInfo& a, const SysmoduleInfo& b) {
        if (a.isProtected != b.isProtected) {
            return !a.isProtected && b.isProtected; // User-toggleable sysmodules first
        }
        const std::string la = toLowerAscii(a.name);
        const std::string lb = toLowerAscii(b.name);
        if (la != lb) return la < lb;
        return a.tid < b.tid;
    });

    std::lock_guard<std::mutex> lk(m_mutex);
    m_modules = std::move(found);
}

std::vector<SysmoduleInfo> SysmoduleManager::modules() const {
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_modules;
}

bool SysmoduleManager::findModule(uint64_t tid, SysmoduleInfo& out) const {
    std::lock_guard<std::mutex> lk(m_mutex);
    for (const auto& m : m_modules) {
        if (m.tid == tid) {
            out = m;
            return true;
        }
    }
    return false;
}

bool SysmoduleManager::toggleBoot(uint64_t tid, std::string* outError) {
    bool curEnabled = false;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        auto it = std::find_if(m_modules.begin(), m_modules.end(),
                               [tid](const SysmoduleInfo& m) { return m.tid == tid; });
        if (it == m_modules.end()) {
            if (outError) *outError = "Sysmodule not found.";
            return false;
        }
        curEnabled = it->bootEnabled;
    }
    return setBootEnabled(tid, !curEnabled, outError);
}

bool SysmoduleManager::setBootEnabled(uint64_t tid, bool enable, std::string* outError) {
    if (outError) outError->clear();

    if (isProtected(tid)) {
        if (outError) *outError = "Protected system module cannot be modified.";
        return false;
    }

    std::string dirPath;
    bool wasEnabled = false;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        auto it = std::find_if(m_modules.begin(), m_modules.end(),
                               [tid](const SysmoduleInfo& m) { return m.tid == tid; });
        if (it == m_modules.end()) {
            if (outError) *outError = "Sysmodule not found.";
            return false;
        }
        dirPath = it->dirPath;
        wasEnabled = it->bootEnabled;
    }

    if (wasEnabled == enable) {
        return true;
    }

    const fs::path flagsDir = fs::path(dirPath) / "flags";
    const fs::path boot2Flag = flagsDir / "boot2.flag";
    std::error_code ec;

    if (enable) {
        fs::create_directories(flagsDir, ec);
        if (ec) {
            if (outError) *outError = "Failed to create flags directory on SD.";
            return false;
        }
        FILE* f = std::fopen(boot2Flag.string().c_str(), "wb");
        if (!f) {
            if (outError) *outError = "Failed to create boot2.flag on SD.";
            return false;
        }
        const bool flushOk = (std::fflush(f) == 0);
        const bool closeOk = (std::fclose(f) == 0);
        if (!flushOk || !closeOk) {
            std::error_code rmEc;
            fs::remove(boot2Flag, rmEc);
            if (outError) *outError = "Failed to finalize boot2.flag on SD.";
            return false;
        }
        if (!switchu::commitSdCard("sysmodule_enable")) {
            std::error_code rmEc;
            fs::remove(boot2Flag, rmEc);
            if (outError) *outError = "Failed to commit boot2.flag to SD.";
            return false;
        }
    } else {
        fs::remove(boot2Flag, ec);
        std::error_code existsEc;
        if (ec && (fs::exists(boot2Flag, existsEc) || existsEc)) {
            if (outError) *outError = "Failed to remove boot2.flag from SD.";
            return false;
        }
        if (!switchu::commitSdCard("sysmodule_disable")) {
            if (outError) *outError = "Failed to commit SD changes after disabling sysmodule.";
            return false;
        }
    }

    {
        std::lock_guard<std::mutex> lk(m_mutex);
        for (auto& m : m_modules) {
            if (m.tid == tid) {
                m.bootEnabled = enable;
                break;
            }
        }
        m_rebootNeeded = true;
    }
    return true;
}

bool SysmoduleManager::rebootNeeded() const {
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_rebootNeeded;
}

void SysmoduleManager::clearRebootNeeded() {
    std::lock_guard<std::mutex> lk(m_mutex);
    m_rebootNeeded = false;
}

size_t SysmoduleManager::count() const {
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_modules.size();
}

size_t SysmoduleManager::runningCount() const {
    std::lock_guard<std::mutex> lk(m_mutex);
    size_t n = 0;
    for (const auto& m : m_modules) {
        if (m.isRunning) ++n;
    }
    return n;
}

size_t SysmoduleManager::bootEnabledCount() const {
    std::lock_guard<std::mutex> lk(m_mutex);
    size_t n = 0;
    for (const auto& m : m_modules) {
        if (m.bootEnabled) ++n;
    }
    return n;
}

} // namespace chrysalis
