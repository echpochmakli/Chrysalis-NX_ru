#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace chrysalis {

struct BackupEntry {
    std::string id;              // Folder name: "<YYYYMMDD_HHMMSS>_<label>"
    std::string label;           // Human-readable label
    std::string dirPath;         // "sdmc:/config/ChrysalisNX/backups/<id>"
    uint64_t timestampUtc = 0;
    std::string dateLabel;       // Local formatted date/time
    uint64_t totalBytes = 0;
    int fileCount = 0;
    bool hasConfig = false;
    bool hasSgdbOverrides = false;
};

// Config/Layout Snapshot Backup & Restore + Safe Atmosphère USB 3.0 Homebrew Toggle
// (inspired by HeliumNX). Uses buffered stdio copies + atomic renames + fsdevCommitDevice.
class BackupService {
public:
    static constexpr const char* kBackupsRoot =
        "sdmc:/config/ChrysalisNX/backups";
    static constexpr const char* kSystemSettingsPath =
        "sdmc:/atmosphere/config/system_settings.ini";
    static constexpr const char* kSystemSettingsOriginalPath =
        "sdmc:/atmosphere/config/system_settings.original.ini";

    BackupService() = default;
    ~BackupService() = default;

    // Snapshot Chrysalis config.json (+ sgdb_overrides.json if present) into
    // sdmc:/config/ChrysalisNX/backups/<timestamp>_<label>/ and commit SD.
    bool createBackup(const std::string& label = "manual",
                      std::string* outId = nullptr,
                      std::string* outError = nullptr) const;

    // List available backups sorted newest-first.
    std::vector<BackupEntry> listBackups() const;

    // Restore a backup by ID. Automatically snapshots the current state as
    // "pre_restore" before replacing any files so users can never lose their setup.
    // Caller should invoke Config::load() after a successful restore.
    bool restoreBackup(const std::string& id, std::string* outError = nullptr) const;

    // Permanently delete a backup snapshot by ID and commit SD.
    bool deleteBackup(const std::string& id, std::string* outError = nullptr) const;

    // Safe Atmosphère USB 3.0 toggle (sdmc:/atmosphere/config/system_settings.ini).
    // Parses [usb] -> usb30_force_enabled = u8!0x1 / u8!0x0 (BOM & CRLF safe).
    bool isUsb30Enabled() const;

    // Optional live HOS readback via setsysGetSettingsItemValue (scoped, 0 pinned IPC).
    bool isUsb30ActiveInHos() const;

    // Updates [usb] -> usb30_force_enabled while preserving all other lines & comments.
    // Saves a one-time system_settings.original.ini backup before first edit and commits SD.
    bool setUsb30Enabled(bool enabled, std::string* outError = nullptr);

    // True if setUsb30Enabled() was changed and a reboot is recommended.
    bool usb30RebootNeeded() const;
    void clearUsb30RebootNeeded();

private:
    bool createBackupInternal(const std::string& label,
                              std::string* outId,
                              std::string* outError,
                              bool commitSd) const;

    mutable std::mutex m_mutex;
    bool m_usb30RebootNeeded = false;
};

} // namespace chrysalis
