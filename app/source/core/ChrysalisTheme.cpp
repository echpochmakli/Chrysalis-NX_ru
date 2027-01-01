#include "core/ChrysalisTheme.hpp"
#include "core/ImageUtil.hpp"
#include "core/WorkerAffinity.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;

namespace chrysalis {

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

ChrysalisPalette ChrysalisTheme::builtinPalette(VisualMode mode) {
    ChrysalisPalette p{};
    p.accentMint     = nxui::Color(0x28E09EFFu);
    p.accentMintSoft = nxui::Color(0x28E09E58u);
    p.focusRing      = p.accentMint;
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
        p.glow              = p.accentMint.withAlpha(0.42f);
        p.specularTop       = nxui::Color(0xFFFFFF2Au);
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
        p.glow              = p.accentMint.withAlpha(0.45f);
        p.specularTop       = nxui::Color(0xFFFFFF58u);
    } else {
        // Warm Wii U / Chrysalis porcelain Light Mode (#F2F4F8 -> #E3E8F0)
        p.isDark            = false;
        p.useLiquidGlass    = false;
        p.bgTop             = nxui::Color(0xF2F4F8FFu);
        p.bgBottom          = nxui::Color(0xE3E8F0FFu);
        p.surfacePill       = nxui::Color(0xFBFCFEF6u);
        p.surfacePillBorder = nxui::Color(0x16223816u);
        p.cardBg            = nxui::Color(0xFCFDFEFAu);
        p.cardSubtle        = nxui::Color(0xEAEEF5FFu);
        p.cardDivider       = nxui::Color(0x16223814u);
        p.tileFrame         = nxui::Color(0xFFFFFFFFu);
        p.tileShadow        = nxui::Color(0x1620342Au);
        p.dockBg            = nxui::Color(0xFAFDFEF2u);
        p.dockBorder        = nxui::Color(0x16223816u);
        p.textPrimary       = nxui::Color(0x1A202CFFu);
        p.textSecondary     = nxui::Color(0x525C70FFu);
        p.textMuted         = nxui::Color(0x838DA0FFu);
        p.btnBadgeBg        = nxui::Color(0x747E90FFu);
        p.btnBadgeText      = nxui::Color(0xFFFFFFFFu);
        p.glow              = p.accentMint.withAlpha(0.30f);
        p.specularTop       = nxui::Color(0xFFFFFFB8u);
    }
    return p;
}

nxui::Color ChrysalisTheme::accentColorForPreset(int preset,
                                              const nxui::Color* adaptiveAccent,
                                              bool hasAdaptive) {
    static const nxui::Color kChrysalisMint(0x28E09EFFu);
    switch (preset) {
        case 0: return kChrysalisMint;                    // Chrysalis Mint (#28E09E)
        case 1: return nxui::Color(0x1EB4F5FFu);       // Wii U Sky (#1EB4F5)
        case 2: return nxui::Color(0x8B6CFFFFu);       // iiSU Violet (#8B6CFF)
        case 3: return nxui::Color(0xFF5D6CFFu);       // Famicom Coral (#FF5D6C)
        case 4: return nxui::Color(0xFF7AA8FFu);       // Sakura Peach (#FF7AA8)
        case 5: {                                      // Adaptive Game Art
            if (hasAdaptive && adaptiveAccent && adaptiveAccent->a > 0.01f) {
                float h = 0.f, s = 0.f, l = 0.f;
                adaptiveAccent->toHSL(h, s, l);
                // Keep UI accent crisp & legible on both Light porcelain and Dark/Glass surfaces
                if (s < 0.14f) {
                    const float tint = std::clamp(s / 0.14f, 0.f, 1.f);
                    const nxui::Color lifted = nxui::Color::fromHSL(h, std::max(s, 0.25f),
                                                                    std::clamp(l, 0.48f, 0.62f), 1.f);
                    return nxui::Color::lerp(kChrysalisMint, lifted, tint * 0.55f);
                }
                const float clampedS = std::clamp(s, 0.48f, 0.90f);
                const float clampedL = std::clamp(l, 0.46f, 0.64f);
                return nxui::Color::fromHSL(h, clampedS, clampedL, 1.f);
            }
            return kChrysalisMint;
        }
        default: return kChrysalisMint;
    }
}

void ChrysalisTheme::applyAccentColor(const nxui::Color& accent) {
    const nxui::Color solid{
        std::clamp(accent.r, 0.f, 1.f),
        std::clamp(accent.g, 0.f, 1.f),
        std::clamp(accent.b, 0.f, 1.f),
        1.f
    };
    m_palette.accentMint     = solid;
    m_palette.accentMintSoft = solid.withAlpha(0.35f);
    m_palette.focusRing      = solid;
    m_palette.glow           = solid.withAlpha(m_palette.isDark ? 0.42f : 0.30f);
}

void ChrysalisTheme::lerpAccentToward(const nxui::Color& target, float dt, float speed) {
    if (dt <= 0.f) return;
    const float clampedDt = std::min(dt, 0.1f);
    const float alpha = 1.f - std::exp(-std::max(0.1f, speed) * clampedDt);
    const nxui::Color blended = nxui::Color::lerp(m_palette.accentMint, target.withAlpha(1.f), alpha);
    applyAccentColor(blended);
}

bool ChrysalisTheme::parseHexColor(const std::string& hex, nxui::Color& out) {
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

bool ChrysalisTheme::parsePackStyleFile(const std::string& jsonPath,
                                        PackStyleOverrides& out,
                                        std::string* outName,
                                        std::string* outAuthor) {
    out = {};
    std::error_code ec;
    if (!fs::is_regular_file(jsonPath, ec) || ec) return false;
    std::ifstream f(jsonPath);
    if (!f.is_open()) return false;
    try {
        nlohmann::json j;
        f >> j;
        if (!j.is_object()) return false;
        if (outName && j.contains("name") && j["name"].is_string())
            *outName = j["name"].get<std::string>();
        if (outAuthor && j.contains("author") && j["author"].is_string())
            *outAuthor = j["author"].get<std::string>();

        auto readColor = [&](const char* key, bool& hasFlag, nxui::Color& dst) {
            if (j.contains(key) && j[key].is_string()) {
                nxui::Color c{};
                if (parseHexColor(j[key].get<std::string>(), c)) {
                    dst = c;
                    hasFlag = true;
                }
            }
        };
        readColor("accent",         out.hasAccent,        out.accent);
        readColor("bg_top",         out.hasBgTop,         out.bgTop);
        readColor("bg_bottom",      out.hasBgBottom,      out.bgBottom);
        readColor("surface_pill",   out.hasSurfacePill,   out.surfacePill);
        readColor("card_bg",        out.hasCardBg,        out.cardBg);
        readColor("dock_bg",        out.hasDockBg,        out.dockBg);
        readColor("text_primary",   out.hasTextPrimary,   out.textPrimary);
        readColor("text_secondary", out.hasTextSecondary, out.textSecondary);
        if (j.contains("tile_radius") && j["tile_radius"].is_number()) {
            const float v = j["tile_radius"].get<float>();
            if (std::isfinite(v)) {
                out.tileRadius = std::clamp(v, 8.f, 36.f);
                out.hasTileRadius = true;
            }
        }
        if (j.contains("glass_opacity") && j["glass_opacity"].is_number()) {
            const float v = j["glass_opacity"].get<float>();
            if (std::isfinite(v)) {
                out.glassOpacity = std::clamp(v, 0.15f, 1.f);
                out.hasGlassOpacity = true;
            }
        }
        if (j.contains("liquid_glass") && j["liquid_glass"].is_boolean()) {
            out.liquidGlass = j["liquid_glass"].get<bool>();
            out.hasLiquidGlass = true;
        }
        return true;
    } catch (...) {
        return false;
    }
}

void ChrysalisTheme::scanPacks() {
    const bool hadActivePack = (m_activePackIdx >= 0 &&
                                m_activePackIdx < static_cast<int>(m_packs.size()));
    const std::string prevActiveId = hadActivePack ? m_packs[m_activePackIdx].id : std::string{};

    m_activePackIdx = -1;
    m_packs.clear();
    m_packStyleCache.clear();

    ThemePackInfo builtin;
    builtin.id = "";
    builtin.name = "Стандартная Chrysalis";
    builtin.author = "Встроенная";
    m_packs.push_back(builtin);

    std::error_code ec;
    if (fs::is_directory(Config::kThemesDir, ec) && !ec) {
        fs::directory_iterator it(Config::kThemesDir, ec);
        const fs::directory_iterator end;
        while (!ec && it != end) {
            std::error_code entryEc;
            const bool isDir = it->is_directory(entryEc) && !entryEc;
            if (isDir) {
                const fs::path dirPath = it->path();
                ThemePackInfo info;
                info.id = dirPath.filename().string();
                info.name = info.id;
                info.dirPath = dirPath.string();

                PackStyleOverrides style{};
                const fs::path metaPath = dirPath / "theme.json";
                if (parsePackStyleFile(metaPath.string(), style, &info.name, &info.author)) {
                    m_packStyleCache[info.dirPath] = style;
                }

                info.wallpaperPath = findFirstWithExt(dirPath, "wallpaper", {".png", ".jpg", ".jpeg", ".webp"});
                if (info.wallpaperPath.empty())
                    info.wallpaperPath = findFirstWithExt(dirPath, "background", {".png", ".jpg", ".jpeg", ".webp"});
                info.bgmPath = findFirstWithExt(dirPath, "bgm", {".ogg", ".mp3", ".wav", ".flac"});
                entryEc.clear();
                if (fs::is_directory(dirPath / "sfx", entryEc) && !entryEc)
                    info.sfxDir = (dirPath / "sfx").string();

                m_packs.push_back(std::move(info));
            }
            it.increment(ec);
        }
    }

    if (m_packs.size() > 2) {
        std::sort(m_packs.begin() + 1, m_packs.end(),
                  [](const ThemePackInfo& a, const ThemePackInfo& b) {
                      return a.name < b.name;
                  });
    }

    if (hadActivePack) {
        for (size_t i = 0; i < m_packs.size(); ++i) {
            if (m_packs[i].id == prevActiveId) {
                m_activePackIdx = static_cast<int>(i);
                break;
            }
        }
        if (m_activePackIdx < 0 && !m_packs.empty())
            m_activePackIdx = 0;
    }
}

void ChrysalisTheme::requestStop() {
    m_wallGen.fetch_add(1, std::memory_order_acq_rel);
    {
        std::lock_guard<std::mutex> lk(m_wallMutex);
        m_wallStop = true;
        m_wallPending = false;
        m_wallPendingPath.clear();
        m_wallReady = false;
        m_wallDecoded = {};
    }
    m_wallCv.notify_all();
}

void ChrysalisTheme::shutdown() {
    requestStop();
    if (m_wallThread.joinable()) {
        m_wallThread.join();
    }
}

ChrysalisTheme::~ChrysalisTheme() {
    shutdown();
}

void ChrysalisTheme::ensureWallWorkerLocked() {
    if (m_wallThread.joinable() || m_wallStop) return;
    m_wallThread = std::thread([this]() { wallWorkerLoop(); });
}

void ChrysalisTheme::wallWorkerLoop() {
    moveToWorkerCores();
    while (true) {
        std::string path;
        uint64_t gen = 0;
        {
            std::unique_lock<std::mutex> lk(m_wallMutex);
            m_wallCv.wait(lk, [this]() { return m_wallStop || m_wallPending; });
            if (m_wallStop) break;
            if (!m_wallPending) continue;
            path = std::move(m_wallPendingPath);
            m_wallPendingPath.clear();
            gen = m_wallPendingGen;
            m_wallPending = false;
        }
        if (path.empty() || m_wallGen.load(std::memory_order_acquire) != gen) continue;
        try {
            auto decoded = img::decodeFile(path, 1280);
            if (m_wallGen.load(std::memory_order_acquire) != gen || !decoded.valid()) continue;
            std::lock_guard<std::mutex> lk(m_wallMutex);
            if (m_wallStop || m_wallGen.load(std::memory_order_acquire) != gen) continue;
            m_wallDecoded = std::move(decoded);
            m_wallReadyGen = gen;
            m_wallReady = true;
        } catch (...) {}
    }
}

void ChrysalisTheme::pumpWallpaperUpload(nxui::GpuDevice& gpu, nxui::Renderer& ren) {
    img::DecodedImage img;
    uint64_t gen = 0;
    {
        std::lock_guard<std::mutex> lk(m_wallMutex);
        if (!m_wallReady) return;
        m_wallReady = false;
        gen = m_wallReadyGen;
        img = std::move(m_wallDecoded);
    }
    if (gen != m_wallGen.load(std::memory_order_acquire) || !img.valid()) return;
    auto tex = std::make_unique<nxui::Texture>();
    if (tex->loadFromPixels(gpu, ren, img.rgba.data(), img.width, img.height)) {
        m_wallpaper = std::move(tex);
    }
}

void ChrysalisTheme::apply(VisualMode mode, const std::string& packId,
                        nxui::GpuDevice& gpu, nxui::Renderer& ren) {
    (void)gpu;
    (void)ren;
    m_palette = builtinPalette(mode);
    m_hasPackAccent = false;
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

    // Apply cached theme.json overrides (parsed during scanPacks, or once on demand)
    if (pack && !pack->dirPath.empty()) {
        auto it = m_packStyleCache.find(pack->dirPath);
        if (it == m_packStyleCache.end()) {
            PackStyleOverrides style{};
            parsePackStyleFile((fs::path(pack->dirPath) / "theme.json").string(), style);
            it = m_packStyleCache.emplace(pack->dirPath, style).first;
        }
        const PackStyleOverrides& st = it->second;
        if (st.hasAccent) {
            m_palette.accentMint = st.accent;
            m_hasPackAccent = true;
        }
        applyAccentColor(m_palette.accentMint);
        if (st.hasBgTop)         m_palette.bgTop = st.bgTop;
        if (st.hasBgBottom)      m_palette.bgBottom = st.bgBottom;
        if (st.hasSurfacePill)   m_palette.surfacePill = st.surfacePill;
        if (st.hasCardBg)        m_palette.cardBg = st.cardBg;
        if (st.hasDockBg)        m_palette.dockBg = st.dockBg;
        if (st.hasTextPrimary)   m_palette.textPrimary = st.textPrimary;
        if (st.hasTextSecondary) m_palette.textSecondary = st.textSecondary;
        if (st.hasTileRadius)    m_palette.tileRadius = st.tileRadius;
        if (st.hasGlassOpacity)  m_palette.glassOpacity = st.glassOpacity;
        if (st.hasLiquidGlass)   m_palette.useLiquidGlass = st.liquidGlass;
    }
    m_baseAccent = m_palette.accentMint;

    // Load or release custom theme wallpaper asynchronously via persistent worker
    // (zero UI-thread join or Core 0 decode!).
    const std::string wantWall = pack ? pack->wallpaperPath : std::string{};
    if (wantWall != m_loadedWallpaperPath) {
        const uint64_t gen = m_wallGen.fetch_add(1, std::memory_order_acq_rel) + 1;
        {
            std::lock_guard<std::mutex> lk(m_wallMutex);
            m_wallReady = false;
            m_wallDecoded = {};
            if (!wantWall.empty() && !m_wallStop) {
                m_wallPendingPath = wantWall;
                m_wallPendingGen = gen;
                m_wallPending = true;
                ensureWallWorkerLocked();
            } else {
                m_wallPending = false;
                m_wallPendingPath.clear();
            }
        }
        m_wallCv.notify_one();
        m_wallpaper.reset();
        m_loadedWallpaperPath = wantWall;
    }
}

} // namespace chrysalis
