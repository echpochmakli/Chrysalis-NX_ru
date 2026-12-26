#pragma once
#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace cocoon {

enum class VisualMode : int {
    Light = 0,
    Dark = 1,
    FrostedGlass = 2,
};

enum class HomeLayoutMode : int {
    HeroShelf = 0,   // Default: Cocoon Hero + Logo + Pills top, Glass Shelf + Dock bottom
    FullGrid = 1,    // 1-button toggle: Cocoon full-screen Squircle Grid + Dock
};

enum class SortMode : int {
    LastPlayed = 0,
    Alphabetical = 1,
    MostPlayed = 2,
    FavoritesFirst = 3,
    Custom = 4,
};

enum class BrowserChoice : int {
    Auto = 0,
    ChromiumNX = 1,
    BrowseNX = 2,
    NetSurf = 3,
    Brewser = 4,
    BuiltinApplet = 5,
};

struct CustomFolder {
    std::string name;
    std::vector<std::string> keys;
};

struct HeroCrop {
    float panX = 0.0f;  // -0.4 .. +0.4
    float panY = 0.0f;  // -0.4 .. +0.4
    float zoom = 1.0f;  // 1.0 .. 1.8
    float dim  = 0.0f;  // 0.0 .. 0.6 extra overlay dim/softness
};

struct Config {
    VisualMode visualMode = VisualMode::Light;
    HomeLayoutMode layoutMode = HomeLayoutMode::HeroShelf;
    SortMode sortMode = SortMode::LastPlayed;
    BrowserChoice preferredBrowser = BrowserChoice::Auto;
    int shelfRows = 1;            // 1 or 2 rows in HeroShelf mode
    bool use24HourClock = false;  // false = 12:00 PM (Cocoon default)
    bool showHomebrewFolder = true;
    bool showPortsRetroOnHome = false; // Toggle whether Ports, Retro forwarders, & Tico ROMs appear on Home/Hero shelf
    bool autoFetchSgdb = false;   // Off by default: use local SwitchU/Tico/Cocoon caches + bulk Fetch All in [R] menu!
    bool autoCheckUpdates = true; // Check GitHub Releases automatically in the background on startup
    bool autoDayNightTheme = false; // Automatically switch Light (07:00-19:00) / Dark (19:00-07:00)
    bool lockScreenEnabled = true;  // Show Cocoon wake Lock Screen on resume from sleep
    bool showSocTempPill = false;   // Optional SoC temp & GPU MHz pill in top bar
    bool heroHighQuality = true;    // 1280px vs 960px Hero decode cap
    bool giftWrapNewInstalls = true; // 3DS-style gift wrap for newly installed titles
    bool enableSfx = true;
    bool enableBgm = true;
    float sfxVolume = 0.78f;
    float bgmVolume = 0.45f;

    std::string activeThemePack;  // folder name under sdmc:/switch/ChrysalisNX/themes/
    std::string sgdbApiKey;
    std::string raUsername;
    std::string raApiKey;
    std::string defaultUserUidHex; // Optional locked AccountUid (32-char hex); empty = ask when >1 user

    // Discord integration settings (all optional / opt-in; user-token RPC is off by default)
    bool discordRpcEnabled = false;
    std::string discordCompanionUrl;  // e.g. "http://192.168.1.50:51966" (PC Companion for official Discord RPC + Social)
    std::string discordWebhookUrl;    // Optional Discord channel webhook for 1-tap "Now Playing" share
    std::string discordBotToken;      // Optional official Discord Bot token (for private server feed)
    std::string discordChannelId;     // Optional channel ID for official Discord Bot feed

    std::vector<uint64_t> favoriteTitleIds;
    std::vector<std::string> hiddenKeys;
    std::unordered_map<std::string, std::string> customNames;
    std::vector<CustomFolder> customFolders;
    std::vector<std::string> customOrder;                                         // Manual icon order on Home (folders + games)
    std::unordered_map<std::string, std::vector<std::string>> customFolderOrders; // Manual icon order inside built-in folders
    std::unordered_map<std::string, HeroCrop> heroCrops;
    std::vector<std::string> seenGiftKeys;

    // O(1) lookup mirrors (rebuilt on load/mutators so render loops never do O(N^2) scans!)
    std::unordered_set<uint64_t> favoriteSet;
    std::unordered_set<std::string> hiddenSet;
    std::unordered_set<std::string> seenGiftSet;

    static constexpr const char* kBaseDir      = "sdmc:/switch/ChrysalisNX";
    static constexpr const char* kLegacyBase   = "sdmc:/switch/CocoonNX";
    static constexpr const char* kConfigPath   = "sdmc:/switch/ChrysalisNX/config.json";
    static constexpr const char* kOverridePath = "sdmc:/switch/ChrysalisNX/config.override.json";
    static constexpr const char* kThemesDir    = "sdmc:/switch/ChrysalisNX/themes";
    static constexpr const char* kMusicDir     = "sdmc:/switch/ChrysalisNX/music";
    static constexpr const char* kSoundsDir    = "sdmc:/switch/ChrysalisNX/sounds";
    static constexpr const char* kSgdbCacheDir = "sdmc:/switch/ChrysalisNX/cache/sgdb";
    static constexpr const char* kRaCacheDir   = "sdmc:/switch/ChrysalisNX/cache/ra";

    mutable uint64_t m_diskSize = 0;
    mutable uint64_t m_diskHash = 0;

    void load();
    void save() const;
    bool reloadIfChangedOnDisk();
    void rebuildLookupSets();
    bool isFavorite(uint64_t tid) const;
    void toggleFavorite(uint64_t tid);
    bool isHidden(const std::string& key) const;
    void toggleHidden(const std::string& key);
    bool isGiftSeen(const std::string& key) const;
    void markGiftSeen(const std::string& key);
};

} // namespace cocoon
