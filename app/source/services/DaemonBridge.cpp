#include "services/DaemonBridge.hpp"
#include <switchu/smi_helpers.hpp>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>

namespace chrysalis {

namespace {
constexpr const char* kActiveFullRamMetaPath = "sdmc:/switch/ChrysalisNX/cache/active_fullram.txt";
constexpr const char* kActiveFullRamMetaTmp  = "sdmc:/switch/ChrysalisNX/cache/active_fullram.txt.tmp";
constexpr const char* kActiveFullRamMetaBak  = "sdmc:/switch/ChrysalisNX/cache/active_fullram.txt.bak";

std::mutex& daemonIpcMutex() {
    static std::mutex& mu = *new std::mutex;
    return mu;
}

bool sendRawCommandStatic(uint32_t msgId, const void* payload, size_t payloadSize) {
#ifdef CHRYSALIS_QLAUNCH
    std::lock_guard<std::mutex> lk(daemonIpcMutex());
    switchu::smi::StorageWriter w(static_cast<switchu::smi::SystemMessage>(msgId));
    if (payload && payloadSize > 0) {
        w.pushBytes(payload, payloadSize);
    }
    AppletStorage st{};
    if (R_FAILED(w.createStorage(st))) return false;
    Result rc = appletPushInteractiveOutData(&st);
    if (R_FAILED(rc)) {
        appletStorageClose(&st);
        return false;
    }
    return true;
#else
    (void)msgId; (void)payload; (void)payloadSize;
    return false;
#endif
}
} // namespace

void DaemonBridge::loadActiveFullRamMeta() {
    m_suspendedHbKey.clear();
    m_suspendedHbTitle.clear();
    FILE* f = std::fopen(kActiveFullRamMetaPath, "rb");
    if (!f) f = std::fopen(kActiveFullRamMetaBak, "rb");
    if (!f) return;
    char l1[512]{}, l2[512]{};
    if (std::fgets(l1, sizeof(l1), f)) {
        m_suspendedHbKey = l1;
        while (!m_suspendedHbKey.empty() &&
               (m_suspendedHbKey.back() == '\n' || m_suspendedHbKey.back() == '\r'))
            m_suspendedHbKey.pop_back();
    }
    if (std::fgets(l2, sizeof(l2), f)) {
        m_suspendedHbTitle = l2;
        while (!m_suspendedHbTitle.empty() &&
               (m_suspendedHbTitle.back() == '\n' || m_suspendedHbTitle.back() == '\r'))
            m_suspendedHbTitle.pop_back();
    }
    std::fclose(f);
}

void DaemonBridge::recordFullRamLaunch(const std::string& entryKey, const std::string& displayTitle) {
    m_suspendedHbKey = entryKey;
    m_suspendedHbTitle = displayTitle;
    std::error_code ec;
    std::filesystem::create_directories("sdmc:/switch/ChrysalisNX/cache", ec);
    bool writeOk = false;
    if (FILE* f = std::fopen(kActiveFullRamMetaTmp, "wb")) {
        const int r1 = std::fprintf(f, "%s\n%s\n", entryKey.c_str(), displayTitle.c_str());
        const int fl = std::fflush(f);
        const int err = std::ferror(f);
        const int cl = std::fclose(f);
        writeOk = (r1 > 0 && fl == 0 && err == 0 && cl == 0);
    }
    if (!writeOk) {
        ec.clear();
        std::filesystem::remove(kActiveFullRamMetaTmp, ec);
        return;
    }
    ec.clear();
    const bool hadExisting = std::filesystem::exists(kActiveFullRamMetaPath, ec) && !ec;
    if (hadExisting) {
        ec.clear();
        std::filesystem::remove(kActiveFullRamMetaBak, ec);
        ec.clear();
        std::filesystem::rename(kActiveFullRamMetaPath, kActiveFullRamMetaBak, ec);
    }
    ec.clear();
    std::filesystem::rename(kActiveFullRamMetaTmp, kActiveFullRamMetaPath, ec);
    if (ec) {
        if (hadExisting) {
            std::error_code rec;
            std::filesystem::rename(kActiveFullRamMetaBak, kActiveFullRamMetaPath, rec);
        }
        std::error_code tec;
        std::filesystem::remove(kActiveFullRamMetaTmp, tec);
        return;
    }
    if (hadExisting) {
        ec.clear();
        std::filesystem::remove(kActiveFullRamMetaBak, ec);
    }
}

void DaemonBridge::clearFullRamLaunch() {
    m_suspendedIsHomebrew = false;
    m_suspendedHbKey.clear();
    m_suspendedHbTitle.clear();
    std::remove(kActiveFullRamMetaPath);
    std::remove(kActiveFullRamMetaBak);
    std::remove(kActiveFullRamMetaTmp);
}

void DaemonBridge::initialize() {
    if (m_initialized) return;
    m_initialized = true;
#ifdef CHRYSALIS_QLAUNCH
    // Pop startup InData #1: LibAppletArgs (args.LaVersion carries MenuStartMode!)
    {
        AppletStorage st{};
        if (R_SUCCEEDED(appletPopInData(&st))) {
            s64 sz = 0;
            appletStorageGetSize(&st, &sz);
            if (sz >= static_cast<s64>(sizeof(LibAppletArgs))) {
                LibAppletArgs args{};
                if (R_SUCCEEDED(appletStorageRead(&st, 0, &args, sizeof(args)))) {
                    m_startMode = static_cast<switchu::smi::MenuStartMode>(args.LaVersion);
                }
            } else if (sz >= static_cast<s64>(sizeof(uint32_t))) {
                uint32_t mode = 0;
                if (R_SUCCEEDED(appletStorageRead(&st, 0, &mode, sizeof(mode)))) {
                    m_startMode = static_cast<switchu::smi::MenuStartMode>(mode);
                }
            }
            appletStorageClose(&st);
        }
    }
    // Pop startup InData #2: SystemStatus (56 bytes)
    {
        AppletStorage st{};
        if (R_SUCCEEDED(appletPopInData(&st))) {
            s64 sz = 0;
            appletStorageGetSize(&st, &sz);
            if (sz >= static_cast<s64>(sizeof(switchu::smi::SystemStatus))) {
                switchu::smi::SystemStatus status{};
                if (R_SUCCEEDED(appletStorageRead(&st, 0, &status, sizeof(status)))) {
                    m_suspendedAppId      = status.app_running ? status.suspended_app_id : 0;
                    m_suspendedIsHomebrew = status.app_running && (status.suspended_is_homebrew != 0);
                    m_lockWake            = (status.lock_wake != 0) ||
                                            (m_startMode == switchu::smi::MenuStartMode::LockScreen);
                    m_parentalLock        = (status.parental_lock != 0);
                    m_lastFailure         = status.last_failure;
                    if (m_suspendedIsHomebrew) {
                        loadActiveFullRamMeta();
                    } else if (m_suspendedAppId == 0) {
                        clearFullRamLaunch();
                    }
                }
            }
            appletStorageClose(&st);
        }
    }
    // Pop startup InData #3: MenuTimeSeed (16 bytes)
    {
        AppletStorage st{};
        if (R_SUCCEEDED(appletPopInData(&st))) {
            s64 sz = 0;
            appletStorageGetSize(&st, &sz);
            if (sz >= static_cast<s64>(sizeof(switchu::smi::MenuTimeSeed))) {
                appletStorageRead(&st, 0, &m_timeSeed, sizeof(m_timeSeed));
            }
            appletStorageClose(&st);
        }
    }
#endif
}

bool DaemonBridge::sendRawCommand(uint32_t msgId, const void* payload, size_t payloadSize) {
    return sendRawCommandStatic(msgId, payload, payloadSize);
}

bool DaemonBridge::sendPosixNetworkTimeStatic(uint64_t posixUtc) {
    switchu::smi::PosixTimeArgs args{posixUtc};
    return sendRawCommandStatic(static_cast<uint32_t>(switchu::smi::SystemMessage::SetPosixNetworkTime),
                                &args, sizeof(args));
}

void DaemonBridge::notifyMenuReady() {
    if (m_readySent) return;
    m_readySent = true;
    sendRawCommand(static_cast<uint32_t>(switchu::smi::SystemMessage::MenuReady));
}

void DaemonBridge::notifyMenuClosing() {
    sendRawCommand(static_cast<uint32_t>(switchu::smi::SystemMessage::MenuClosing));
}

void DaemonBridge::setLockScreenConfig(bool enabled, uint8_t powerButtonMode) {
    switchu::smi::LockScreenArgs args{};
    args.enabled = enabled ? 1 : 0;
    args.power_button = powerButtonMode;
    sendRawCommand(static_cast<uint32_t>(switchu::smi::SystemMessage::SetLockScreen),
                   &args, sizeof(args));
}

std::vector<switchu::smi::DaemonNotification> DaemonBridge::pollNotifications() {
    std::vector<switchu::smi::DaemonNotification> out;
#ifdef CHRYSALIS_QLAUNCH
    for (int i = 0; i < 16; ++i) {
        AppletStorage st{};
        if (R_FAILED(appletPopInteractiveInData(&st))) break;
        s64 sz = 0;
        appletStorageGetSize(&st, &sz);
        if (sz >= static_cast<s64>(sizeof(switchu::smi::DaemonNotification))) {
            switchu::smi::DaemonNotification notif{};
            if (R_SUCCEEDED(appletStorageRead(&st, 0, &notif, sizeof(notif)))) {
                if (notif.magic == switchu::smi::kNotifyMagic) {
                    if (notif.msg == switchu::smi::MenuMessage::ApplicationSuspended) {
                        m_suspendedAppId = notif.app_id;
                    } else if (notif.msg == switchu::smi::MenuMessage::ApplicationExited) {
                        if (m_suspendedAppId == notif.app_id || notif.app_id == 0) {
                            m_suspendedAppId = 0;
                            m_suspendedIsHomebrew = false;
                            m_suspendedHbKey.clear();
                            m_suspendedHbTitle.clear();
                        }
                    }
                    out.push_back(notif);
                } else if (notif.magic == switchu::smi::kCommandMagic) {
                    switchu::smi::CommandHeader hdr{};
                    std::memcpy(&hdr, &notif, sizeof(hdr));
                    if (R_FAILED(static_cast<Result>(hdr.message))) {
                        m_lastFailure.request_id = hdr.request_id;
                        m_lastFailure.title_id = 0;
                        m_lastFailure.command = 0;
                        m_lastFailure.result = hdr.message;
                    }
                }
            }
        } else if (sz >= static_cast<s64>(sizeof(switchu::smi::CommandHeader))) {
            switchu::smi::CommandHeader hdr{};
            if (R_SUCCEEDED(appletStorageRead(&st, 0, &hdr, sizeof(hdr))) &&
                hdr.magic == switchu::smi::kCommandMagic &&
                R_FAILED(static_cast<Result>(hdr.message))) {
                m_lastFailure.request_id = hdr.request_id;
                m_lastFailure.title_id = 0;
                m_lastFailure.command = 0;
                m_lastFailure.result = hdr.message;
            }
        }
        appletStorageClose(&st);
    }
#endif
    return out;
}

bool DaemonBridge::launchApplication(uint64_t titleId, const AccountUid& uid) {
    switchu::smi::LaunchAppArgs args{};
    args.title_id = titleId;
    std::memcpy(args.user_uid, &uid, sizeof(args.user_uid));
    return sendRawCommand(static_cast<uint32_t>(switchu::smi::SystemMessage::LaunchApplication),
                          &args, sizeof(args));
}

bool DaemonBridge::resumeApplication() {
    return sendRawCommand(static_cast<uint32_t>(switchu::smi::SystemMessage::ResumeApplication));
}

bool DaemonBridge::terminateApplication(bool fastClose) {
    switchu::smi::TerminateApplicationArgs args{};
    args.fast_close = fastClose ? 1 : 0;
    return sendRawCommand(static_cast<uint32_t>(switchu::smi::SystemMessage::TerminateApplication),
                          &args, sizeof(args));
}

bool DaemonBridge::launchHomebrewNro(const std::string& nroPath) {
    switchu::smi::LaunchHomebrewArgs args{};
    std::snprintf(args.path, sizeof(args.path), "%s", nroPath.c_str());
    return sendRawCommand(static_cast<uint32_t>(switchu::smi::SystemMessage::LaunchHomebrewNro),
                          &args, sizeof(args));
}

bool DaemonBridge::launchHomebrewFullRam(const std::string& nroPath) {
    const std::string target = nroPath.empty() ? "sdmc:/hbmenu.nro" : nroPath;
    return launchHomebrewWithArgs(target, "\"" + target + "\"", true);
}

bool DaemonBridge::launchHomebrewWithArgs(const std::string& nroPath, const std::string& argv, bool fullRam, bool use39Bit) {
    LaunchHomebrewWithArgsPayload p{};
    std::snprintf(p.path, sizeof(p.path), "%s", nroPath.c_str());
    std::snprintf(p.argv, sizeof(p.argv), "%s", argv.c_str());
    p.full_ram = fullRam ? (use39Bit ? 2 : 1) : 0;
    return sendRawCommand(kChrysalisCmdLaunchHomebrewWithArgs, &p, sizeof(p));
}

bool DaemonBridge::launchNetConnect() {
    return sendRawCommand(static_cast<uint32_t>(switchu::smi::SystemMessage::LaunchNetConnect));
}

bool DaemonBridge::launchControllers() {
    return sendRawCommand(static_cast<uint32_t>(switchu::smi::SystemMessage::LaunchControllers));
}

bool DaemonBridge::launchControllerRemapping() {
    return sendRawCommand(static_cast<uint32_t>(switchu::smi::SystemMessage::LaunchControllerRemapping));
}

bool DaemonBridge::launchNativeAlbum() {
    return sendRawCommand(static_cast<uint32_t>(switchu::smi::SystemMessage::LaunchNativeAlbum));
}

bool DaemonBridge::launchMiiEditor() {
    return sendRawCommand(static_cast<uint32_t>(switchu::smi::SystemMessage::LaunchMiiEditor));
}

bool DaemonBridge::launchUserPage(const AccountUid& uid) {
    switchu::smi::UserArgs args{};
    std::memcpy(args.user_uid, &uid, sizeof(args.user_uid));
    return sendRawCommand(static_cast<uint32_t>(switchu::smi::SystemMessage::LaunchUserPage),
                          &args, sizeof(args));
}

bool DaemonBridge::launchUserCreator() {
    return sendRawCommand(static_cast<uint32_t>(switchu::smi::SystemMessage::LaunchUserCreator));
}

bool DaemonBridge::launchShop(const AccountUid& uid) {
#ifdef CHRYSALIS_QLAUNCH
    switchu::smi::UserArgs args{};
    std::memcpy(args.user_uid, &uid, sizeof(args.user_uid));
    return sendRawCommand(kChrysalisCmdLaunchShop, &args, sizeof(args));
#else
    const AppletType at = appletGetAppletType();
    if (at != AppletType_Application && at != AppletType_SystemApplication) return false;
    WebCommonConfig cfg{};
    Result rc = webPageCreate(&cfg, "https://bugyo.hac.lp1.eshop.nintendo.net/ashigaru/");
    if (R_FAILED(rc)) return false;
    if (accountUidIsValid(&uid)) webConfigSetUid(&cfg, uid);
    WebArgHeader hdr{};
    std::memcpy(&hdr, cfg.arg.data, sizeof(hdr));
    hdr.shimKind = WebShimKind_Shop;
    std::memcpy(cfg.arg.data, &hdr, sizeof(hdr));
    cfg.appletid = AppletId_LibraryAppletShop;
    return R_SUCCEEDED(webConfigShow(&cfg, nullptr));
#endif
}

bool DaemonBridge::launchWebBrowser(const std::string& url) {
    const std::string target = url.empty() ? "https://www.google.com" : url;
#ifdef CHRYSALIS_QLAUNCH
    LaunchWebBrowserPayload p{};
    std::snprintf(p.url, sizeof(p.url), "%s", target.c_str());
    return sendRawCommand(kChrysalisCmdLaunchWebBrowser, &p, sizeof(p));
#else
    WebWifiConfig cfg{};
    webWifiCreate(&cfg, nullptr, target.c_str(), Uuid{}, 0);
    WebWifiReturnValue out{};
    return R_SUCCEEDED(webWifiShow(&cfg, &out));
#endif
}

bool DaemonBridge::setBrightness(float b) {
    switchu::smi::BrightnessArgs args{};
    args.brightness = b;
    return sendRawCommand(static_cast<uint32_t>(switchu::smi::SystemMessage::SetBrightness),
                          &args, sizeof(args));
}

bool DaemonBridge::setBluetoothAudioDiscovering(bool enable) {
    return sendRawCommand(static_cast<uint32_t>(
        enable ? switchu::smi::SystemMessage::StartAudioDiscovery
               : switchu::smi::SystemMessage::StopAudioDiscovery));
}

bool DaemonBridge::setBluetoothGamepadPairing(bool enable) {
    return sendRawCommand(enable ? kChrysalisCmdStartGamepadPairing
                                 : kChrysalisCmdStopGamepadPairing);
}

bool DaemonBridge::setManualDateTime(uint32_t year, uint32_t month, uint32_t day,
                                     uint32_t hour, uint32_t minute) {
    switchu::smi::ManualDateTimeArgs args{year, month, day, hour, minute};
    return sendRawCommand(static_cast<uint32_t>(switchu::smi::SystemMessage::SetManualDateTime),
                          &args, sizeof(args));
}

bool DaemonBridge::setPosixNetworkTime(uint64_t posixUtc) {
    switchu::smi::PosixTimeArgs args{posixUtc};
    return sendRawCommand(static_cast<uint32_t>(switchu::smi::SystemMessage::SetPosixNetworkTime),
                          &args, sizeof(args));
}

bool DaemonBridge::enterSleep() {
    return sendRawCommand(static_cast<uint32_t>(switchu::smi::SystemMessage::EnterSleep));
}

bool DaemonBridge::shutdownConsole() {
    return sendRawCommand(static_cast<uint32_t>(switchu::smi::SystemMessage::Shutdown));
}

bool DaemonBridge::rebootConsole() {
    return sendRawCommand(static_cast<uint32_t>(switchu::smi::SystemMessage::Reboot));
}

bool DaemonBridge::rebootToHekate() {
    return sendRawCommand(kChrysalisCmdRebootToHekate);
}

} // namespace chrysalis
