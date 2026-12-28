#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace chrysalis {

struct SysmoduleInfo {
    uint64_t tid = 0;
    std::string tidHex;          // 16-char uppercase hex (e.g. "010000000000BD00")
    std::string name;            // From toolbox.json or well-known TID fallback
    std::string description;     // Optional short summary
    std::string dirPath;         // e.g. "sdmc:/atmosphere/contents/010000000000BD00"
    bool hasToolboxJson = false;
    bool requiresReboot = true;
    bool bootEnabled = false;    // flags/boot2.flag exists
    bool isRunning = false;      // Live status from scoped pmdmnt query during refresh()
    bool isProtected = false;    // Hard safety protect-list (cannot be disabled)
};

// Zero-IPC Atmosphère Sysmodules Manager (inspired by HeliumNX + ovl-sysmodules).
// Never pins pm:dmnt globally: opens pmdmnt only briefly during refresh(), queries
// active PIDs, and immediately closes it.
class SysmoduleManager {
public:
    static constexpr const char* kContentsDir = "sdmc:/atmosphere/contents";

    SysmoduleManager() = default;
    ~SysmoduleManager() = default;

    // Rescan sdmc:/atmosphere/contents/<16-hex>/ and probe live running state via
    // a single short-lived scoped pmdmntInitialize() -> pmdmntExit() window.
    void refresh();

    // Thread-safe snapshot of discovered sysmodules (sorted alphabetically by name).
    std::vector<SysmoduleInfo> modules() const;

    // Lookup by TID; returns false if not found in last refresh().
    bool findModule(uint64_t tid, SysmoduleInfo& out) const;

    // Toggle or explicitly set flags/boot2.flag for a sysmodule and commit SD.
    // Refuses disabling any isProtected(tid) module to prevent bricking.
    bool toggleBoot(uint64_t tid, std::string* outError = nullptr);
    bool setBootEnabled(uint64_t tid, bool enable, std::string* outError = nullptr);

    // Tracks whether any boot flag was changed since boot / last clearRebootNeeded().
    bool rebootNeeded() const;
    void clearRebootNeeded();

    size_t count() const;
    size_t runningCount() const;
    size_t bootEnabledCount() const;

    // Hard safety protect-list: refuses modifying Chrysalis/QLaunch and all HOS System
    // Applets (0100000000001000..0100000000001FFF), core HOS/Atmosphère sysmodules
    // (0100000000000000..010000000000005F, keeping 0100000000000069 sys-dvr toggleable),
    // and Atmosphère ams_mitm (010041544D530000).
    static bool isProtected(uint64_t tid);

    // Fallback friendly name for well-known Atmosphère sysmodule TIDs (empty if unknown).
    static std::string wellKnownName(uint64_t tid);

    // Format a 64-bit title ID as 16-character uppercase hex.
    static std::string formatTidHex(uint64_t tid);

private:
    mutable std::mutex m_mutex;
    std::vector<SysmoduleInfo> m_modules;
    bool m_rebootNeeded = false;
};

} // namespace chrysalis
