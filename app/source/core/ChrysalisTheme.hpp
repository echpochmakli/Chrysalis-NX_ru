#pragma once
#include "core/Config.hpp"
#include "core/ImageUtil.hpp"
#include <nxui/core/GpuDevice.hpp>
#include <nxui/core/Renderer.hpp>
#include <nxui/core/Texture.hpp>
#include <nxui/core/Types.hpp>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace chrysalis {

struct ChrysalisPalette {
    nxui::Color bgTop;
    nxui::Color bgBottom;
    nxui::Color surfacePill;
    nxui::Color surfacePillBorder;
    nxui::Color cardBg;
    nxui::Color cardSubtle;
    nxui::Color cardDivider;
    nxui::Color tileFrame;
    nxui::Color tileShadow;
    nxui::Color dockBg;
    nxui::Color dockBorder;
    nxui::Color textPrimary;
    nxui::Color textSecondary;
    nxui::Color textMuted;
    nxui::Color accentMint;       // Chrysalis signature mint (#28E09E)
    nxui::Color accentMintSoft;   // Soft glow halo
    nxui::Color badgeTrophy;      // Warm Chrysalis orange (#F59638)
    nxui::Color badgeTime;        // Chrysalis sky blue (#53A6F8)
    nxui::Color badgeSessions;    // Chrysalis indigo (#585CE5)
    nxui::Color badgePlatform;    // Chrysalis mint green (#25D394)
    nxui::Color btnBadgeBg;       // [L]/[R] button chip inside pills
    nxui::Color btnBadgeText;
    float glassOpacity = 0.72f;
    float glassBlur = 1.6f;
    float tileRadius = 22.f;
    float cardRadius = 24.f;
    bool useLiquidGlass = false;
    bool isDark = false;

    // v2.0 semantic accent & porcelain specular tokens (synchronized by applyAccentColor)
    nxui::Color focusRing{0x28E09EFFu};
    nxui::Color glow{0x28E09E4Du};
    nxui::Color specularTop{0xFFFFFF88u};
};

struct ThemePackInfo {
    std::string id;         // Folder name ("" = Built-in Default)
    std::string name;       // Display name
    std::string author;
    std::string dirPath;
    std::string wallpaperPath;
    std::string bgmPath;
    std::string sfxDir;
};

class ChrysalisTheme {
public:
    ~ChrysalisTheme();
    void requestStop();
    void shutdown();

    void scanPacks();
    const std::vector<ThemePackInfo>& packs() const { return m_packs; }

    void apply(VisualMode mode, const std::string& packId,
               nxui::GpuDevice& gpu, nxui::Renderer& ren);
    void pumpWallpaperUpload(nxui::GpuDevice& gpu, nxui::Renderer& ren);

    // v2.0 Accent Presets (0=Chrysalis Mint, 1=Wii U Sky, 2=iiSU Violet, 3=Famicom Coral,
    // 4=Sakura Peach, 5=Adaptive Game Art) & live dynamic accent tinting
    static nxui::Color accentColorForPreset(int preset,
                                            const nxui::Color* adaptiveAccent = nullptr,
                                            bool hasAdaptive = false);
    void applyAccentColor(const nxui::Color& accent);
    void lerpAccentToward(const nxui::Color& target, float dt, float speed = 7.5f);

    const nxui::Color& accentColor() const { return m_palette.accentMint; }
    const nxui::Color& baseAccentColor() const { return m_baseAccent; }
    bool hasPackAccentOverride() const { return m_hasPackAccent; }

    const ChrysalisPalette& palette() const { return m_palette; }
    const ThemePackInfo* activePack() const {
        return (m_activePackIdx >= 0 && m_activePackIdx < static_cast<int>(m_packs.size()))
             ? &m_packs[m_activePackIdx] : nullptr;
    }
    const nxui::Texture* wallpaper() const {
        return (m_wallpaper && m_wallpaper->valid()) ? m_wallpaper.get() : nullptr;
    }

private:
    static ChrysalisPalette builtinPalette(VisualMode mode);
    static bool parseHexColor(const std::string& hex, nxui::Color& out);

    void ensureWallWorkerLocked();
    void wallWorkerLoop();

    struct PackStyleOverrides {
        bool hasAccent = false;        nxui::Color accent{};
        bool hasBgTop = false;         nxui::Color bgTop{};
        bool hasBgBottom = false;      nxui::Color bgBottom{};
        bool hasSurfacePill = false;   nxui::Color surfacePill{};
        bool hasCardBg = false;        nxui::Color cardBg{};
        bool hasDockBg = false;        nxui::Color dockBg{};
        bool hasTextPrimary = false;   nxui::Color textPrimary{};
        bool hasTextSecondary = false; nxui::Color textSecondary{};
        bool hasTileRadius = false;    float tileRadius = 22.f;
        bool hasGlassOpacity = false;  float glassOpacity = 0.72f;
        bool hasLiquidGlass = false;   bool liquidGlass = false;
    };
    static bool parsePackStyleFile(const std::string& jsonPath, PackStyleOverrides& out,
                                   std::string* outName = nullptr,
                                   std::string* outAuthor = nullptr);

    std::vector<ThemePackInfo> m_packs;
    std::unordered_map<std::string, PackStyleOverrides> m_packStyleCache;
    ChrysalisPalette m_palette;
    nxui::Color m_baseAccent{0x28E09EFFu};
    bool m_hasPackAccent = false;
    int m_activePackIdx = -1;
    std::unique_ptr<nxui::Texture> m_wallpaper;
    std::string m_loadedWallpaperPath;

    std::thread m_wallThread;
    std::mutex m_wallMutex;
    std::condition_variable m_wallCv;
    std::atomic<uint64_t> m_wallGen{0};
    bool m_wallStop = false;
    bool m_wallPending = false;
    std::string m_wallPendingPath;
    uint64_t m_wallPendingGen = 0;
    bool m_wallReady = false;
    uint64_t m_wallReadyGen = 0;
    img::DecodedImage m_wallDecoded;
};

} // namespace chrysalis
