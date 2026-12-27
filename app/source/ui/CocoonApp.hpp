#pragma once
#include "core/CocoonTheme.hpp"
#include "core/Config.hpp"
#include "services/AlbumManager.hpp"
#include "services/AudioService.hpp"
#include "services/DaemonBridge.hpp"
#include "services/LibraryManager.hpp"
#include "services/MtpService.hpp"
#include "services/RetroAchievementsClient.hpp"
#include "services/SocialClient.hpp"
#include "services/SteamGridDbClient.hpp"
#include "services/SystemInfo.hpp"
#include "services/UpdaterService.hpp"
#include "services/VideoPlayer.hpp"
#include "services/YtMusicService.hpp"
#include "social/DiscordService.hpp"
#include "ui/CocoonDraw.hpp"
#include <nxui/Activity.hpp>
#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace cocoon {

enum class ActiveScreen {
    Home,
    GameDetails,
    Picnic,
};

enum class DetailsTab : int {
    Info = 0,
    Achievements = 1,
    ActivityLog = 2,
    Manage = 3,
};

struct SystemSettingsCache {
    std::string firmware = "Unknown";
    std::string modelName = "Nintendo Switch";
    std::string nickname = "Nintendo Switch";
    std::string serialPrefix = "";
    bool docked = false;

    // Controllers & Sensors
    std::string controllerSummary = "Handheld";
    int joyLeftBatt = -1;
    int joyRightBatt = -1;
    int singleBatt = -1;
    bool joyLeftChg = false;
    bool joyRightChg = false;
    bool singleChg = false;
    bool usbFullKey = false;
    float vibMasterVol = 1.0f;
    bool nfcEnabled = true;
    int touchScreenMode = 1; // 0 = Stylus, 1 = Standard

    // Internet & Bluetooth
    bool wifiEnabled = true;
    bool btEnabled = true;
    std::string ipAddress = "Not Connected";

    // Display & Audio
    bool autoBrightness = false;
    bool burnInReduction = false;
    int tvResolution = 0;     // 0=Auto, 1=1080p, 2=720p, 3=480p
    int rgbRange = 0;         // 0=Auto, 1=Full, 2=Limited
    int tvUnderscan = 0;      // 0..20 (100%..80% screen size)
    bool tvMatchPower = true;
    int audioOutputMode = 1;  // 0=Mono, 1=Stereo, 2=Surround
    bool speakerAutoMute = true;
    bool systemDarkTheme = false; // Horizon OS Basic Black vs Basic White

    // Bluetooth Audio discovery state
    bool btAudioDiscovering = false;
    std::string pingTestResult;
    std::string sdBenchResult;

    // Sleep Mode
    int handheldSleepPlan = 2; // 0=1m, 1=3m, 2=5m, 3=10m, 4=30m, 5=Never
    int consoleSleepPlan = 0;  // 0=1h, 1=2h, 2=3h, 3=6h, 4=12h, 5=Never
    bool preventMediaSleep = true;
    bool wakeOnAcChange = true;

    // Data & Storage
    uint64_t sdTotalBytes = 0;
    uint64_t sdFreeBytes = 0;
    uint64_t nandTotalBytes = 0;
    uint64_t nandFreeBytes = 0;
    int primaryAlbumStorage = 1; // 0=NAND, 1=microSD
    uint64_t sgdbCacheBytes = 0;
    bool sgdbCacheScanning = false;
    bool hasExefsNsp = false;
};

class CocoonApp : public nxui::Activity {
public:
    bool onCreate() override;
    void onDestroy() override;
    void onUpdate(float dt) override;
    void onRender(nxui::Renderer& ren) override;
    nxui::Widget* focusRoot() override { return nullptr; }
    bool wantsActiveFrameRate() const override {
        return (m_picnicVideoOpen && m_videoPlayer.isOpen() && !m_videoPlayer.isPaused()) ||
               m_updater.isBusy();
    }

private:
    struct NavDirs {
        bool left = false, right = false, up = false, down = false;
    };
    NavDirs pollNavDirs(float dt);

    void handleHomeInput(const NavDirs& nav, float dt);
    void handleDetailsInput(const NavDirs& nav, float dt);
    void handlePicnicInput(const NavDirs& nav, float dt);
    void handleSettingsInput(const NavDirs& nav, float dt);
    void handleSocialInput(const NavDirs& nav, float dt);
    void handleMusicInput(const NavDirs& nav, float dt);
    void handleKeyboardInput(const NavDirs& nav, float dt);
    void handleControllerTesterInput(float dt);
    void handleDetailsManageInput(const NavDirs& nav, const LibraryEntry* sel);
    void handleConfirmInput(const NavDirs& nav, float dt);
    void handleLockScreenInput(float dt);
    void handlePowerMenuInput(const NavDirs& nav);
    void handleAccountPickerInput(const NavDirs& nav);
    void handleArtPickerInput(const NavDirs& nav);
    void handleHeroCropInput(const NavDirs& nav, float dt);
    void handleFolderPickerInput(const NavDirs& nav);
    void handlePicnicVideoInput(float dt);

    void openSettings(int tab = 0);
    void refreshSystemSettingsCache();
    void startAsyncCacheSizeScan();
    void startAsyncPingTest();
    void startAsyncSdBench();
    void startAsyncClockSync();
    void prepareSafePowerAction();
    void prepareForSleep();
    bool syncExternalConfigAfterMtp(bool restartServices);
    void triggerChrysalisUpdateAction(bool forceReinstall = false);
    bool isEntrySuspended(const LibraryEntry& e) const;
    std::string suspendedDisplayName() const;
    void rebootToHekateStandalone();
    void closePicnicVideo();
    void openControllerTester();
    void triggerTestRumble(int side);
    void openConfirmModal(const std::string& title, const std::string& body,
                          const std::string& yesLabel, bool destructive,
                          std::function<void()> onConfirm);
    void openPowerMenu();
    void openAccountPickerForLaunch(const LibraryEntry& entry);
    void openAccountPickerForSwitch();
    void openArtPickerModal(const std::string& key, uint64_t titleId, const std::string& title, bool isLogo);
    void openHeroCropEditor(const std::string& key, const std::string& title);
    void openFolderPickerForEntry(const std::string& key, const std::string& title);

    // Unified safe launch helper (fixes C4: never kills Discord/MTP before launch succeeds, supports QLaunch + Multi-User!)
    void launchSelectedEntry(const LibraryEntry& entry, const AccountUid* forcedUid = nullptr);
    void processDaemonNotifications();
    void enterSleepState();
    void wakeFromSleepState();
    void refreshSocialCaches();
    void refreshDetailsRaCache(const LibraryEntry* sel);
    void updateAutoDayNightTheme();

    void openSocialDrawer(bool jumpToAlert = false);
    void openMusicOverlay();
    void openDiscordChat(Snowflake channelId, const std::string& title,
                         const std::string& avatarUrl, const std::string& subtitle);
    void openKeyboard(const std::string& prompt,
                      std::function<void(const std::string&)> onSubmit = nullptr,
                      bool allowEmpty = false);
    const LibraryEntry* findLibraryEntryMatchingActivity(const std::string& activity) const;

    void rebuildVisibleList(bool preserveSelection = true, const std::string& explicitPrevKey = "");
    void activateDockItem(int idx);
    void openDetailsForSelected(DetailsTab tab, bool globalRa = false);
    void openPicnic(int startIndex = -1, bool fullscreen = false);
    void cycleVisualMode();
    void cycleThemePack(int delta);
    void cycleSortMode();
    bool beginMoveSelectedIcon();
    void moveSelectedIconTo(int targetIdx);
    void syncActiveCustomOrderFromVisible();
    void commitMoveIcon();
    void cancelMoveIcon(bool silent = false);
    void showToast(const std::string& msg, float duration = 2.6f);

    // Rendering per screen
    void renderHeroShelfHome(nxui::Renderer& ren);
    void renderFullGridHome(nxui::Renderer& ren);
    void renderGameDetails(nxui::Renderer& ren);
    void renderDetailsInfoTab(nxui::Renderer& ren, const nxui::Rect& card, const LibraryEntry& ent);
    void renderDetailsAchievementsTab(nxui::Renderer& ren, const nxui::Rect& card, const LibraryEntry& ent);
    void renderDetailsActivityTab(nxui::Renderer& ren, const nxui::Rect& card, const LibraryEntry& ent);
    void renderDetailsManageTab(nxui::Renderer& ren, const nxui::Rect& card, const LibraryEntry& ent);
    void renderPicnic(nxui::Renderer& ren);
    void renderPicnicVideoOverlay(nxui::Renderer& ren);
    void renderSocialDrawer(nxui::Renderer& ren);
    void renderDiscordChatPane(nxui::Renderer& ren, float slide);
    void renderMusicOverlay(nxui::Renderer& ren);
    void renderKeyboardOverlay(nxui::Renderer& ren);
    void renderDiscordAlertBanner(nxui::Renderer& ren);
    void renderSettingsDrawer(nxui::Renderer& ren);
    void renderControllerTester(nxui::Renderer& ren);
    void renderConfirmModal(nxui::Renderer& ren);
    void renderLockScreen(nxui::Renderer& ren);
    void renderPowerMenuModal(nxui::Renderer& ren);
    void renderAccountPickerModal(nxui::Renderer& ren);
    void renderArtPickerModal(nxui::Renderer& ren);
    void renderHeroCropModal(nxui::Renderer& ren);
    void renderFolderPickerModal(nxui::Renderer& ren);
    void renderFloatingStatusPills(nxui::Renderer& ren);
    void renderMoveBanner(nxui::Renderer& ren, int glassTarget);
    void renderMoveDockHints(nxui::Renderer& ren);
    void renderToast(nxui::Renderer& ren);

    void drawHeroLayer(nxui::Renderer& ren, const nxui::Rect& area, const LibraryEntry* ent, float radius);
    const LibraryEntry* selectedEntry() const;

    // Subsystems
    Config                  m_cfg;
    CocoonTheme             m_theme;
    CocoonFonts             m_fonts;
    DaemonBridge            m_daemon;
    SystemInfo              m_sys;
    AudioService            m_audio;
    LibraryManager          m_lib;
    MtpService              m_mtp;
    SteamGridDbClient       m_sgdb;
    RetroAchievementsClient m_ra;
    SocialClient            m_social;
    DiscordService          m_discord;
    YtMusicService          m_ytMusic;
    AlbumManager            m_album;
    UpdaterService          m_updater;
    uint64_t                m_lastUpdateRev = 0;
    bool                    m_updateAvailNotified = false;
    bool                    m_updateRebootPrompted = false;
    VideoPlayer             m_videoPlayer;
    std::unique_ptr<nxui::Texture> m_videoTex[3];
    int                     m_videoTexAt = -1;
    std::vector<uint8_t>    m_videoFrameBuf;
    bool                    m_picnicVideoOpen = false;
    bool                    m_videoPausedYtMusic = false;
    std::string             m_picnicVideoTitle;

    // Async utility worker (cache size scan, ping test, SD benchmark, HTTPS clock sync)
    std::thread             m_utilThread;
    std::atomic<bool>       m_utilBusy{false};
    std::atomic<bool>       m_utilStop{false};
    std::mutex              m_utilMutex;
    std::string             m_pendingUtilToast;
    uint64_t                m_pendingCacheBytes = 0;
    bool                    m_pendingCacheReady = false;
    std::string             m_pendingPingResult;
    std::string             m_pendingSdBenchResult;

    // Navigation & screen state
    ActiveScreen            m_screen = ActiveScreen::Home;
    std::string             m_activeFolder; // "" = Home, else "fav", "switch", "retro", "hb", "tico:<sys>", "custom:<idx>", "hidden"
    std::string             m_searchQuery;  // Instant Search filter ([L3])
    std::vector<LibraryEntry*> m_visible;
    int                     m_selectedIndex = 0;
    bool                    m_dockFocused = false;
    int                     m_dockIndex = 0;
    float                   m_scrollX = 0.f;
    float                   m_targetScrollX = 0.f;
    float                   m_gridScrollY = 0.f;
    float                   m_targetGridScrollY = 0.f;
    bool                    m_safeModeRecovery = false;
    bool                    m_sleeping = false;
    bool                    m_ytPausedForSleep = false;
    bool                    m_lockScreenOpen = false;
    int                     m_lockUnlockTaps = 0;
    float                   m_lockTapTimer = 0.f;
    int                     m_lastAutoThemeHour = -1;
    bool                    m_menuReadySent = false;
    bool                    m_audioStartTriggered = false;

    // Quick Power Menu modal (Sleep / Restart / Reboot to Hekate / Power Off)
    bool                    m_powerMenuOpen = false;
    int                     m_powerMenuCursor = 0;
    nxui::Rect              m_powerMenuRects[4]{};

    // Multi-User Account Picker modal (Launch prompt OR quick main-profile switch)
    bool                    m_accPickerOpen = false;
    int                     m_accPickerCursor = 0;
    std::shared_ptr<LibraryEntry> m_accPickerEntry;
    nxui::Rect              m_accPickerRects[8]{};
    nxui::Rect              m_socialSwitchUserRect{};

    // Interactive SteamGridDB Artwork Picker modal
    bool                    m_artPickerOpen = false;
    bool                    m_artPickerIsLogo = false;
    int                     m_artPickerCursor = 0;
    std::string             m_artPickerKey;
    uint64_t                m_artPickerTitleId = 0;
    std::string             m_artPickerTitle;
    nxui::Rect              m_artPickerRects[12]{};

    // Hero Crop / Pan / Zoom / Dim live editor
    bool                    m_heroCropOpen = false;
    std::string             m_heroCropKey;
    std::string             m_heroCropTitle;
    HeroCrop                m_heroCropDraft;

    // Custom Folder assignment picker modal
    bool                    m_folderPickerOpen = false;
    int                     m_folderPickerCursor = 0;
    int                     m_folderPickerScroll = 0;
    std::string             m_folderPickerKey;
    std::string             m_folderPickerTitle;
    nxui::Rect              m_folderPickerRects[10]{};

    // Hero artwork focus key tracker (crossfade + GPU slots owned safely by m_sgdb!)
    std::string             m_lastArtKey;

    // Per-selection cached pill stats & Discord top-bar stats (ZERO 60 FPS hash/vector scans!)
    std::string             m_cachedPillKey;
    float                   m_pillRefreshTimer = 0.f;
    int                     m_cachedRaPoints = 0;
    bool                    m_cachedSelRaMatched = false;
    int                     m_cachedSelRaUnlocked = 0;
    int                     m_cachedSelRaTotal = 0;
    uint64_t                m_cachedSelPlaySec = 0;
    uint32_t                m_cachedSelLaunches = 0;
    uint64_t                m_cachedStatsRev = ~0ULL;
    uint64_t                m_cachedPillRaRev = ~0ULL;

    uint64_t                m_cachedDcStoreVer = ~0ULL;
    bool                    m_cachedDcOnline = false;
    int                     m_cachedDcFriends = 0;
    int                     m_cachedDcUnread = 0;
    std::string             m_cachedDcAvatarUrl;
    bool                    m_albumScanStarted = false;

    // 3-Tab Game Details state
    DetailsTab              m_detailsTab = DetailsTab::Info;
    int                     m_infoShotIdx = 0;
    int                     m_achFocusIdx = 0;
    int                     m_achScrollRow = 0;
    bool                    m_detailsGlobalActivity = false;
    bool                    m_detailsGlobalRa = false;
    int                     m_globalRaGameIdx = 0;
    float                   m_detailsFade = 0.f;

    // Picnic gallery state
    int                     m_picnicIndex = 0;
    bool                    m_picnicFullscreen = false;
    bool                    m_picnicReturnToDetails = false;

    // Full-screen 7-Tab Switch System Settings ([R] / Dock Settings)
    bool                    m_settingsOpen = false;
    int                     m_settingsTab = 0; // 0..6
    bool                    m_settingsFocusContent = true;
    int                     m_settingsCursor = 0;
    int                     m_settingsScroll = 0;
    float                   m_settingsSlide = 0.f;
    SystemSettingsCache     m_sysSet;
    nxui::Rect              m_settingsTabRects[7]{};
    std::vector<nxui::Rect> m_settingsRowRects;

    // Built-in Live Controller, Stick & HD Rumble Tester Modal
    bool                    m_ctrlTestOpen = false;
    float                   m_ctrlRumbleTimer = 0.f;
    float                   m_ctrlExitHoldSec = 0.f;
    nxui::Rect              m_ctrlTestExitRect;
    nxui::Rect              m_ctrlTestRumbleLRect;
    nxui::Rect              m_ctrlTestRumbleRRect;

    // Switch-style Manage Software tab state (4th tab on Game Details!)
    int                     m_gameManageCursor = 0;
    int                     m_gameManageScroll = 0;
    SoftwareStorageInfo     m_cachedSoftInfo;
    std::string             m_cachedSoftInfoKey;
    nxui::Rect              m_gameManageRowRects[12]{};

    // Cached Details RA progress (H9: zero per-frame vector deep-copies!)
    std::string             m_cachedDetailsRaKey;
    uint64_t                m_cachedDetailsRaRev = ~0ULL;
    uint64_t                m_cachedGlobalRaRev = ~0ULL;
    bool                    m_cachedDetailsRaMatched = false;
    RaGameProgress          m_cachedDetailsRaProg;
    int                     m_cachedGlobalRaIdx = -1;
    RaGameProgress          m_cachedGlobalRaProg;
    int                     m_cachedGlobalRaCount = 0;

    // Cached Discord UI lists + QR matrix (H9: zero 7,200 IPCs/sec or 60 FPS QR encode!)
    uint64_t                m_cachedSocialUiVer = ~0ULL;
    Snowflake               m_cachedSocialGuildId = 0;
    Snowflake               m_cachedChatLinesChan = 0;
    std::vector<DiscordService::Dm>         m_cachedSocialFriends;
    std::vector<const LibraryEntry*>        m_cachedFriendPlayingEnt;
    std::vector<DiscordService::Server>     m_cachedSocialServers;
    std::vector<DiscordService::ChannelRow> m_cachedSocialChannels;
    std::vector<DiscordService::Line>       m_cachedChatLines;
    int                                     m_chatMaxScrollLines = 0;
    std::string                             m_cachedQrUrl;
    int                                     m_cachedQrSize = 0;
    std::vector<uint8_t>                    m_cachedQrModules;
    int                                     m_socialAccCursor = 0;
    std::deque<DiscordService::Alert>       m_alertHistory;

    // Reusable 2-Step Confirmation Modal (Delete Software, Delete Save, Restart, Power Off)
    bool                    m_confirmOpen = false;
    std::string             m_confirmTitle;
    std::string             m_confirmBody;
    std::string             m_confirmBtnLabel;
    bool                    m_confirmDestructive = true;
    bool                    m_confirmFocusYes = false;
    std::function<void()>   m_confirmAction;
    nxui::Rect              m_confirmCancelRect;
    nxui::Rect              m_confirmYesRect;

    bool                    m_socialOpen = false;
    int                     m_socialTab = 0; // 0 = Discord Friends/DMs, 1 = Servers, 2 = RA Friends
    int                     m_socialCursor = 0;
    float                   m_socialSlide = 0.f;
    bool                    m_socialQrModal = false;
    Snowflake               m_selectedGuildId = 0;
    std::string             m_selectedGuildName;

    // Right-side floating Cocoon Discord Chat Card state
    bool                    m_chatOpen = false;
    int                     m_socialFocus = 0; // 0 = left list, 1 = right chat card
    float                   m_chatSlide = 0.f;
    Snowflake               m_activeChannelId = 0;
    std::string             m_activeChatTitle;
    std::string             m_activeChatAvatar;
    std::string             m_activeChatSubtitle;
    int                     m_chatScrollLines = 0; // 0 = pinned to newest bottom
    bool                    m_quickReplyOpen = false;
    int                     m_quickReplyCursor = 0;

    // Native Cocoon On-Screen Keyboard (zero Horizon swkbdShow!)
    bool                    m_kbdOpen = false;
    std::string             m_kbdPrompt;
    std::string             m_kbdText;
    std::function<void(const std::string&)> m_kbdOnSubmit;
    int                     m_kbdRow = 1;
    int                     m_kbdCol = 0;
    bool                    m_kbdShift = false;
    bool                    m_kbdSymbols = false;
    bool                    m_kbdAllowEmpty = false;

    // Cocoon YouTube Music Overlay (Switube / CardsNX InnerTube + FFmpeg streaming)
    bool                    m_musicOpen = false;
    int                     m_musicTab = 0; // 0 = Browse / Search, 1 = Up Next, 2 = Recent, 3 = Playlists, 4 = Account
    int                     m_musicCursor = 0;
    int                     m_musicOpenPlaylist = -1; // -1 = Playlists root, >= 0 = viewing saved playlist
    int                     m_musicSearchFilter = 0;  // 0 = All, 1 = Songs, 2 = Playlists
    float                   m_musicSlide = 0.f;
    bool                    m_musicFeedLoaded = false;
    bool                    m_musicAccountAutoSynced = false;
    bool                    m_musicSpeedDialFocused = false;
    int                     m_musicSpeedDialCursor = 0;
    YtMusicSnapshot         m_musicSnapCache;
    uint64_t                m_musicSnapRev = 0;

    // Cached YouTube OAuth QR matrix (encoded once per URL)
    std::string             m_cachedYtQrUrl;
    int                     m_cachedYtQrSize = 0;
    std::vector<uint8_t>    m_cachedYtQrModules;
    nxui::Rect              m_musicAccountCancelRect;
    nxui::Rect              m_musicAccountRowRects[5]{};
    nxui::Rect              m_musicSpeedDialRects[5]{};

    // Save-to-Playlist Picker modal inside YouTube Music
    bool                    m_playlistPickerOpen = false;
    int                     m_playlistPickerCursor = 0;
    switube::YtTrack        m_playlistPickerTrack;

    nxui::Rect              m_musicSearchFilterRect;
    nxui::Rect              m_musicTabRects[5]{};
    nxui::Rect              m_musicBannerBtnRect;
    nxui::Rect              m_musicBannerRightBtnRect;
    nxui::Rect              m_musicProgBarRect;
    nxui::Rect              m_musicTransportRects[3]{};
    nxui::Rect              m_musicRepBtnRect;
    nxui::Rect              m_musicShuffleBtnRect;
    nxui::Rect              m_musicSaveNowRect;
    nxui::Rect              m_musicDlBtnRect;
    nxui::Rect              m_musicStopBtnRect;

    // Live incoming Discord DM / Mention alert banner on HOME
    DiscordService::Alert   m_discordAlert;
    float                   m_discordAlertTimer = 0.f;
    nxui::Rect              m_discordAlertRect;

    // Toast notification
    std::string             m_toastMsg;
    float                   m_toastTimer = 0.f;

    // Animation clock + D-pad repeat state
    float                   m_time = 0.f;
    int                     m_heldDir = 0;
    float                   m_repeatTimer = 0.f;
    bool                    m_repeatStarted = false;

    // Interactive Icon Move / Reorder Mode (Home + Folders, Controller + Touch)
    bool                     m_movingIcon = false;
    bool                     m_moveWaitARelease = false;
    bool                     m_moveTouchDragging = false;
    bool                     m_moveTouchDragged = false;
    float                    m_moveTouchCooldown = 0.f;
    std::string              m_moveKey;
    std::string              m_moveFolderId;
    SortMode                 m_moveBackupSortMode = SortMode::LastPlayed;
    std::vector<std::string> m_moveBackupOrder;
    bool                     m_moveBackupHadFolderOrder = false;
    bool                     m_holdAActive = false;
    float                    m_holdATimer = 0.f;
    std::string              m_holdAKey;
    int                      m_touchHoldTileIdx = -1;
    float                    m_touchHoldTimer = 0.f;
    nxui::Rect               m_moveDoneRect;
    nxui::Rect               m_moveCancelRect;

    // Cached rects for touch hit-testing
    std::vector<nxui::Rect> m_tileHitRects;
    draw::DockLayout        m_dockLayout;
    draw::DockIconSet       m_dockIcons;
    nxui::Rect              m_heroMoveBtnRect;
    nxui::Rect              m_heroInfoBtnRect;
    nxui::Rect              m_heroLayoutBtnRect;
    nxui::Rect              m_detailsTabRects[5];
    nxui::Rect              m_infoShotRects[4];
};

} // namespace cocoon
