#include "core/Config.hpp"
#include <switchu/sd_commit.hpp>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;

namespace cocoon {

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

// Buffered stdio file copy (devkitA64 std::filesystem::copy_file fails on Switch FAT32 sdmc:/)
bool copyFileBuffered(const std::string& srcPath, const std::string& dstPath) {
    FILE* in = std::fopen(srcPath.c_str(), "rb");
    if (!in) return false;
    FILE* out = std::fopen(dstPath.c_str(), "wb");
    if (!out) {
        std::fclose(in);
        return false;
    }
    std::vector<uint8_t> buf(32 * 1024);
    bool ok = true;
    while (true) {
        size_t n = std::fread(buf.data(), 1, buf.size(), in);
        if (n > 0 && std::fwrite(buf.data(), 1, n, out) != n) {
            ok = false;
            break;
        }
        if (n < buf.size()) {
            if (std::ferror(in)) ok = false;
            break;
        }
    }
    if (std::fflush(out) != 0) ok = false;
    const bool closeOk = (std::fclose(out) == 0);
    std::fclose(in);
    return ok && closeOk;
}

// Seamless one-time migration (and 0-byte self-heal) from legacy CocoonNX data files to ChrysalisNX
void migrateLegacyFilesIfNeeded() {
    std::error_code ec;
    const fs::path legacyDir(Config::kLegacyBase);
    if (!fs::is_directory(legacyDir, ec)) return;

    const char* files[] = {
        "config.json",
        "yt_auth.json",
        "yt_playlists.json",
        "yt_recent.json",
        "discord.json",
        "discord_accounts.json",
    };
    bool copiedAny = false;
    for (const char* f : files) {
        fs::path src = legacyDir / f;
        fs::path dst = fs::path(Config::kBaseDir) / f;
        ec.clear();
        if (!fs::is_regular_file(src, ec) || ec) continue;
        ec.clear();
        const uintmax_t srcSz = fs::file_size(src, ec);
        if (ec || srcSz == 0) continue;
        ec.clear();
        const bool dstExists = fs::is_regular_file(dst, ec) && !ec;
        uintmax_t dstSz = 0;
        if (dstExists) {
            ec.clear();
            dstSz = fs::file_size(dst, ec);
            if (ec) dstSz = 0;
        }
        if (!dstExists || dstSz == 0) {
            if (copyFileBuffered(src.string(), dst.string())) {
                copiedAny = true;
            }
        }
    }
    if (copiedAny) {
        switchu::commitSdCard("chrysalis_migrate");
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
    migrateLegacyFilesIfNeeded();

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

            // v2.0 iiSU / Cocoon / OG Nintendo audio, aesthetic & QoL settings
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

void Config::save() const {
    ensureDirsOnce();

    nlohmann::json j;
    j["config_version"]           = 4;
    j["visual_mode"]              = static_cast<int>(visualMode);
    j["layout_mode"]              = static_cast<int>(layoutMode);
    j["sort_mode"]                = static_cast<int>(sortMode);
    j["preferred_browser"]        = static_cast<int>(preferredBrowser);
    j["shelf_rows"]               = shelfRows;
    j["clock_24h"]                = use24HourClock;
    j["show_homebrew_folder"]     = showHomebrewFolder;
    j["show_ports_retro_on_home"] = showPortsRetroOnHome;
    j["auto_fetch_sgdb"]          = autoFetchSgdb;
    j["auto_check_updates"]       = autoCheckUpdates;
    j["auto_day_night_theme"]     = autoDayNightTheme;
    j["lock_screen_enabled"]      = lockScreenEnabled;
    j["show_soc_temp_pill"]       = showSocTempPill;
    j["hero_high_quality"]        = heroHighQuality;
    j["gift_wrap_new_installs"]   = giftWrapNewInstalls;
    j["enable_sfx"]               = enableSfx;
    j["enable_bgm"]               = enableBgm;
    j["sfx_volume"]               = sfxVolume;
    j["bgm_volume"]               = bgmVolume;
    j["adaptive_accent_glow"]     = adaptiveAccentGlow;
    j["show_now_playing_pill"]    = showNowPlayingPill;
    j["show_fft_visualizer"]      = showFftVisualizer;
    j["zero_key_art_fallback"]    = zeroKeyArtFallback;
    j["oled_idle_dim"]            = oledIdleDim;
    j["media_volume"]             = mediaVolume;
    j["custom_lock_wallpaper"]    = customLockWallpaper;
    j["return_anim_style"]        = returnAnimStyle;
    j["sfx_pack"]                 = std::clamp(sfxPack, 0, 5);
    j["ambient_bgm_mode"]         = std::clamp(ambientBgmMode, 0, 2);
    j["accent_preset"]            = std::clamp(accentPreset, 0, 5);
    j["grid_columns"]             = std::clamp(gridColumns, 4, 7);
    j["folder_placement"]         = std::clamp(folderPlacement, 0, 2);
    j["show_category_pills"]      = showCategoryPills;
    j["tactile_haptics"]          = tactileHaptics;
    j["zl_zr_page_skip"]          = zlZrPageSkip;
    j["folder_peek_icons"]        = folderPeekIcons;
    j["show_platform_badges"]     = showPlatformBadges;
    j["show_greeting_banner"]     = showGreetingBanner;
    j["active_theme_pack"]        = activeThemePack;
    j["sgdb_api_key"]             = sgdbApiKey;
    j["ra_username"]              = raUsername;
    j["ra_api_key"]               = raApiKey;
    j["default_user_uid"]         = defaultUserUidHex;
    j["discord_rpc_enabled"]      = discordRpcEnabled;
    j["discord_companion_url"]    = discordCompanionUrl;
    j["discord_webhook_url"]      = discordWebhookUrl;
    j["discord_bot_token"]        = discordBotToken;
    j["discord_channel_id"]       = discordChannelId;

    nlohmann::json favs = nlohmann::json::array();
    char buf[20];
    for (uint64_t tid : favoriteTitleIds) {
        std::snprintf(buf, sizeof(buf), "%016lX", static_cast<unsigned long>(tid));
        favs.push_back(std::string(buf));
    }
    j["favorites"]      = favs;
    j["hidden_keys"]    = hiddenKeys;
    j["custom_names"]   = customNames;
    j["seen_gift_keys"] = seenGiftKeys;

    nlohmann::json cfArr = nlohmann::json::array();
    for (const auto& cf : customFolders) {
        cfArr.push_back({{"name", cf.name}, {"keys", cf.keys}});
    }
    j["custom_folders"] = cfArr;
    j["custom_order"]   = customOrder;
    nlohmann::json cfoObj = nlohmann::json::object();
    for (const auto& [fk, keys] : customFolderOrders) {
        if (!fk.empty() && !keys.empty()) cfoObj[fk] = keys;
    }
    j["custom_folder_orders"] = cfoObj;

    nlohmann::json hcObj = nlohmann::json::object();
    for (const auto& [k, hc] : heroCrops) {
        hcObj[k] = {{"panX", hc.panX}, {"panY", hc.panY}, {"zoom", hc.zoom}, {"dim", hc.dim}};
    }
    j["hero_crops"] = hcObj;

    nlohmann::json gsObj = nlohmann::json::object();
    for (const auto& [k, st] : gameStatus) {
        if (!k.empty() && st >= 1 && st <= 5) {
            gsObj[k] = static_cast<int>(st);
        }
    }
    j["game_status"] = gsObj;

    std::string serialized;
    try {
        serialized = j.dump(2, ' ', false, nlohmann::json::error_handler_t::replace);
    } catch (...) {
        return;
    }

    const std::string tmpPath = std::string(kConfigPath) + ".tmp";
    const std::string bakPath = std::string(kConfigPath) + ".bak";
    std::ofstream out(tmpPath, std::ios::trunc);
    if (!out.is_open()) return;
    out << serialized << '\n';
    out.flush();
    const bool good = out.good();
    out.close();
    std::error_code ec;
    if (!good) {
        fs::remove(tmpPath, ec);
        return;
    }
    if (fs::exists(kConfigPath, ec)) {
        fs::remove(bakPath, ec);
        ec.clear();
        fs::rename(kConfigPath, bakPath, ec);
    }
    ec.clear();
    fs::rename(tmpPath, kConfigPath, ec);
    if (!ec) {
        switchu::commitSdCard("chrysalis_config");
        fs::remove(bakPath, ec);
        computeFileSig(kConfigPath, m_diskSize, m_diskHash);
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
        case 0: return "Cocoon Mint";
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

} // namespace cocoon
