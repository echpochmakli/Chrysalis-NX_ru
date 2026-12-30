#pragma once
#include <switch.h>
#include <switchu/smi_protocol.hpp>
#include <cstdint>
#include <string>
#include <vector>

namespace chrysalis {

// Chrysalis-NX extension commands (backward-compatible with SwitchU daemon; handled by chrysalis-daemon)
inline constexpr uint32_t kChrysalisCmdRebootToHekate        = 47;
inline constexpr uint32_t kChrysalisCmdLaunchHomebrewWithArgs = 48;
inline constexpr uint32_t kChrysalisCmdLaunchShop            = 49;
inline constexpr uint32_t kChrysalisCmdLaunchWebBrowser      = 50;
inline constexpr uint32_t kChrysalisCmdStartGamepadPairing   = 51;
inline constexpr uint32_t kChrysalisCmdStopGamepadPairing    = 52;

struct LaunchHomebrewWithArgsPayload {
    char path[0x300];
    char argv[0x800];
    uint8_t full_ram; // 0 = applet, 1 = Full-RAM 36-bit, 2 = Full-RAM 39-bit (Chromium NX)
    uint8_t _pad[7];
};
static_assert(sizeof(LaunchHomebrewWithArgsPayload) == 0x300 + 0x800 + 8);

struct LaunchWebBrowserPayload {
    char url[0x400];
};
static_assert(sizeof(LaunchWebBrowserPayload) == 0x400);

class DaemonBridge {
public:
    static bool isQLaunchBuild() {
#ifdef CHRYSALIS_QLAUNCH
        return true;
#else
        return false;
#endif
    }

    // Pop the 3 startup InData blocks sent by daemon (MenuStartMode, SystemStatus, MenuTimeSeed)
    void initialize();

    // Send MenuReady (unlocks daemon catalog polling + restores normal clocks + clears boot strike counter!)
    void notifyMenuReady();
    void notifyMenuClosing();
    void setLockScreenConfig(bool enabled, uint8_t powerButtonMode = 0);

    // Non-blocking drain of all DaemonNotification messages pushed by daemon via InteractiveInData
    std::vector<switchu::smi::DaemonNotification> pollNotifications();

    // Application lifecycle
    bool launchApplication(uint64_t titleId, const AccountUid& uid);
    bool resumeApplication();
    bool terminateApplication(bool fastClose = false);

    // Homebrew & Tico launching
    bool launchHomebrewNro(const std::string& nroPath);
    bool launchHomebrewFullRam(const std::string& nroPath = "");
    bool launchHomebrewWithArgs(const std::string& nroPath, const std::string& argv, bool fullRam, bool use39Bit = false);

    // System LibraryApplets (must be delegated to daemon under QLaunch to avoid AM deadlocks)
    bool launchNetConnect();
    bool launchControllers();
    bool launchControllerRemapping();
    bool launchNativeAlbum();
    bool launchMiiEditor();
    bool launchUserPage(const AccountUid& uid);
    bool launchUserCreator();
    bool launchShop(const AccountUid& uid);
    bool launchWebBrowser(const std::string& url = "https://www.google.com");

    // Hardware & Power (AutoRCM-safe reboot + Reboot to Hekate + daemon-owned lbl & btm:sys)
    bool setBrightness(float b);
    bool setBluetoothAudioDiscovering(bool enable);
    bool setBluetoothGamepadPairing(bool enable);
    bool setManualDateTime(uint32_t year, uint32_t month, uint32_t day, uint32_t hour, uint32_t minute);
    bool setPosixNetworkTime(uint64_t posixUtc);
    // Thread-safe static helper for SystemInfo::syncClockFromHttps() under QLaunch (M-02).
    static bool sendPosixNetworkTimeStatic(uint64_t posixUtc);
    bool enterSleep();
    bool shutdownConsole();
    bool rebootConsole();
    bool rebootToHekate();

    // Cached state from daemon startup & notifications
    switchu::smi::MenuStartMode startMode() const { return m_startMode; }
    uint64_t suspendedAppId() const { return m_suspendedAppId; }
    bool hasSuspendedApp() const { return m_suspendedAppId != 0; }
    bool suspendedIsHomebrew() const { return m_suspendedAppId != 0 && m_suspendedIsHomebrew; }
    const std::string& suspendedHomebrewKey() const { return m_suspendedHbKey; }
    const std::string& suspendedHomebrewTitle() const { return m_suspendedHbTitle; }
    bool lockWakeRequested() const { return m_lockWake; }
    bool parentalLockActive() const { return m_parentalLock; }
    const switchu::smi::MenuTimeSeed& timeSeed() const { return m_timeSeed; }
    const switchu::smi::OperationOutcome& lastFailure() const { return m_lastFailure; }

    void setSuspendedAppId(uint64_t tid) {
        m_suspendedAppId = tid;
        if (tid == 0) {
            m_suspendedIsHomebrew = false;
            m_suspendedHbKey.clear();
            m_suspendedHbTitle.clear();
        }
    }
    void recordFullRamLaunch(const std::string& entryKey, const std::string& displayTitle);
    void clearFullRamLaunch();

private:
    bool sendRawCommand(uint32_t msgId, const void* payload = nullptr, size_t payloadSize = 0);
    void loadActiveFullRamMeta();

    bool m_initialized = false;
    bool m_readySent = false;
    switchu::smi::MenuStartMode m_startMode = switchu::smi::MenuStartMode::MainMenu;
    uint64_t m_suspendedAppId = 0;
    bool m_suspendedIsHomebrew = false;
    std::string m_suspendedHbKey;
    std::string m_suspendedHbTitle;
    bool m_lockWake = false;
    bool m_parentalLock = false;
    switchu::smi::MenuTimeSeed m_timeSeed{};
    switchu::smi::OperationOutcome m_lastFailure{};
};

} // namespace chrysalis
