#include "core/CocoonTheme.hpp"
#include "core/ImageUtil.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;

namespace cocoon {

namespace {
std::string findFirstWithExt(const fs::path& dir, const std::string& stem,
                             const std::vector<std::string>& exts) {
    std::error_code ec;
    for (const auto& ext : exts) {
        fs::path p = dir / (stem + ext);
        if (fs::is_regular_file(p, ec))
            return p.string();
    }
    return {};
}
} // namespace

CocoonPalette CocoonTheme::builtinPalette(VisualMode mode) {
    CocoonPalette p{};
    p.accentMint     = nxui::Color(0x28E09EFFu);
    p.accentMintSoft = nxui::Color(0x28E09E58u);
    p.badgeTrophy    = nxui::Color(0xF69238FFu);
    p.badgeTime      = nxui::Color(0x5AA8F8FFu);
    p.badgeSessions  = nxui::Color(0x5556E8FFu);
    p.badgePlatform  = nxui::Color(0x24D394FFu);
    p.tileRadius     = 22.f;
    p.cardRadius     = 24.f;

    if (mode == VisualMode::Dark) {
        p.isDark            = true;
        p.useLiquidGlass    = false;
        p.bgTop             = nxui::Color(0x1D1F24FFu);
        p.bgBottom          = nxui::Color(0x14161AFFu);
        p.surfacePill       = nxui::Color(0x23262DF2u);
        p.surfacePillBorder = nxui::Color(0xFFFFFF18u);
        p.cardBg            = nxui::Color(0x22252CF5u);
        p.cardSubtle        = nxui::Color(0x2D313AFFu);
        p.cardDivider       = nxui::Color(0xFFFFFF16u);
        p.tileFrame         = nxui::Color(0x2C3039FFu);
        p.tileShadow        = nxui::Color(0x00000068u);
        p.dockBg            = nxui::Color(0x23262DF0u);
        p.dockBorder        = nxui::Color(0xFFFFFF1Cu);
        p.textPrimary       = nxui::Color(0xF4F6FAFFu);
        p.textSecondary     = nxui::Color(0xAEB6C6FFu);
        p.textMuted         = nxui::Color(0x7B8394FFu);
        p.btnBadgeBg        = nxui::Color(0x3B404CFFu);
        p.btnBadgeText      = nxui::Color(0xE8ECF4FFu);
    } else if (mode == VisualMode::FrostedGlass) {
        p.isDark            = true;
        p.useLiquidGlass    = true;
        p.bgTop             = nxui::Color(0x132624FFu);
        p.bgBottom          = nxui::Color(0x0E1722FFu);
        p.surfacePill       = nxui::Color(0x1E242CB8u);
        p.surfacePillBorder = nxui::Color(0xFFFFFF3Cu);
        p.cardBg            = nxui::Color(0x1E232ADBu);
        p.cardSubtle        = nxui::Color(0xFFFFFF1Cu);
        p.cardDivider       = nxui::Color(0xFFFFFF20u);
        p.tileFrame         = nxui::Color(0xFFFFFF32u);
        p.tileShadow        = nxui::Color(0x00000058u);
        p.dockBg            = nxui::Color(0x242A33A8u);
        p.dockBorder        = nxui::Color(0xFFFFFF44u);
        p.textPrimary       = nxui::Color(0xFFFFFFFFu);
        p.textSecondary     = nxui::Color(0xDCE4F0FFu);
        p.textMuted         = nxui::Color(0x9FAABCFFu);
        p.btnBadgeBg        = nxui::Color(0xFFFFFF2Cu);
        p.btnBadgeText      = nxui::Color(0xFFFFFFFFu);
        p.glassOpacity      = 0.78f;
        p.glassBlur         = 1.8f;
    } else {
        // Cocoon 3 Light Mode (matches preview1.webp & hltbgameinfo.webp)
        p.isDark            = false;
        p.useLiquidGlass    = false;
        p.bgTop             = nxui::Color(0xEEF0F4FFu);
        p.bgBottom          = nxui::Color(0xDFE3E9FFu);
        p.surfacePill       = nxui::Color(0xFFFFFFF7u);
        p.surfacePillBorder = nxui::Color(0x00000010u);
        p.cardBg            = nxui::Color(0xFFFFFFFAu);
        p.cardSubtle        = nxui::Color(0xECEFF4FFu);
        p.cardDivider       = nxui::Color(0x00000014u);
        p.tileFrame         = nxui::Color(0xFFFFFFFFu);
        p.tileShadow        = nxui::Color(0x141A2828u);
        p.dockBg            = nxui::Color(0xFFFFFFF2u);
        p.dockBorder        = nxui::Color(0x00000012u);
        p.textPrimary       = nxui::Color(0x1B1F28FFu);
        p.textSecondary     = nxui::Color(0x555E6EFFu);
        p.textMuted         = nxui::Color(0x8891A2FFu);
        p.btnBadgeBg        = nxui::Color(0x78808EFFu);
        p.btnBadgeText      = nxui::Color(0xFFFFFFFFu);
    }
    return p;
}

bool CocoonTheme::parseHexColor(const std::string& hex, nxui::Color& out) {
    std::string s = hex;
    if (!s.empty() && s[0] == '#') s.erase(s.begin());
    if (s.size() != 6 && s.size() != 8) return false;
    try {
        uint32_t v = static_cast<uint32_t>(std::stoul(s, nullptr, 16));
        if (s.size() == 6) v = (v << 8) | 0xFFu;
        out = nxui::Color(v);
        return true;
    } catch (...) {
        return false;
    }
}

void CocoonTheme::scanPacks() {
    m_activePackIdx = -1;
    m_packs.clear();

    ThemePackInfo builtin;
    builtin.id = "";
    builtin.name = "Chrysalis Default";
    builtin.author = "Built-in";
    m_packs.push_back(builtin);

    std::error_code ec;
    if (!fs::is_directory(Config::kThemesDir, ec)) return;

    for (const auto& entry : fs::directory_iterator(Config::kThemesDir, ec)) {
        if (!entry.is_directory(ec)) continue;
        ThemePackInfo info;
        info.id = entry.path().filename().string();
        info.name = info.id;
        info.dirPath = entry.path().string();

        // Check theme.json metadata
        fs::path metaPath = entry.path() / "theme.json";
        if (fs::is_regular_file(metaPath, ec)) {
            std::ifstream f(metaPath);
            try {
                nlohmann::json j;
                f >> j;
                if (j.contains("name") && j["name"].is_string())
                    info.name = j["name"].get<std::string>();
                if (j.contains("author") && j["author"].is_string())
                    info.author = j["author"].get<std::string>();
            } catch (...) {}
        }

        info.wallpaperPath = findFirstWithExt(entry.path(), "wallpaper", {".png", ".jpg", ".jpeg", ".webp"});
        if (info.wallpaperPath.empty())
            info.wallpaperPath = findFirstWithExt(entry.path(), "background", {".png", ".jpg", ".jpeg", ".webp"});
        info.bgmPath = findFirstWithExt(entry.path(), "bgm", {".ogg", ".mp3", ".wav", ".flac"});
        if (fs::is_directory(entry.path() / "sfx", ec))
            info.sfxDir = (entry.path() / "sfx").string();

        m_packs.push_back(std::move(info));
    }

    if (m_packs.size() > 2) {
        std::sort(m_packs.begin() + 1, m_packs.end(),
                  [](const ThemePackInfo& a, const ThemePackInfo& b) {
                      return a.name < b.name;
                  });
    }
}

CocoonTheme::~CocoonTheme() {
    m_wallGen.fetch_add(1);
    if (m_wallThread.joinable()) m_wallThread.join();
}

void CocoonTheme::pumpWallpaperUpload(nxui::GpuDevice& gpu, nxui::Renderer& ren) {
    img::DecodedImage img;
    uint64_t gen = 0;
    {
        std::lock_guard<std::mutex> lk(m_wallMutex);
        if (!m_wallReady) return;
        m_wallReady = false;
        gen = m_wallReadyGen;
        img = std::move(m_wallDecoded);
    }
    if (gen != m_wallGen.load() || !img.valid()) return;
    auto tex = std::make_unique<nxui::Texture>();
    if (tex->loadFromPixels(gpu, ren, img.rgba.data(), img.width, img.height)) {
        m_wallpaper = std::move(tex);
    }
}

void CocoonTheme::apply(VisualMode mode, const std::string& packId,
                        nxui::GpuDevice& gpu, nxui::Renderer& ren) {
    (void)gpu;
    (void)ren;
    m_palette = builtinPalette(mode);
    m_activePackIdx = -1;

    for (size_t i = 0; i < m_packs.size(); ++i) {
        if (m_packs[i].id == packId) {
            m_activePackIdx = static_cast<int>(i);
            break;
        }
    }
    if (m_activePackIdx < 0 && !m_packs.empty())
        m_activePackIdx = 0;

    const ThemePackInfo* pack = activePack();

    // Apply optional theme.json overrides from SD theme pack
    if (pack && !pack->dirPath.empty()) {
        std::error_code ec;
        fs::path jsonPath = fs::path(pack->dirPath) / "theme.json";
        if (fs::is_regular_file(jsonPath, ec)) {
            std::ifstream f(jsonPath);
            try {
                nlohmann::json j;
                f >> j;
                auto applyColor = [&](const char* key, nxui::Color& dst) {
                    if (j.contains(key) && j[key].is_string())
                        parseHexColor(j[key].get<std::string>(), dst);
                };
                applyColor("accent", m_palette.accentMint);
                m_palette.accentMintSoft = m_palette.accentMint.withAlpha(0.35f);
                applyColor("bg_top", m_palette.bgTop);
                applyColor("bg_bottom", m_palette.bgBottom);
                applyColor("surface_pill", m_palette.surfacePill);
                applyColor("card_bg", m_palette.cardBg);
                applyColor("dock_bg", m_palette.dockBg);
                applyColor("text_primary", m_palette.textPrimary);
                applyColor("text_secondary", m_palette.textSecondary);
                if (j.contains("tile_radius") && j["tile_radius"].is_number())
                    m_palette.tileRadius = std::clamp(j["tile_radius"].get<float>(), 8.f, 36.f);
                if (j.contains("glass_opacity") && j["glass_opacity"].is_number())
                    m_palette.glassOpacity = std::clamp(j["glass_opacity"].get<float>(), 0.15f, 1.f);
                if (j.contains("liquid_glass") && j["liquid_glass"].is_boolean())
                    m_palette.useLiquidGlass = j["liquid_glass"].get<bool>();
            } catch (...) {}
        }
    }

    // Load or release custom theme wallpaper asynchronously (zero UI-thread SD hitch!)
    const std::string wantWall = pack ? pack->wallpaperPath : std::string{};
    if (wantWall != m_loadedWallpaperPath) {
        const uint64_t gen = m_wallGen.fetch_add(1) + 1;
        if (m_wallThread.joinable()) m_wallThread.join();
        {
            std::lock_guard<std::mutex> lk(m_wallMutex);
            m_wallReady = false;
            m_wallDecoded = {};
        }
        m_wallpaper.reset();
        m_loadedWallpaperPath = wantWall;
        if (!wantWall.empty()) {
            m_wallThread = std::thread([this, wantWall, gen]() {
                auto decoded = img::decodeFile(wantWall, 1280);
                if (m_wallGen.load() != gen || !decoded.valid()) return;
                std::lock_guard<std::mutex> lk(m_wallMutex);
                if (m_wallGen.load() != gen) return;
                m_wallDecoded = std::move(decoded);
                m_wallReadyGen = gen;
                m_wallReady = true;
            });
        }
    }
}

} // namespace cocoon
