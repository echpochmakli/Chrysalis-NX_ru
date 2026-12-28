#include "core/Config.hpp"
#include "core/WorkerAffinity.hpp"
#include <switchu/sd_commit.hpp>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>

namespace fs = std::filesystem;

namespace chrysalis {

namespace {
void ensureDirsOnce() {
    static bool s_done = false;
    if (s_done) return;
    s_done = true;
    std::error_code ec;
    fs::create_directories(Config::kBaseDir, ec);
    fs::create_directories(Config::kThemesDir, ec);
    fs::create_directories(Config::kMusicDir, ec);
    fs::create_directories(Config::kSoundsDir, ec);
    fs::create_directories(Config::kSgdbCacheDir, ec);
    fs::create_directories(Config::kRaCacheDir, ec);
}

// Configuration load/save helpers for Chrysalis-NX

void computeBufferSig(const std::string& data, bool trailingNewline, uint64_t& outSize, uint64_t& outHash) {
    outSize = static_cast<uint64_t>(data.size()) + (trailingNewline ? 1ULL : 0ULL);
    outHash = 14695981039346656037ULL;
    for (unsigned char c : data) {
        outHash ^= c;
        outHash *= 1099511628211ULL;
    }
    if (trailingNewline) {
        outHash ^= static_cast<uint8_t>('\n');
        outHash *= 1099511628211ULL;
    }
}

bool computeFileSig(const char* path, uint64_t& outSize, uint64_t& outHash) {
    outSize = 0;
    outHash = 14695981039346656037ULL;
    FILE* f = std::fopen(path, "rb");
    if (!f) return false;
    uint8_t buf[4096];
    while (true) {
        size_t n = std::fread(buf, 1, sizeof(buf), f);
        if (n > 0) {
            outSize += n;
            for (size_t i = 0; i < n; ++i) {
                outHash ^= buf[i];
                outHash *= 1099511628211ULL;
            }
        }
        if (n < sizeof(buf)) break;
    }
    std::fclose(f);
    return true;
}

// Single coalescing background config writer (keeps fsdevCommitDevice("sdmc") off the UI thread!)
struct AsyncConfigWriter {
    std::mutex mu;
    std::condition_variable cv;
    std::condition_variable doneCv;
    std::thread worker;
    std::string pendingJson;
    bool hasPending = false;
    bool writing = false;
    bool stop = false;
    uint64_t lastSize = 0;
    uint64_t lastHash = 0;
    bool hasWrittenSig = false;

    static bool writeAtomicDisk(const std::string& serialized, uint64_t& outSz, uint64_t& outHash) {
        const std::string tmpPath = std::string(Config::kConfigPath) + ".tmp";
        const std::string bakPath = std::string(Config::kConfigPath) + ".bak";
        std::ofstream out(tmpPath, std::ios::trunc);
        if (!out.is_open()) return false;
        out << serialized << '\n';
        out.flush();
        const bool good = out.good();
        out.close();
        std::error_code ec;
        if (!good) {
            fs::remove(tmpPath, ec);
            return false;
        }
        if (fs::exists(Config::kConfigPath, ec)) {
            fs::remove(bakPath, ec);
            ec.clear();
            fs::rename(Config::kConfigPath, bakPath, ec);
        }
        ec.clear();
        fs::rename(tmpPath, Config::kConfigPath, ec);
        if (!ec) {
            switchu::commitSdCard("chrysalis_config");
            fs::remove(bakPath, ec);
            computeFileSig(Config::kConfigPath, outSz, outHash);
            return true;
        }
        return false;
    }

    void ensureStartedLocked() {
        if (worker.joinable()) return;
        stop = false;
        worker = std::thread([this]() {
            moveToWorkerCores();
            while (true) {
                try {
                std::string payload;
                {
                    std::unique_lock<std::mutex> lk(mu);
                    cv.wait(lk, [this]() { return stop || hasPending; });
                    if (!hasPending) {
                        if (stop) break;
                        continue;
                    }
                    payload = std::move(pendingJson);
                    pendingJson.clear();
                    hasPending = false;
                    writing = true;
                }
                uint64_t sz = 0, h = 0;
                const bool ok = writeAtomicDisk(payload, sz, h);
                {
                    std::lock_guard<std::mutex> lk(mu);
                    if (ok) {
                        lastSize = sz;
                        lastHash = h;
                        hasWrittenSig = true;
                    }
                    writing = false;
                }
                doneCv.notify_all();
                } catch (...) {
                    std::lock_guard<std::mutex> lk(mu);
                    writing = false;
                    doneCv.notify_all();
                }
            }
        });
    }

    void enqueue(std::string serialized) {
        std::lock_guard<std::mutex> lk(mu);
        ensureStartedLocked();
        pendingJson = std::move(serialized);
        hasPending = true;
        cv.notify_one();
    }

    void flush(uint64_t& outSz, uint64_t& outHash, bool& outHasSig) {
        std::unique_lock<std::mutex> lk(mu);
        doneCv.wait(lk, [this]() { return !hasPending && !writing; });
        outSz = lastSize;
        outHash = lastHash;
        outHasSig = hasWrittenSig;
    }

    void shutdown() {
        {
            std::unique_lock<std::mutex> lk(mu);
            doneCv.wait(lk, [this]() { return !hasPending && !writing; });
            stop = true;
        }
        cv.notify_all();
        if (worker.joinable()) worker.join();
    }
};

AsyncConfigWriter& cfgWriter() {
    static AsyncConfigWriter w;
    return w;
}
} // namespace

void Config::rebuildLookupSets() {
    favoriteSet.clear();
    favoriteSet.reserve(favoriteTitleIds.size());
    for (uint64_t tid : favoriteTitleIds) favoriteSet.insert(tid);

    hiddenSet.clear();
    hiddenSet.reserve(hiddenKeys.size());
    for (const auto& k : hiddenKeys) hiddenSet.insert(k);

    seenGiftSet.clear();
    seenGiftSet.reserve(seenGiftKeys.size());
    for (const auto& k : seenGiftKeys) seenGiftSet.insert(k);
}

void Config::load() {
    ensureDirsOnce();

    sgdbApiKey.clear();
    raUsername.clear();
    raApiKey.clear();
    customLockWallpaper.clear();

    auto tryParseFile = [&](const std::string& path) -> bool {
        std::ifstream in(path);
        if (!in.is_open()) return false;
        try {
            nlohmann::json j;
            in >> j;
            if (!j.is_object()) return false;

            if (j.contains("visual_mode") && j["visual_mode"].is_number_integer()) {
                int m = std::clamp(j["visual_mode"].get<int>(), 0, 2);
                visualMode = static_cast<VisualMode>(m);
            }
            if (j.contains("layout_mode") && j["layout_mode"].is_number_integer()) {
                int l = std::clamp(j["layout_mode"].get<int>(), 0, 3);
                layoutMode = static_cast<HomeLayoutMode>(l);
            }
            if (j.contains("sort_mode") && j["sort_mode"].is_number_integer()) {
                int sm = std::clamp(j["sort_mode"].get<int>(), 0, 4);
                sortMode = static_cast<SortMode>(sm);
            }
            if (j.contains("preferred_browser") && j["preferred_browser"].is_number_integer()) {
                int bc = std::clamp(j["preferred_browser"].get<int>(), 0, 5);
                preferredBrowser = static_cast<BrowserChoice>(bc);
            }
            if (j.contains("shelf_rows") && j["shelf_rows"].is_number_integer()) {
                shelfRows = std::clamp(j["shelf_rows"].get<int>(), 1, 2);
            }
            if (j.contains("clock_24h") && j["clock_24h"].is_boolean())
                use24HourClock = j["clock_24h"].get<bool>();
            if (j.contains("show_homebrew_folder") && j["show_homebrew_folder"].is_boolean())
                showHomebrewFolder = j["show_homebrew_folder"].get<bool>();
            if (j.contains("show_ports_retro_on_home") && j["show_ports_retro_on_home"].is_boolean())
                showPortsRetroOnHome = j["show_ports_retro_on_home"].get<bool>();
            const int cfgVer = j.value("config_version", 1);
            if (cfgVer >= 2 && j.contains("auto_fetch_sgdb") && j["auto_fetch_sgdb"].is_boolean())
                autoFetchSgdb = j["auto_fetch_sgdb"].get<bool>();
            else
                autoFetchSgdb = false;
            if (j.contains("auto_check_updates") && j["auto_check_updates"].is_boolean())
                autoCheckUpdates = j["auto_check_updates"].get<bool>();
            if (j.contains("auto_day_night_theme") && j["auto_day_night_theme"].is_boolean())
                autoDayNightTheme = j["auto_day_night_theme"].get<bool>();
            if (j.contains("lock_screen_enabled") && j["lock_screen_enabled"].is_boolean())
                lockScreenEnabled = j["lock_screen_enabled"].get<bool>();
            if (j.contains("show_soc_temp_pill") && j["show_soc_temp_pill"].is_boolean())
                showSocTempPill = j["show_soc_temp_pill"].get<bool>();
            if (j.contains("hero_high_quality") && j["hero_high_quality"].is_boolean())
                heroHighQuality = j["hero_high_quality"].get<bool>();
            if (j.contains("gift_wrap_new_installs") && j["gift_wrap_new_installs"].is_boolean())
                giftWrapNewInstalls = j["gift_wrap_new_installs"].get<bool>();
            if (j.contains("enable_sfx") && j["enable_sfx"].is_boolean())
                enableSfx = j["enable_sfx"].get<bool>();
            if (j.contains("enable_bgm") && j["enable_bgm"].is_boolean())
                enableBgm = j["enable_bgm"].get<bool>();
            if (j.contains("sfx_volume") && j["sfx_volume"].is_number())
                sfxVolume = std::clamp(j["sfx_volume"].get<float>(), 0.f, 1.f);
            if (j.contains("bgm_volume") && j["bgm_volume"].is_number())
                bgmVolume = std::clamp(j["bgm_volume"].get<float>(), 0.f, 1.f);

            // v2.0 visual, artwork, audio & QoL settings (backward compatible defaults)
            if (j.contains("adaptive_accent_glow") && j["adaptive_accent_glow"].is_boolean())
                adaptiveAccentGlow = j["adaptive_accent_glow"].get<bool>();
            if (j.contains("show_now_playing_pill") && j["show_now_playing_pill"].is_boolean())
                showNowPlayingPill = j["show_now_playing_pill"].get<bool>();
            if (j.contains("show_fft_visualizer") && j["show_fft_visualizer"].is_boolean())
                showFftVisualizer = j["show_fft_visualizer"].get<bool>();
            if (j.contains("zero_key_art_fallback") && j["zero_key_art_fallback"].is_boolean())
                zeroKeyArtFallback = j["zero_key_art_fallback"].get<bool>();
            if (j.contains("oled_idle_dim") && j["oled_idle_dim"].is_boolean())
                oledIdleDim = j["oled_idle_dim"].get<bool>();
            if (j.contains("media_volume") && j["media_volume"].is_number())
                mediaVolume = std::clamp(j["media_volume"].get<float>(), 0.f, 1.f);
            if (j.contains("custom_lock_wallpaper") && j["custom_lock_wallpaper"].is_string())
                customLockWallpaper = j["custom_lock_wallpaper"].get<std::string>();
            if (j.contains("return_anim_style") && j["return_anim_style"].is_number_integer())
                returnAnimStyle = std::clamp(j["return_anim_style"].get<int>(), 0, 2);

            // v2.0 iiSU / Chrysalis / OG Nintendo audio, aesthetic & QoL settings
            if (j.contains("sfx_pack") && j["sfx_pack"].is_number_integer())
                sfxPack = std::clamp(j["sfx_pack"].get<int>(), 0, 5);
            if (j.contains("ambient_bgm_mode") && j["ambient_bgm_mode"].is_number_integer())
                ambientBgmMode = std::clamp(j["ambient_bgm_mode"].get<int>(), 0, 2);
            if (j.contains("accent_preset") && j["accent_preset"].is_number_integer())
                accentPreset = std::clamp(j["accent_preset"].get<int>(), 0, 5);
            if (j.contains("grid_columns") && j["grid_columns"].is_number_integer())
                gridColumns = std::clamp(j["grid_columns"].get<int>(), 4, 7);
            if (j.contains("folder_placement") && j["folder_placement"].is_number_integer())
                folderPlacement = std::clamp(j["folder_placement"].get<int>(), 0, 2);
            if (j.contains("show_category_pills") && j["show_category_pills"].is_boolean())
                showCategoryPills = j["show_category_pills"].get<bool>();
            if (j.contains("tactile_haptics") && j["tactile_haptics"].is_boolean())
                tactileHaptics = j["tactile_haptics"].get<bool>();
            if (j.contains("zl_zr_page_skip") && j["zl_zr_page_skip"].is_boolean())
                zlZrPageSkip = j["zl_zr_page_skip"].get<bool>();
            if (j.contains("folder_peek_icons") && j["folder_peek_icons"].is_boolean())
                folderPeekIcons = j["folder_peek_icons"].get<bool>();
            if (j.contains("show_platform_badges") && j["show_platform_badges"].is_boolean())
                showPlatformBadges = j["show_platform_badges"].get<bool>();
            if (j.contains("show_greeting_banner") && j["show_greeting_banner"].is_boolean())
                showGreetingBanner = j["show_greeting_banner"].get<bool>();
            if (j.contains("music_service") && j["music_service"].is_number_integer())
                musicService = std::clamp(j["music_service"].get<int>(), 0, 1);

            if (j.contains("active_theme_pack") && j["active_theme_pack"].is_string())
                activeThemePack = j["active_theme_pack"].get<std::string>();
            if (j.contains("sgdb_api_key") && j["sgdb_api_key"].is_string())
                sgdbApiKey = j["sgdb_api_key"].get<std::string>();
            if (j.contains("ra_username") && j["ra_username"].is_string())
                raUsername = j["ra_username"].get<std::string>();
            if (j.contains("ra_api_key") && j["ra_api_key"].is_string())
                raApiKey = j["ra_api_key"].get<std::string>();
            if (j.contains("default_user_uid") && j["default_user_uid"].is_string())
                defaultUserUidHex = j["default_user_uid"].get<std::string>();
            if (j.contains("discord_rpc_enabled") && j["discord_rpc_enabled"].is_boolean())
                discordRpcEnabled = j["discord_rpc_enabled"].get<bool>();
            if (j.contains("discord_companion_url") && j["discord_companion_url"].is_string())
                discordCompanionUrl = j["discord_companion_url"].get<std::string>();
            if (j.contains("discord_webhook_url") && j["discord_webhook_url"].is_string())
                discordWebhookUrl = j["discord_webhook_url"].get<std::string>();
            if (j.contains("discord_bot_token") && j["discord_bot_token"].is_string())
                discordBotToken = j["discord_bot_token"].get<std::string>();
            if (j.contains("discord_channel_id") && j["discord_channel_id"].is_string())
                discordChannelId = j["discord_channel_id"].get<std::string>();

            favoriteTitleIds.clear();
            if (j.contains("favorites") && j["favorites"].is_array()) {
                for (const auto& item : j["favorites"]) {
                    if (item.is_string()) {
                        try {
                            favoriteTitleIds.push_back(std::stoull(item.get<std::string>(), nullptr, 16));
                        } catch (...) {}
                    } else if (item.is_number_unsigned()) {
                        favoriteTitleIds.push_back(item.get<uint64_t>());
                    }
                }
            }
            hiddenKeys.clear();
            if (j.contains("hidden_keys") && j["hidden_keys"].is_array()) {
                for (const auto& item : j["hidden_keys"]) {
                    if (item.is_string() && !item.get<std::string>().empty())
                        hiddenKeys.push_back(item.get<std::string>());
                }
            }
            customNames.clear();
            if (j.contains("custom_names") && j["custom_names"].is_object()) {
                for (auto& [k, v] : j["custom_names"].items()) {
                    if (v.is_string() && !v.get<std::string>().empty())
                        customNames[k] = v.get<std::string>();
                }
            }
            customFolders.clear();
            if (j.contains("custom_folders") && j["custom_folders"].is_array()) {
                for (const auto& fo : j["custom_folders"]) {
                    if (!fo.is_object()) continue;
                    CustomFolder cf;
                    cf.name = fo.value("name", "");
                    if (cf.name.empty()) continue;
                    if (fo.contains("keys") && fo["keys"].is_array()) {
                        for (const auto& k : fo["keys"]) {
                            if (k.is_string() && !k.get<std::string>().empty())
                                cf.keys.push_back(k.get<std::string>());
                        }
                    }
                    customFolders.push_back(std::move(cf));
                }
            }
            customOrder.clear();
            if (j.contains("custom_order") && j["custom_order"].is_array()) {
                for (const auto& item : j["custom_order"]) {
                    if (item.is_string() && !item.get<std::string>().empty())
                        customOrder.push_back(item.get<std::string>());
                }
            }
            customFolderOrders.clear();
            if (j.contains("custom_folder_orders") && j["custom_folder_orders"].is_object()) {
                for (auto& [fk, arr] : j["custom_folder_orders"].items()) {
                    if (fk.empty() || !arr.is_array()) continue;
                    std::vector<std::string> keys;
                    for (const auto& item : arr) {
                        if (item.is_string() && !item.get<std::string>().empty())
                            keys.push_back(item.get<std::string>());
                    }
                    if (!keys.empty()) customFolderOrders[fk] = std::move(keys);
                }
            }
            heroCrops.clear();
            if (j.contains("hero_crops") && j["hero_crops"].is_object()) {
                for (auto& [k, v] : j["hero_crops"].items()) {
                    if (!v.is_object()) continue;
                    HeroCrop hc;
                    hc.panX = std::clamp(v.value("panX", 0.0f), -0.45f, 0.45f);
                    hc.panY = std::clamp(v.value("panY", 0.0f), -0.45f, 0.45f);
                    hc.zoom = std::clamp(v.value("zoom", 1.0f), 1.0f, 1.85f);
                    hc.dim  = std::clamp(v.value("dim",  0.0f), 0.0f, 0.65f);
                    heroCrops[k] = hc;
                }
            }
            seenGiftKeys.clear();
            if (j.contains("seen_gift_keys") && j["seen_gift_keys"].is_array()) {
                for (const auto& item : j["seen_gift_keys"]) {
                    if (item.is_string() && !item.get<std::string>().empty())
                        seenGiftKeys.push_back(item.get<std::string>());
                }
            }
            gameStatus.clear();
            if (j.contains("game_status") && j["game_status"].is_object()) {
                for (auto& [k, v] : j["game_status"].items()) {
                    if (k.empty() || !v.is_number_integer()) continue;
                    const int st = std::clamp(v.get<int>(), 0, 5);
                    if (st > 0) gameStatus[k] = static_cast<uint8_t>(st);
                }
            }
            return true;
        } catch (...) {
            return false;
        }
    };

    if (!tryParseFile(kConfigPath) && !tryParseFile(std::string(kConfigPath) + ".bak")) {
        rebuildLookupSets();
        save();
        return;
    }

    // One-shot external credential/config override drop-in (safe against in-memory MTP overwrite races)
    std::error_code ec;
    if (fs::is_regular_file(kOverridePath, ec) && !ec) {
        std::ifstream oin(kOverridePath);
        bool applied = false;
        if (oin.is_open()) {
            try {
                nlohmann::json oj;
                oin >> oj;
                if (oj.is_object()) {
                    if (oj.contains("ra_username") && oj["ra_username"].is_string()) {
                        raUsername = oj["ra_username"].get<std::string>();
                        applied = true;
                    }
                    if (oj.contains("ra_api_key") && oj["ra_api_key"].is_string()) {
                        raApiKey = oj["ra_api_key"].get<std::string>();
                        applied = true;
                    }
                    if (oj.contains("sgdb_api_key") && oj["sgdb_api_key"].is_string()) {
                        sgdbApiKey = oj["sgdb_api_key"].get<std::string>();
                        applied = true;
                    }
                    if (oj.contains("discord_rpc_enabled") && oj["discord_rpc_enabled"].is_boolean()) {
                        discordRpcEnabled = oj["discord_rpc_enabled"].get<bool>();
                        applied = true;
                    }
                    if (oj.contains("discord_companion_url") && oj["discord_companion_url"].is_string()) {
                        discordCompanionUrl = oj["discord_companion_url"].get<std::string>();
                        applied = true;
                    }
                    if (oj.contains("discord_webhook_url") && oj["discord_webhook_url"].is_string()) {
                        discordWebhookUrl = oj["discord_webhook_url"].get<std::string>();
                        applied = true;
                    }
                    if (oj.contains("discord_bot_token") && oj["discord_bot_token"].is_string()) {
                        discordBotToken = oj["discord_bot_token"].get<std::string>();
                        applied = true;
                    }
                    if (oj.contains("discord_channel_id") && oj["discord_channel_id"].is_string()) {
                        discordChannelId = oj["discord_channel_id"].get<std::string>();
                        applied = true;
                    }
                    if (oj.contains("custom_lock_wallpaper") && oj["custom_lock_wallpaper"].is_string()) {
                        customLockWallpaper = oj["custom_lock_wallpaper"].get<std::string>();
                        applied = true;
                    }
                }
            } catch (...) {}
            oin.close();
        }
        fs::remove(kOverridePath, ec);
        rebuildLookupSets();
        if (applied) {
            save();
            return;
        }
    }

    rebuildLookupSets();
    computeFileSig(kConfigPath, m_diskSize, m_diskHash);
}

bool Config::reloadIfChangedOnDisk() {
    uint64_t wSz = 0, wHash = 0;
    bool wHas = false;
    cfgWriter().flush(wSz, wHash, wHas);
    if (wHas) {
        m_diskSize = wSz;
        m_diskHash = wHash;
    }
    std::error_code ec;
    const bool hasOverride = fs::is_regular_file(kOverridePath, ec) && !ec;
    uint64_t sz = 0, h = 0;
    const bool exists = computeFileSig(kConfigPath, sz, h);
    if (!hasOverride && (!exists || (sz == m_diskSize && h == m_diskHash))) {
        return false;
    }
    load();
    return true;
}

void Config::flushPendingSaves() {
    uint64_t sz = 0, h = 0;
    bool has = false;
    cfgWriter().flush(sz, h, has);
}

void Config::shutdownWriter() {
    cfgWriter().shutdown();
}

static std::string serializeConfigJson(const Config& self) {
    nlohmann::json j;
    j["config_version"]           = 4;
    j["visual_mode"]              = static_cast<int>(self.visualMode);
    j["layout_mode"]              = static_cast<int>(self.layoutMode);
    j["sort_mode"]                = static_cast<int>(self.sortMode);
    j["preferred_browser"]        = static_cast<int>(self.preferredBrowser);
    j["shelf_rows"]               = self.shelfRows;
    j["clock_24h"]                = self.use24HourClock;
    j["show_homebrew_folder"]     = self.showHomebrewFolder;
    j["show_ports_retro_on_home"] = self.showPortsRetroOnHome;
    j["auto_fetch_sgdb"]          = self.autoFetchSgdb;
    j["auto_check_updates"]       = self.autoCheckUpdates;
    j["auto_day_night_theme"]     = self.autoDayNightTheme;
    j["lock_screen_enabled"]      = self.lockScreenEnabled;
    j["show_soc_temp_pill"]       = self.showSocTempPill;
    j["hero_high_quality"]        = self.heroHighQuality;
    j["gift_wrap_new_installs"]   = self.giftWrapNewInstalls;
    j["enable_sfx"]               = self.enableSfx;
    j["enable_bgm"]               = self.enableBgm;
    j["sfx_volume"]               = self.sfxVolume;
    j["bgm_volume"]               = self.bgmVolume;
    j["adaptive_accent_glow"]     = self.adaptiveAccentGlow;
    j["show_now_playing_pill"]    = self.showNowPlayingPill;
    j["show_fft_visualizer"]      = self.showFftVisualizer;
    j["zero_key_art_fallback"]    = self.zeroKeyArtFallback;
    j["oled_idle_dim"]            = self.oledIdleDim;
    j["media_volume"]             = self.mediaVolume;
    j["custom_lock_wallpaper"]    = self.customLockWallpaper;
    j["return_anim_style"]        = self.returnAnimStyle;
    j["sfx_pack"]                 = std::clamp(self.sfxPack, 0, 5);
    j["ambient_bgm_mode"]         = std::clamp(self.ambientBgmMode, 0, 2);
    j["accent_preset"]            = std::clamp(self.accentPreset, 0, 5);
    j["grid_columns"]             = std::clamp(self.gridColumns, 4, 7);
    j["folder_placement"]         = std::clamp(self.folderPlacement, 0, 2);
    j["show_category_pills"]      = self.showCategoryPills;
    j["tactile_haptics"]          = self.tactileHaptics;
    j["zl_zr_page_skip"]          = self.zlZrPageSkip;
    j["folder_peek_icons"]        = self.folderPeekIcons;
    j["show_platform_badges"]     = self.showPlatformBadges;
    j["show_greeting_banner"]     = self.showGreetingBanner;
    j["music_service"]            = std::clamp(self.musicService, 0, 1);
    j["active_theme_pack"]        = self.activeThemePack;
    j["sgdb_api_key"]             = self.sgdbApiKey;
    j["ra_username"]              = self.raUsername;
    j["ra_api_key"]               = self.raApiKey;
    j["default_user_uid"]         = self.defaultUserUidHex;
    j["discord_rpc_enabled"]      = self.discordRpcEnabled;
    j["discord_companion_url"]    = self.discordCompanionUrl;
    j["discord_webhook_url"]      = self.discordWebhookUrl;
    j["discord_bot_token"]        = self.discordBotToken;
    j["discord_channel_id"]       = self.discordChannelId;

    nlohmann::json favs = nlohmann::json::array();
    char buf[20];
    for (uint64_t tid : self.favoriteTitleIds) {
        std::snprintf(buf, sizeof(buf), "%016lX", static_cast<unsigned long>(tid));
        favs.push_back(std::string(buf));
    }
    j["favorites"]      = favs;
    j["hidden_keys"]    = self.hiddenKeys;
    j["custom_names"]   = self.customNames;
    j["seen_gift_keys"] = self.seenGiftKeys;

    nlohmann::json cfArr = nlohmann::json::array();
    for (const auto& cf : self.customFolders) {
        cfArr.push_back({{"name", cf.name}, {"keys", cf.keys}});
    }
    j["custom_folders"] = cfArr;
    j["custom_order"]   = self.customOrder;
    nlohmann::json cfoObj = nlohmann::json::object();
    for (const auto& [fk, keys] : self.customFolderOrders) {
        if (!fk.empty() && !keys.empty()) cfoObj[fk] = keys;
    }
    j["custom_folder_orders"] = cfoObj;

    nlohmann::json hcObj = nlohmann::json::object();
    for (const auto& [k, hc] : self.heroCrops) {
        hcObj[k] = {{"panX", hc.panX}, {"panY", hc.panY}, {"zoom", hc.zoom}, {"dim", hc.dim}};
    }
    j["hero_crops"] = hcObj;

    nlohmann::json gsObj = nlohmann::json::object();
    for (const auto& [k, st] : self.gameStatus) {
        if (!k.empty() && st >= 1 && st <= 5) {
            gsObj[k] = static_cast<int>(st);
        }
    }
    j["game_status"] = gsObj;

    try {
        return j.dump(2, ' ', false, nlohmann::json::error_handler_t::replace);
    } catch (...) {
        return {};
    }
}

void Config::save() const {
    ensureDirsOnce();
    std::string serialized = serializeConfigJson(*this);
    if (serialized.empty()) return;
    cfgWriter().enqueue(std::move(serialized));
}

void Config::saveSync() const {
    ensureDirsOnce();
    // Drain any already-queued async write first so m_diskSize/m_diskHash reflect disk.
    uint64_t sz = 0, h = 0;
    bool has = false;
    cfgWriter().flush(sz, h, has);
    if (has) {
        m_diskSize = sz;
        m_diskHash = h;
    }

    std::string serialized = serializeConfigJson(*this);
    if (serialized.empty()) return;

    // Skip redundant SD write + fsdevCommitDevice("sdmc") (~500ms) when config is unchanged.
    uint64_t memSz = 0, memHash = 0;
    computeBufferSig(serialized, true, memSz, memHash);
    if (m_diskSize != 0 && m_diskSize == memSz && m_diskHash == memHash) {
        return;
    }

    cfgWriter().enqueue(std::move(serialized));
    has = false;
    cfgWriter().flush(sz, h, has);
    if (has) {
        m_diskSize = sz;
        m_diskHash = h;
    }
}

bool Config::isFavorite(uint64_t tid) const {
    return favoriteSet.find(tid) != favoriteSet.end();
}

void Config::toggleFavorite(uint64_t tid) {
    auto it = std::find(favoriteTitleIds.begin(), favoriteTitleIds.end(), tid);
    if (it != favoriteTitleIds.end()) {
        favoriteTitleIds.erase(it);
        favoriteSet.erase(tid);
    } else {
        favoriteTitleIds.push_back(tid);
        favoriteSet.insert(tid);
    }
    save();
}

bool Config::isHidden(const std::string& key) const {
    return hiddenSet.find(key) != hiddenSet.end();
}

void Config::toggleHidden(const std::string& key) {
    if (key.empty()) return;
    auto it = std::find(hiddenKeys.begin(), hiddenKeys.end(), key);
    if (it != hiddenKeys.end()) {
        hiddenKeys.erase(it);
        hiddenSet.erase(key);
    } else {
        hiddenKeys.push_back(key);
        hiddenSet.insert(key);
    }
    save();
}

bool Config::isGiftSeen(const std::string& key) const {
    return seenGiftSet.find(key) != seenGiftSet.end();
}

void Config::markGiftSeen(const std::string& key) {
    if (key.empty() || isGiftSeen(key)) return;
    seenGiftKeys.push_back(key);
    seenGiftSet.insert(key);
    save();
}

uint8_t Config::getGameStatus(const std::string& key) const {
    auto it = gameStatus.find(key);
    return (it != gameStatus.end()) ? it->second : 0u;
}

void Config::setGameStatus(const std::string& key, uint8_t status) {
    if (key.empty()) return;
    const uint8_t clamped = (status <= 5u) ? status : 0u;
    if (clamped == 0u) {
        if (gameStatus.erase(key) == 0) return;
    } else {
        auto it = gameStatus.find(key);
        if (it != gameStatus.end() && it->second == clamped) return;
        gameStatus[key] = clamped;
    }
    save();
}

const char* Config::gameStatusLabel(uint8_t status) {
    switch (status) {
        case 1: return "Playing";
        case 2: return "Backlog";
        case 3: return "Beaten";
        case 4: return "100%";
        case 5: return "Dropped";
        default: return "";
    }
}

const char* Config::sfxPackName(int pack) {
    switch (pack) {
        case 0: return "Chrysalis Glass";
        case 1: return "Plaza Warm";
        case 2: return "Pocket Crisp";
        case 3: return "Wii Minimal";
        case 4: return "Classic RomFS";
        case 5: return "Custom / SD Sounds";
        default: return "Plaza Warm";
    }
}

const char* Config::accentPresetName(int preset) {
    switch (preset) {
        case 0: return "Chrysalis Mint";
        case 1: return "Wii U Sky";
        case 2: return "iiSU Violet";
        case 3: return "Famicom Coral";
        case 4: return "Sakura Peach";
        case 5: return "Adaptive Game Art";
        default: return "Adaptive Game Art";
    }
}

const char* Config::folderPlacementName(int mode) {
    switch (mode) {
        case 0: return "Start";
        case 1: return "End";
        case 2: return "Hidden";
        default: return "Start";
    }
}

} // namespace chrysalis
