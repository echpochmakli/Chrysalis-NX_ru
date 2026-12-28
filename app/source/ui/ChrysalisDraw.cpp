#include "ui/ChrysalisDraw.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <unordered_map>

namespace chrysalis::draw {

namespace {
struct CachedGlyph {
    std::string utf8Str;
    nxui::Vec2 sz{};
};
std::unordered_map<uint64_t, CachedGlyph>& glyphCache() {
    static std::unordered_map<uint64_t, CachedGlyph> c;
    return c;
}

struct EllipsizeCache {
    static constexpr size_t kSlots = 512;
    struct Slot {
        uint64_t hash = 0;
        uint64_t fontRev = 0;
        int ptSize = 0;
        int maxW = 0;
        bool valid = false;
        std::string input;
        std::string output;
    };
    std::array<Slot, kSlots> ring{};
    std::unordered_map<uint64_t, uint16_t> index;
    uint32_t cursor = 0;

    EllipsizeCache() { index.reserve(kSlots * 2); }
};

EllipsizeCache& ellipsizeCache() {
    static EllipsizeCache c;
    return c;
}

uint64_t hashEllipsizeKey(uint64_t fontRev, int ptSize, int maxW, std::string_view text) {
    uint64_t h = 14695981039346656037ULL;
    auto mix = [&](uint64_t v) {
        h ^= v;
        h *= 1099511628211ULL;
    };
    mix(fontRev);
    mix(static_cast<uint64_t>(static_cast<uint32_t>(ptSize)));
    mix(static_cast<uint64_t>(static_cast<uint32_t>(maxW)));
    mix(static_cast<uint64_t>(text.size()));
    for (unsigned char c : text) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

std::string utf8Initials(std::string_view text) {
    std::string out;
    size_t i = 0;
    int count = 0;
    while (i < text.size() && count < 2) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c < 0x80u) {
            out.push_back(static_cast<char>(std::toupper(c)));
            ++i;
            ++count;
        } else {
            size_t len = 1;
            if ((c & 0xE0u) == 0xC0u)      len = 2;
            else if ((c & 0xF0u) == 0xE0u) len = 3;
            else if ((c & 0xF8u) == 0xF0u) len = 4;
            else { ++i; continue; }
            if (i + len > text.size()) break;
            out.append(text.data() + i, len);
            i += len;
            ++count;
        }
    }
    return out;
}

// Delicate translucent top-edge white specular highlight strip hugging the top rounded curve
void drawTopSpecularHighlight(nxui::Renderer& ren, const nxui::Rect& r, float radius,
                              float alpha, float thickness = 2.2f) {
    if (r.width < 12.f || r.height < 8.f || alpha <= 0.005f) return;
    const float rad = std::min(radius, std::min(r.width, r.height) * 0.5f);
    const float dy  = std::min(2.0f, r.height * 0.18f);
    const float th  = std::min(thickness, std::max(1.f, r.height * 0.16f));
    float insetX = 3.f;
    if (rad > dy) {
        const float under = std::max(0.f, 2.f * rad * dy - dy * dy);
        insetX = (rad - std::sqrt(under)) + 2.5f;
    } else {
        insetX = rad + 2.f;
    }
    const float stripW = r.width - insetX * 2.f;
    if (stripW < 8.f) return;
    ren.drawRoundedRect({r.x + insetX, r.y + dy, stripW, th},
                        nxui::Color(1.f, 1.f, 1.f, std::clamp(alpha, 0.f, 1.f)),
                        th * 0.5f);
}

// Mode-aware top specular helper: very subtle on Frosted Glass (<= 0.14) and Light porcelain
// cards (<= 0.35), and NEVER drawn on Dark Mode (avoids stray white horizontal lines on dark pills/tiles).
void drawSurfaceTopSpecular(nxui::Renderer& ren, const nxui::Rect& r, float radius,
                            const ChrysalisPalette& pal,
                            float lightAlpha = 0.30f, float glassAlpha = 0.12f,
                            float thickness = 1.6f) {
    if (pal.useLiquidGlass) {
        drawTopSpecularHighlight(ren, r, radius, std::min(glassAlpha, 0.14f), thickness);
    } else if (!pal.isDark) {
        drawTopSpecularHighlight(ren, r, radius, std::min(lightAlpha, 0.35f), thickness);
    }
}

std::string toUpperAscii(const std::string& in) {
    std::string out = in;
    for (char& ch : out) {
        const unsigned char u = static_cast<unsigned char>(ch);
        if (u < 128u) ch = static_cast<char>(std::toupper(u));
    }
    return out;
}

struct PlatformBadgeStyle {
    std::string label;
    nxui::Color color;
};

PlatformBadgeStyle resolvePlatformBadge(const std::string& platformTag,
                                        bool isHomebrew, bool isRetro) {
    std::string up;
    up.reserve(platformTag.size());
    for (char ch : platformTag) {
        const unsigned char u = static_cast<unsigned char>(ch);
        if (u >= 'a' && u <= 'z') up.push_back(static_cast<char>(u - 'a' + 'A'));
        else if ((u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9')) up.push_back(static_cast<char>(u));
    }

    if (isHomebrew || up == "HB" || up == "HOMEBREW" || up == "NRO") {
        return {"HB", nxui::Color(0x1EC98EFFu)};
    }
    if (up == "3DS" || up == "NINTENDO3DS" || up == "N3DS" || up == "CITRA") {
        return {"3DS", nxui::Color(0x16B8B0FFu)};
    }
    if (up == "DS" || up == "NDS" || up == "NINTENDODS" || up == "DSI") {
        return {"DS", nxui::Color(0xF26B5BFFu)};
    }
    if (up == "GC" || up == "GCN" || up == "GAMECUBE" || up == "NGC") {
        return {"GC", nxui::Color(0x5B5CE6FFu)};
    }
    if (up == "WII" || up == "WIIU") {
        return {up == "WIIU" ? "WIIU" : "WII", nxui::Color(0x5B5CE6FFu)};
    }
    if (up == "GBA" || up == "GAMEBOYADVANCE") {
        return {"GBA", nxui::Color(0xE69620FFu)};
    }
    if (up == "GBC" || up == "GAMEBOYCOLOR") {
        return {"GBC", nxui::Color(0xE69620FFu)};
    }
    if (up == "GB" || up == "GAMEBOY") {
        return {"GB", nxui::Color(0xE69620FFu)};
    }
    if (up == "SNES" || up == "SFC" || up == "SUPERNINTENDO" || up == "SUPERNES") {
        return {"SNES", nxui::Color(0x8C5AE8FFu)};
    }
    if (up == "N64" || up == "NINTENDO64") {
        return {"N64", nxui::Color(0x8C5AE8FFu)};
    }
    if (up == "NES" || up == "FC" || up == "FAMICOM" || up == "NINTENDOENTERTAINMENTSYSTEM") {
        return {"NES", nxui::Color(0x8C5AE8FFu)};
    }
    if (up == "PS2" || up == "PLAYSTATION2") {
        return {"PS2", nxui::Color(0x4C6CA8FFu)};
    }
    if (up == "PSP" || up == "PLAYSTATIONPORTABLE") {
        return {"PSP", nxui::Color(0x4C6CA8FFu)};
    }
    if (up == "PS1" || up == "PSX" || up == "PLAYSTATION") {
        return {"PS1", nxui::Color(0x4C6CA8FFu)};
    }
    if (up == "DC" || up == "DREAMCAST") {
        return {"DC", nxui::Color(0x358AE6FFu)};
    }
    if (up == "GEN" || up == "GENESIS" || up == "MD" || up == "MEGADRIVE" || up == "SEGA") {
        return {"MD", nxui::Color(0x358AE6FFu)};
    }
    if (up == "NS" || up == "SWITCH" || up == "NINTENDOSWITCH" || up == "NX" ||
        (!isRetro && up.empty())) {
        return {"NS", nxui::Color(0xE63B4CFFu)};
    }
    if (isRetro) {
        std::string tag = up.empty() ? "RET" : up.substr(0, std::min<size_t>(up.size(), 4));
        return {tag, nxui::Color(0x8C5AE8FFu)};
    }
    std::string tag = up.substr(0, std::min<size_t>(up.size(), 4));
    return {tag.empty() ? "NS" : tag, nxui::Color(0xE63B4CFFu)};
}

struct StatusBadgeMetrics {
    const char* label = "";
    nxui::Color bg{};
    nxui::Color border{};
    float width = 0.f;
    float height = 0.f;
    float scale = 1.f;
    nxui::Vec2 textSz{};
};

bool resolveStatusBadge(nxui::Font& font, uint8_t status, bool compact, StatusBadgeMetrics& out) {
    switch (status) {
        case 1: // Playing
            out.label  = compact ? "PLAY" : "Playing";
            out.bg     = nxui::Color(0x12BD96FFu);
            out.border = nxui::Color(0xA6FFE888u);
            break;
        case 2: // Backlog
            out.label  = compact ? "LOG" : "Backlog";
            out.bg     = nxui::Color(0xE28B1AFFu);
            out.border = nxui::Color(0xFFE0A888u);
            break;
        case 3: // Beaten
            out.label  = compact ? "BEAT" : "Beaten";
            out.bg     = nxui::Color(0x22B862FFu);
            out.border = nxui::Color(0xAEFFD088u);
            break;
        case 4: // 100%
            out.label  = "100%";
            out.bg     = nxui::Color(0xD8980EFFu);
            out.border = nxui::Color(0xFFE680C0u);
            break;
        case 5: // Dropped
            out.label  = compact ? "DROP" : "Dropped";
            out.bg     = nxui::Color(0xC45B6AFFu);
            out.border = nxui::Color(0xFFB8C277u);
            break;
        default:
            return false;
    }
    out.height = compact ? 18.f : 22.f;
    out.textSz = font.valid() ? font.measure(out.label) : nxui::Vec2{28.f, 11.f};
    const float maxTextH = compact ? 12.f : 14.5f;
    out.scale = (out.textSz.y > maxTextH && out.textSz.y > 1.f) ? (maxTextH / out.textSz.y) : 1.f;
    const float dotSpace = compact ? 0.f : 10.f;
    const float padX = compact ? 6.5f : 9.f;
    out.width = std::max(compact ? 32.f : 56.f, out.textSz.x * out.scale + dotSpace + padX * 2.f);
    return true;
}
} // namespace

std::string utf8(uint32_t cp) {
    std::string out;
    if (cp == 0) return out;
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
    return out;
}

void drawGlyphCentered(nxui::Renderer& ren, nxui::Font& font, uint32_t cp,
                       nxui::Vec2 center, const nxui::Color& color, float pxSize) {
    if (!font.valid() || cp == 0 || pxSize < 4.f) return;
    auto& gc = glyphCache();
    const uint64_t key = (static_cast<uint64_t>(font.revision() & 0xFFFFu) << 48)
                       | (static_cast<uint64_t>(static_cast<uint32_t>(font.ptSize()) & 0xFFFFu) << 32)
                       | static_cast<uint64_t>(cp);
    auto it = gc.find(key);
    if (it == gc.end()) {
        if (gc.size() > 256) gc.clear();
        std::string s = utf8(cp);
        nxui::Vec2 sz = font.measure(s);
        it = gc.emplace(key, CachedGlyph{std::move(s), sz}).first;
    }
    const nxui::Vec2 sz = it->second.sz;
    if (sz.x < 1.f || sz.y < 1.f) return;
    float sc = std::clamp(pxSize / sz.y, 0.25f, 3.0f);
    ren.drawText(it->second.utf8Str, {center.x - sz.x * sc * 0.5f, center.y - sz.y * sc * 0.5f},
                 &font, color, sc);
}

const std::string& ellipsize(std::string_view text, nxui::Font& font, float maxWidth) {
    static const std::string kEmpty;
    if (text.empty()) return kEmpty;

    auto& ec = ellipsizeCache();
    const uint64_t fontRev = font.revision();
    const int ptSize = font.ptSize();
    const int maxWi = static_cast<int>(maxWidth);
    const bool bypass = (!font.valid() || maxWidth <= 8.f);
    const uint64_t h = hashEllipsizeKey(bypass ? ~0ULL : fontRev, ptSize, bypass ? -1 : maxWi, text);

    auto it = ec.index.find(h);
    if (it != ec.index.end()) {
        const auto& slot = ec.ring[it->second];
        if (slot.valid && slot.ptSize == ptSize &&
            slot.maxW == (bypass ? -1 : maxWi) &&
            slot.fontRev == (bypass ? ~0ULL : fontRev) &&
            slot.input == text) {
            return slot.output;
        }
    }

    std::string inputStr(text);
    std::string out;
    if (bypass || font.measure(inputStr).x <= maxWidth) {
        out = inputStr;
    } else {
        out = inputStr;
        bool fitted = false;
        while (out.size() > 1) {
            // Pop one complete UTF-8 codepoint cleanly (continuations + lead byte)
            while (!out.empty() && (static_cast<unsigned char>(out.back()) & 0xC0) == 0x80)
                out.pop_back();
            if (!out.empty())
                out.pop_back();
            while (!out.empty() && out.back() == ' ')
                out.pop_back();
            std::string cand = out + "...";
            if (font.measure(cand).x <= maxWidth) {
                out = std::move(cand);
                fitted = true;
                break;
            }
        }
        if (!fitted) out = "...";
    }

    const uint16_t slotIdx = static_cast<uint16_t>(ec.cursor++ & (EllipsizeCache::kSlots - 1));
    auto& slot = ec.ring[slotIdx];
    if (slot.valid) {
        auto oldIt = ec.index.find(slot.hash);
        if (oldIt != ec.index.end() && oldIt->second == slotIdx) {
            ec.index.erase(oldIt);
        }
    }
    slot.hash = h;
    slot.fontRev = bypass ? ~0ULL : fontRev;
    slot.ptSize = ptSize;
    slot.maxW = bypass ? -1 : maxWi;
    slot.valid = true;
    slot.input = std::move(inputStr);
    slot.output = std::move(out);
    ec.index[h] = slotIdx;
    return slot.output;
}

std::vector<std::string> wrapLines(const std::string& text, nxui::Font& font,
                                   float maxWidth, int maxLines) {
    std::vector<std::string> lines;
    if (text.empty() || maxLines <= 0) return lines;

    bool truncated = false;
    size_t pos = 0;
    while (pos < text.size() && static_cast<int>(lines.size()) < maxLines) {
        if (text[pos] == '\n') {
            lines.push_back("");
            ++pos;
            continue;
        }
        size_t nl = text.find('\n', pos);
        std::string para = (nl == std::string::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
        pos = (nl == std::string::npos) ? text.size() : (nl + 1);

        std::string cur;
        size_t i = 0;
        while (i < para.size() && static_cast<int>(lines.size()) < maxLines) {
            while (i < para.size() && para[i] == ' ') ++i;
            size_t j = i;
            while (j < para.size() && para[j] != ' ') ++j;
            if (i == j) break;
            std::string word = para.substr(i, j - i);
            i = j;

            std::string cand = cur.empty() ? word : (cur + " " + word);
            if (font.measure(cand).x <= maxWidth) {
                cur = std::move(cand);
            } else {
                if (!cur.empty()) {
                    lines.push_back(cur);
                    cur = word;
                } else {
                    lines.push_back(ellipsize(word, font, maxWidth));
                    cur.clear();
                }
            }
        }
        if (!cur.empty()) {
            if (static_cast<int>(lines.size()) < maxLines) {
                lines.push_back(cur);
            } else {
                truncated = true;
            }
        }
        while (i < para.size() && para[i] == ' ') ++i;
        if (i < para.size()) truncated = true;
    }
    if (pos < text.size()) truncated = true;
    if (!lines.empty() && truncated) {
        const std::string& last = lines.back();
        const bool hasEll = (last.size() >= 3 && last.compare(last.size() - 3, 3, "...") == 0);
        lines.back() = hasEll ? ellipsize(last, font, maxWidth)
                              : ellipsize(last + "...", font, maxWidth);
    }
    return lines;
}

void drawShadow(nxui::Renderer& ren, const nxui::Rect& r, float radius, float alpha) {
    ren.drawRoundedRect({r.x - 2.f, r.y + 6.5f, r.width + 4.f, r.height + 2.f},
                        nxui::Color(0.f, 0.f, 0.f, alpha * 0.44f), radius + 3.f);
    ren.drawRoundedRect({r.x, r.y + 2.5f, r.width, r.height},
                        nxui::Color(0.f, 0.f, 0.f, alpha * 0.72f), radius + 1.f);
}

void drawSurface(nxui::Renderer& ren, const nxui::Rect& r, float radius,
                 const ChrysalisPalette& pal, int glassTarget,
                 const nxui::Color* overrideBg) {
    drawShadow(ren, r, radius, pal.isDark ? 0.28f : 0.13f);

    if (pal.useLiquidGlass && glassTarget >= 0 && !overrideBg) {
        auto& gs = ren.liquidGlassSettings();
        gs.blurIntensity = pal.glassBlur;
        gs.refractionIntensity = 0.055f;
        gs.glowIntensity = 0.18f;
        gs.opacityMultiplier = 0.34f;
        ren.drawLiquidGlass(glassTarget, r, radius, pal.surfacePill, pal.glassOpacity, 0.15f);
        ren.drawRoundedRect(r, pal.surfacePill.withAlpha(pal.surfacePill.a * 0.52f), radius);
        drawTopSpecularHighlight(ren, r, radius, 0.12f, 1.6f);
        ren.drawRoundedRectOutline(r, pal.surfacePillBorder, radius, 1.3f);
        return;
    }

    const nxui::Color bg = overrideBg ? *overrideBg : pal.surfacePill;
    ren.drawRoundedRect(r, bg, radius);
    // Subtle top specular bevel on Light porcelain / Frosted Glass only (never Dark Mode)
    drawSurfaceTopSpecular(ren, r, radius, pal, 0.32f, 0.12f, 1.6f);
    if (!pal.isDark && r.width >= 24.f && r.height >= 20.f) {
        ren.drawRoundedRectOutline(r.shrunk(1.f), nxui::Color(1.f, 1.f, 1.f, 0.48f),
                                   std::max(0.f, radius - 1.f), 1.f);
    }
    ren.drawRoundedRectOutline(r, pal.surfacePillBorder, radius, 1.1f);
}

void drawMintGlowRing(nxui::Renderer& ren, const nxui::Rect& r, float radius,
                      float pulseTime, const ChrysalisPalette& pal) {
    const float breath = 0.85f + 0.15f * std::sin(pulseTime * 3.8f);
    // Multi-layer soft Chrysalis mint bloom
    ren.drawRoundedRectOutline(r.expanded(7.f), pal.accentMint.withAlpha(0.14f * breath), radius + 7.f, 5.f);
    ren.drawRoundedRectOutline(r.expanded(4.f), pal.accentMint.withAlpha(0.32f * breath), radius + 4.f, 4.f);
    ren.drawRoundedRectOutline(r.expanded(1.5f), pal.accentMint, radius + 1.5f, 4.5f);
}

void drawMoveChargeRing(nxui::Renderer& ren, const nxui::Rect& r, float radius, float progress) {
    const float t = std::clamp(progress, 0.f, 1.f);
    if (t <= 0.01f) return;
    const nxui::Color gold(0xFFB830FFu);
    ren.drawRoundedRectOutline(r.expanded(5.f * t), gold.withAlpha(0.28f * t), radius + 5.f * t, 4.f);
    ren.drawRoundedRectOutline(r.expanded(2.f), gold.withAlpha(0.88f * t), radius + 2.f, 4.5f);
}

void drawMoveTileOverlay(nxui::Renderer& ren, const nxui::Rect& r, float radius,
                         float pulseTime, int slotNumber,
                         bool canLeft, bool canRight, bool canUp, bool canDown,
                         ChrysalisFonts& fonts) {
    const float breath = 0.82f + 0.18f * std::sin(pulseTime * 6.2f);
    const float nudge  = 2.2f * std::sin(pulseTime * 6.2f);
    const nxui::Color gold(0xFFB830FFu);

    // Multi-layer warm amber-gold pickup glow
    ren.drawRoundedRectOutline(r.expanded(8.f), gold.withAlpha(0.18f * breath), radius + 8.f, 5.5f);
    ren.drawRoundedRectOutline(r.expanded(4.5f), gold.withAlpha(0.42f * breath), radius + 4.5f, 4.5f);
    ren.drawRoundedRectOutline(r.expanded(1.5f), gold, radius + 1.5f, 4.5f);

    // Top-center floating "#N" move pill badge
    const std::string badgeTxt = "#" + std::to_string(slotNumber);
    const nxui::Vec2 tsz = fonts.micro.measure(badgeTxt);
    const float bw = std::max(46.f, tsz.x + 28.f);
    const float bh = 22.f;
    const nxui::Rect badge{r.center().x - bw * 0.5f, r.y - 11.f, bw, bh};
    ren.drawRoundedRect(badge, nxui::Color(0x181B22EBu), bh * 0.5f);
    ren.drawRoundedRectOutline(badge, gold, bh * 0.5f, 1.6f);
    drawGlyphCentered(ren, fonts.icons, icon::kMove, {badge.x + 12.f, badge.center().y}, gold, 13.f);
    ren.drawText(badgeTxt, {badge.x + 21.f, badge.center().y - tsz.y * 0.5f - 0.5f},
                 &fonts.micro, nxui::Color::white());

    // Pulsing directional arrow pips around the floating tile
    auto drawArrowPip = [&](nxui::Vec2 c, uint32_t cp) {
        ren.drawCircle(c, 12.f, nxui::Color(0x161A22DCu));
        ren.drawRoundedRectOutline({c.x - 12.f, c.y - 12.f, 24.f, 24.f}, gold.withAlpha(0.9f), 12.f, 1.5f);
        drawGlyphCentered(ren, fonts.icons, cp, c, gold, 18.f);
    };
    if (canLeft)  drawArrowPip({r.x - 12.f - nudge, r.center().y}, icon::kChevronLeft);
    if (canRight) drawArrowPip({r.right() + 12.f + nudge, r.center().y}, icon::kChevron);
    if (canUp)    drawArrowPip({r.center().x, r.y - 23.f - nudge}, icon::kChevronUp);
    if (canDown)  drawArrowPip({r.center().x, r.bottom() + 13.f + nudge}, icon::kChevronDown);
}

void drawTextureCoverRounded(nxui::Renderer& ren, const nxui::Texture* tex,
                             const nxui::Rect& dest, float radius,
                             const nxui::Color& tint) {
    if (!tex || !tex->valid() || dest.width <= 0.f || dest.height <= 0.f) return;
    const float tw = static_cast<float>(tex->width());
    const float th = static_cast<float>(tex->height());
    if (tw <= 0.f || th <= 0.f) return;

    const float srcAspect = tw / th;
    const float dstAspect = dest.width / dest.height;

    nxui::Rect src{0.f, 0.f, tw, th};
    if (srcAspect > dstAspect) {
        const float cropW = th * dstAspect;
        src.x = (tw - cropW) * 0.5f;
        src.width = cropW;
    } else {
        const float cropH = tw / dstAspect;
        src.y = (th - cropH) * 0.5f;
        src.height = cropH;
    }
    if (radius > 0.f)
        ren.drawTextureSubRounded(tex, src, dest, radius, tint);
    else
        ren.drawTextureSub(tex, src, dest, tint);
}

void drawTextureCoverRoundedCropped(nxui::Renderer& ren, const nxui::Texture* tex,
                                    const nxui::Rect& dest, float radius,
                                    const HeroCrop& crop,
                                    const nxui::Color& tint) {
    if (!tex || !tex->valid() || dest.width <= 0.f || dest.height <= 0.f) return;
    const float tw = static_cast<float>(tex->width());
    const float th = static_cast<float>(tex->height());
    if (tw <= 0.f || th <= 0.f) return;

    const float srcAspect = tw / th;
    const float dstAspect = dest.width / dest.height;

    float baseW = tw, baseH = th;
    if (srcAspect > dstAspect) baseW = th * dstAspect;
    else baseH = tw / dstAspect;

    const float zoom = std::clamp(crop.zoom, 1.0f, 1.8f);
    const float cropW = baseW / zoom;
    const float cropH = baseH / zoom;
    const float cx = tw * 0.5f + std::clamp(crop.panX, -0.4f, 0.4f) * tw;
    const float cy = th * 0.5f + std::clamp(crop.panY, -0.4f, 0.4f) * th;

    nxui::Rect src{};
    src.width  = std::clamp(cropW, 1.f, tw);
    src.height = std::clamp(cropH, 1.f, th);
    src.x = std::clamp(cx - src.width * 0.5f, 0.f, std::max(0.f, tw - src.width));
    src.y = std::clamp(cy - src.height * 0.5f, 0.f, std::max(0.f, th - src.height));

    if (radius > 0.f)
        ren.drawTextureSubRounded(tex, src, dest, radius, tint);
    else
        ren.drawTextureSub(tex, src, dest, tint);
}

void drawTextureContain(nxui::Renderer& ren, const nxui::Texture* tex,
                        const nxui::Rect& bounds, bool alignLeft,
                        const nxui::Color& tint) {
    if (!tex || !tex->valid() || bounds.width <= 0.f || bounds.height <= 0.f) return;
    const float tw = static_cast<float>(tex->width());
    const float th = static_cast<float>(tex->height());
    if (tw <= 0.f || th <= 0.f) return;

    const float scale = std::min(bounds.width / tw, bounds.height / th);
    const float dw = tw * scale;
    const float dh = th * scale;
    const float dx = alignLeft ? bounds.x : (bounds.x + (bounds.width - dw) * 0.5f);
    const float dy = bounds.y + (bounds.height - dh) * 0.5f;
    ren.drawTexture(tex, {dx, dy, dw, dh}, tint);
}

void drawChrysalisPatternBg(nxui::Renderer& ren, const ChrysalisPalette& pal, float time) {
    ren.drawGradientRect({0.f, 0.f, 1280.f, 720.f}, pal.bgTop, pal.bgBottom);

    // Subtle Chrysalis signature geometric tiles drifting gently (24 tiles vs 77 = 70% less GPU overdraw!)
    const nxui::Color tileCol = pal.isDark
        ? pal.accentMint.withAlpha(0.045f)
        : pal.accentMint.withAlpha(0.08f);
    const float drift = std::fmod(time * 8.f, 240.f);
    for (int row = 0; row < 4; ++row) {
        for (int col = -1; col < 6; ++col) {
            float x = col * 240.f + (row % 2) * 120.f + drift - 120.f;
            float y = row * 195.f + 18.f;
            ren.drawRoundedRect({x, y, 148.f, 122.f}, tileCol, 28.f);
        }
    }
}

void drawSnapshotsGinghamBg(nxui::Renderer& ren, bool isDark) {
    // Iconic Chrysalis Snapshots pastel pink gingham (Light) or deep sakura charcoal (Dark)
    const nxui::Color base   = isDark ? nxui::Color(0x221922FFu) : nxui::Color(0xF6F1F4FFu);
    const nxui::Color stripe = isDark ? nxui::Color(0x5A2A4066u) : nxui::Color(0xFF9EB948u);
    const nxui::Color leftBg = isDark ? nxui::Color(0x191B22FFu) : nxui::Color(0xEDF0F5FFu);

    ren.drawRect({0.f, 0.f, 1280.f, 720.f}, base);

    // Checkered pink bands on right 72%
    const float cell = 84.f;
    for (float x = 320.f; x < 1280.f; x += cell * 2.f) {
        ren.drawRect({x, 0.f, cell, 720.f}, stripe);
    }
    for (float y = 0.f; y < 720.f; y += cell * 2.f) {
        ren.drawRect({320.f, y, 960.f, cell}, stripe);
    }

    // Crisp angled left panel (exact snapshots aesthetic!)
    ren.drawRect({0.f, 0.f, 340.f, 720.f}, leftBg);
    ren.drawTriangle({340.f, 0.f}, {445.f, 720.f}, {340.f, 720.f}, leftBg);
}

float drawStatPill(nxui::Renderer& ren, float x, float y, float height,
                   const nxui::Color& bgColor, uint32_t glyphCp,
                   const std::string& text, ChrysalisFonts& fonts) {
    const float padL = 12.f;
    const float padR = 14.f;
    const float iconW = glyphCp ? 20.f : 0.f;
    const float gap = glyphCp ? 6.f : 0.f;
    const nxui::Vec2 tSz = fonts.small.measure(text);
    const float w = padL + iconW + gap + tSz.x + padR;
    const float rad = height * 0.5f;

    drawShadow(ren, {x, y, w, height}, rad, 0.18f);
    ren.drawRoundedRect({x, y, w, height}, bgColor, rad);
    ren.drawRoundedRectOutline({x, y, w, height}, nxui::Color(1.f, 1.f, 1.f, 0.28f), rad, 1.f);

    if (glyphCp) {
        drawGlyphCentered(ren, fonts.icons, glyphCp,
                          {x + padL + iconW * 0.5f, y + height * 0.5f},
                          nxui::Color::white(), 18.f);
    }
    ren.drawText(text, {x + padL + iconW + gap, y + (height - tSz.y) * 0.5f - 1.f},
                 &fonts.small, nxui::Color::white());
    return w;
}

float drawButtonChip(nxui::Renderer& ren, float x, float centerY,
                     const std::string& label, const ChrysalisPalette& pal, ChrysalisFonts& fonts) {
    nxui::Vec2 sz = fonts.micro.measure(label);
    const float w = std::max(24.f, sz.x + 12.f);
    const float h = 20.f;
    const float y = centerY - h * 0.5f;
    ren.drawRoundedRect({x, y, w, h}, pal.btnBadgeBg, 7.f);
    ren.drawText(label, {x + (w - sz.x) * 0.5f, y + (h - sz.y) * 0.5f - 0.5f},
                 &fonts.micro, pal.btnBadgeText);
    return w;
}

void drawChrysalisFolder(nxui::Renderer& ren, const nxui::Rect& r,
                      const LibraryEntry& entry, bool focused, float pulseTime,
                      const ChrysalisPalette& pal, ChrysalisFonts& fonts, int glassTarget,
                      const std::vector<const nxui::Texture*>& peekIcons) {
    (void)glassTarget;
    const float rad = std::min(pal.tileRadius, r.width * 0.22f);

    if (focused) {
        drawMintGlowRing(ren, r, rad, pulseTime, pal);
    } else {
        drawShadow(ren, r, rad, pal.isDark ? 0.30f : 0.16f);
    }

    // Back folder tab sticking up on top-left (exact Chrysalis preview1.webp / glassgrid.png!)
    const float tabH = r.height * 0.22f;
    const float tabW = r.width * 0.44f;
    const nxui::Color tabColor = entry.folderColorTop.lighter(1.12f);
    const nxui::Rect tabRect{r.x + 1.f, r.y, tabW, tabH + rad};
    ren.drawRoundedRect(tabRect, tabColor, rad * 0.65f);
    drawSurfaceTopSpecular(ren, {tabRect.x, tabRect.y, tabRect.width, tabH},
                           rad * 0.65f, pal, 0.26f, 0.12f, 1.5f);

    // Main folder body slightly lower than tab top
    const float bodyY = r.y + r.height * 0.11f;
    const float bodyH = r.height - r.height * 0.11f;
    const nxui::Rect body{r.x, bodyY, r.width, bodyH};

    // Subtle pastel-to-rich vertical gradient inside squircle
    ren.drawRoundedRect(body, entry.folderColorTop, rad);
    ren.drawRoundedRect({body.x, body.y + body.height * 0.48f, body.width, body.height * 0.52f},
                        entry.folderColorBot.withAlpha(0.55f), rad);
    // Subtle top specular highlight on Light/Glass only + soft inner bevel
    drawSurfaceTopSpecular(ren, body, rad, pal, 0.28f, 0.14f, 1.6f);
    ren.drawRoundedRectOutline(body.shrunk(1.f), nxui::Color(1.f, 1.f, 1.f, 0.38f),
                               std::max(4.f, rad - 1.f), 1.5f);

    // Collect up to 4 valid mini-thumbnail textures for Wii U / 3DS 2x2 folder peek
    const nxui::Texture* validPeek[4] = {};
    int peekCount = 0;
    for (const nxui::Texture* tex : peekIcons) {
        if (tex && tex->valid()) {
            validPeek[peekCount++] = tex;
            if (peekCount >= 4) break;
        }
    }

    if (peekCount > 0) {
        // Recessed frosted pocket housing 2x2 mini rounded thumbnails
        const float insetX   = std::max(7.f, body.width * 0.085f);
        const float insetTop = std::max(7.f, body.height * 0.095f);
        const float insetBot = std::max(7.f, body.height * 0.095f);
        const nxui::Rect pocket{
            body.x + insetX, body.y + insetTop,
            std::max(16.f, body.width - insetX * 2.f),
            std::max(16.f, body.height - insetTop - insetBot)
        };
        const float pocketRad = std::max(6.f, rad * 0.58f);
        ren.drawRoundedRect(pocket, nxui::Color(0.05f, 0.08f, 0.12f, 0.24f), pocketRad);
        ren.drawRoundedRectOutline(pocket, nxui::Color(1.f, 1.f, 1.f, 0.30f), pocketRad, 1.f);

        const float pad = std::max(4.f, pocket.width * 0.055f);
        const float gap = std::max(4.f, pocket.width * 0.055f);
        const float cellSize = std::max(8.f, std::min(
            (pocket.width - pad * 2.f - gap) * 0.5f,
            (pocket.height - pad * 2.f - gap) * 0.5f));
        const float gridSpan = cellSize * 2.f + gap;
        const float gx0 = pocket.center().x - gridSpan * 0.5f;
        const float gy0 = pocket.center().y - gridSpan * 0.5f;
        const float miniRad = std::max(4.f, cellSize * 0.22f);

        for (int i = 0; i < 4; ++i) {
            const int col = i % 2;
            const int row = i / 2;
            const nxui::Rect cell{
                gx0 + static_cast<float>(col) * (cellSize + gap),
                gy0 + static_cast<float>(row) * (cellSize + gap),
                cellSize, cellSize
            };
            if (i < peekCount) {
                ren.drawRoundedRect({cell.x, cell.y + 1.5f, cell.width, cell.height},
                                    nxui::Color(0.f, 0.f, 0.f, 0.24f), miniRad);
                drawTextureCoverRounded(ren, validPeek[i], cell, miniRad);
                ren.drawRoundedRectOutline(cell, nxui::Color(1.f, 1.f, 1.f, 0.36f), miniRad, 1.f);
            } else {
                ren.drawRoundedRect(cell, nxui::Color(1.f, 1.f, 1.f, 0.11f), miniRad);
                ren.drawRoundedRectOutline(cell, nxui::Color(1.f, 1.f, 1.f, 0.18f), miniRad, 0.9f);
            }
        }

        // Sleek bottom-right mini folder-glyph + item-count badge pill
        const bool hasCount = entry.folderItemCount > 0;
        const std::string cnt = hasCount ? std::to_string(entry.folderItemCount) : "";
        const nxui::Vec2 cSz = hasCount ? fonts.micro.measure(cnt) : nxui::Vec2{0.f, 0.f};
        const float bh = 21.f;
        const float bw = hasCount ? std::max(38.f, 22.f + cSz.x + 8.f) : 22.f;
        const nxui::Rect pill{body.right() - bw - 6.f, body.bottom() - bh - 6.f, bw, bh};
        ren.drawRoundedRect({pill.x, pill.y + 1.5f, pill.width, pill.height},
                            nxui::Color(0.f, 0.f, 0.f, 0.30f), bh * 0.5f);
        ren.drawRoundedRect(pill, nxui::Color(0x101520DCu), bh * 0.5f);
        ren.drawRoundedRectOutline(pill, nxui::Color(1.f, 1.f, 1.f, 0.38f), bh * 0.5f, 1.1f);
        if (hasCount) {
            drawGlyphCentered(ren, fonts.icons, entry.folderGlyphCp,
                              {pill.x + 11.5f, pill.center().y}, nxui::Color::white(), 13.f);
            ren.drawText(cnt, {pill.x + 20.5f, pill.center().y - cSz.y * 0.5f - 0.5f},
                         &fonts.micro, nxui::Color::white());
        } else {
            drawGlyphCentered(ren, fonts.icons, entry.folderGlyphCp,
                              pill.center(), nxui::Color::white(), 13.f);
        }
        return;
    }

    // Classic fallback: centered crisp white vector glyph
    drawGlyphCentered(ren, fonts.icons, entry.folderGlyphCp,
                      {body.center().x, body.center().y - 3.f},
                      nxui::Color::white(), r.width * 0.44f);

    // Tiny subtle item count chip at bottom-right
    if (entry.folderItemCount > 0) {
        std::string cnt = std::to_string(entry.folderItemCount);
        nxui::Vec2 cSz = fonts.micro.measure(cnt);
        const float cw = std::max(22.f, cSz.x + 10.f);
        const float ch = 19.f;
        const nxui::Rect chip{body.right() - cw - 8.f, body.bottom() - ch - 7.f, cw, ch};
        ren.drawRoundedRect(chip, nxui::Color(0.f, 0.f, 0.f, 0.28f), ch * 0.5f);
        ren.drawText(cnt, {chip.x + (cw - cSz.x) * 0.5f, chip.y + (ch - cSz.y) * 0.5f - 0.5f},
                     &fonts.micro, nxui::Color::white());
    }
}

void drawChrysalisGameTile(nxui::Renderer& ren, const nxui::Rect& r,
                        const LibraryEntry& entry, bool focused, float pulseTime,
                        const ChrysalisPalette& pal, ChrysalisFonts& fonts,
                        bool isFavorite, int glassTarget,
                        bool isPlaying, bool showGiftWrap,
                        bool showPlatformBadge, uint8_t gameStatus) {
    const float rad = std::min(pal.tileRadius, r.width * 0.22f);

    if (focused) {
        drawMintGlowRing(ren, r, rad, pulseTime, pal);
    } else {
        drawShadow(ren, r, rad, pal.isDark ? 0.30f : 0.16f);
    }

    // Outer Chrysalis bezel frame (porcelain white in Light, dark slate in Dark, frosted glass in Glass mode)
    if (pal.useLiquidGlass && glassTarget >= 0) {
        ren.drawLiquidGlass(glassTarget, r, rad, pal.tileFrame, 0.72f, 0.1f);
        drawTopSpecularHighlight(ren, r, rad, 0.12f, 1.6f);
        ren.drawRoundedRectOutline(r, nxui::Color(1.f, 1.f, 1.f, 0.36f), rad, 1.3f);
    } else {
        ren.drawRoundedRect(r, pal.tileFrame, rad);
        drawSurfaceTopSpecular(ren, r, rad, pal, 0.32f, 0.12f, 1.6f);
        ren.drawRoundedRectOutline(r, pal.surfacePillBorder, rad, 1.f);
    }

    const float pad = std::max(4.f, r.width * 0.045f);
    const nxui::Rect inner = r.shrunk(pad);
    const float innerRad = std::max(6.f, rad - pad * 0.7f);

    if (showGiftWrap) {
        // 3DS-inspired Chrysalis mint gift wrap for newly installed software!
        ren.drawRoundedRect(inner, pal.isDark ? nxui::Color(0x222938FFu) : nxui::Color(0xF5F8FCFFu), innerRad);
        const float ribW = std::max(12.f, inner.width * 0.16f);
        ren.drawRect({inner.center().x - ribW * 0.5f, inner.y, ribW, inner.height}, pal.accentMint);
        ren.drawRect({inner.x, inner.center().y - ribW * 0.5f, inner.width, ribW}, pal.accentMint);
        const float badgeR = std::max(18.f, inner.width * 0.20f);
        ren.drawCircle(inner.center(), badgeR, nxui::Color::white());
        ren.drawRoundedRectOutline({inner.center().x - badgeR, inner.center().y - badgeR, badgeR * 2.f, badgeR * 2.f},
                                   pal.accentMint, badgeR, 2.2f);
        drawGlyphCentered(ren, fonts.icons, icon::kGift, inner.center(), pal.accentMint, badgeR * 1.15f);
        return;
    }

    if (entry.iconTex && entry.iconTex->valid()) {
        drawTextureCoverRounded(ren, entry.iconTex.get(), inner, innerRad);
    } else {
        // Sleek colored fallback tile with bold initials
        uint32_t hash = 2166136261u;
        for (char c : entry.title) hash = (hash ^ static_cast<uint8_t>(c)) * 16777619u;
        float hue = static_cast<float>(hash % 360) / 360.f;
        nxui::Color bg = nxui::Color::fromHSL(hue, 0.52f, pal.isDark ? 0.34f : 0.54f, 1.f);
        ren.drawRoundedRect(inner, bg, innerRad);

        const std::string init = utf8Initials(entry.title);
        nxui::Vec2 sz = fonts.heading.measure(init);
        ren.drawText(init, {inner.center().x - sz.x * 0.5f, inner.center().y - sz.y * 0.5f},
                     &fonts.heading, nxui::Color::white());
    }

    // Subtle hairline separation around icon artwork (never draw flat white bars over artwork)
    ren.drawRoundedRectOutline(inner,
                               pal.isDark ? nxui::Color(1.f, 1.f, 1.f, 0.16f) : nxui::Color(0.f, 0.f, 0.f, 0.08f),
                               innerRad, 1.f);

    // Subtle favorite heart pip in top-right corner
    if (isFavorite) {
        const nxui::Vec2 c{inner.right() - 13.f, inner.y + 13.f};
        ren.drawCircle(c, 10.f, nxui::Color(0xFF5A7EFFu));
        drawGlyphCentered(ren, fonts.icons, icon::kFavorite, c, nxui::Color::white(), 12.f);
    }

    // GameCard hot-swap badge in top-left corner (solid accent when inserted, muted when ejected)
    if (entry.isGameCard) {
        const nxui::Rect gc{inner.x + 6.f, inner.y + 6.f, 22.f, 22.f};
        if (entry.gameCardInserted) {
            ren.drawRoundedRect(gc, pal.accentMint, 7.f);
            drawGlyphCentered(ren, fonts.icons, icon::kSdStorage, gc.center(), nxui::Color::white(), 14.f);
        } else {
            ren.drawRoundedRect(gc, nxui::Color(0x161A22CCu), 7.f);
            ren.drawRoundedRectOutline(gc, nxui::Color(0xB8C2D4AAu), 7.f, 1.2f);
            drawGlyphCentered(ren, fonts.icons, icon::kSdStorage, gc.center(), nxui::Color(0xB8C2D4CCu), 13.f);
        }
    }

    // Optional iiSU corner platform micro-badge (non-overlapping with GameCard icon)
    if (showPlatformBadge) {
        const float px = entry.isGameCard ? (inner.x + 31.f) : (inner.x + 6.f);
        const bool isHb = (entry.kind == EntryKind::HomebrewNro);
        const bool isRetro = (entry.kind == EntryKind::TicoRom);
        const std::string& tag = !entry.ticoSystem.empty() ? entry.ticoSystem : entry.platform;
        drawPlatformMicroBadge(ren, fonts.micro, px, inner.y + 6.f, tag, isHb, isRetro);
    }

    // Pulsing accent "PLAYING" pill on currently suspended software, else optional completion status pill
    if (isPlaying) {
        const float pulse = 0.86f + 0.14f * std::sin(pulseTime * 4.2f);
        const float ph = 20.f;
        const float pw = std::min(inner.width - 12.f, 76.f);
        const nxui::Rect pp{inner.center().x - pw * 0.5f, inner.bottom() - ph - 6.f, pw, ph};
        ren.drawRoundedRect(pp, pal.accentMint.withAlpha(pulse), ph * 0.5f);
        nxui::Vec2 psz = fonts.micro.measure("PLAYING");
        ren.drawText("PLAYING", {pp.center().x - psz.x * 0.5f, pp.center().y - psz.y * 0.5f - 0.5f},
                     &fonts.micro, nxui::Color::white());
    } else if (gameStatus >= 1 && gameStatus <= 5) {
        drawGameStatusBadge(ren, fonts.micro, inner.x + 6.f, inner.bottom() - 24.f, gameStatus, true);
    }
}

void drawTopStatusPills(nxui::Renderer& ren, const SystemStatusSnapshot& status,
                        const std::string& profileName, const nxui::Texture* avatar,
                        int totalGames, int raPoints,
                        const ChrysalisPalette& pal, ChrysalisFonts& fonts, int glassTarget,
                        bool discordOnline, int friendsOnline, int unreadDms,
                        bool showSocTemp) {
    // ── Top-Left Profile + Live Discord Social Pill (exact Chrysalis discord_social.png!) ──
    const std::string gamesStr = std::to_string(totalGames);
    const std::string ptsStr   = raPoints > 0 ? std::to_string(raPoints) : "";
    const std::string shortName = ellipsize(profileName, fonts.small, 110.f);
    const std::string onStr  = std::to_string(friendsOnline);
    const std::string dmStr  = std::to_string(unreadDms);

    float lw = 14.f + 26.f + 8.f + 34.f + 10.f;
    if (discordOnline) {
        lw += 20.f + fonts.small.measure(onStr).x + 14.f
            + 20.f + fonts.small.measure(dmStr).x + 14.f;
        if (unreadDms > 0) lw += 10.f;
    } else {
        lw += fonts.small.measure(shortName).x + 14.f
            + 18.f + 4.f + fonts.small.measure(gamesStr).x + 14.f;
        if (!ptsStr.empty())
            lw += 12.f + 18.f + 4.f + fonts.small.measure(ptsStr).x;
    }

    const nxui::Rect leftPill{26.f, 18.f, lw, 46.f};
    drawSurface(ren, leftPill, 23.f, pal, glassTarget);

    float cx = leftPill.x + 12.f;
    const float cy = leftPill.center().y;
    cx += drawButtonChip(ren, cx, cy, "L", pal, fonts) + 8.f;

    // Circular profile/Discord avatar with mint ring (+ online status pip when Discord live)
    const nxui::Rect avRect{cx, cy - 16.f, 32.f, 32.f};
    ren.drawCircle(avRect.center(), 17.5f, discordOnline ? nxui::Color(0x5865F2CCu) : pal.accentMint.withAlpha(0.75f));
    if (avatar && avatar->valid()) {
        drawTextureCoverRounded(ren, avatar, avRect, 16.f);
    } else {
        ren.drawCircle(avRect.center(), 16.f, pal.accentMint);
        drawGlyphCentered(ren, fonts.icons, icon::kPerson, avRect.center(), nxui::Color::white(), 20.f);
    }
    if (discordOnline) {
        ren.drawCircle({avRect.right() - 3.f, avRect.bottom() - 3.f}, 6.f, pal.cardBg);
        ren.drawCircle({avRect.right() - 3.f, avRect.bottom() - 3.f}, 4.3f, pal.accentMint);
    }
    cx += 40.f;

    if (discordOnline) {
        // Purple Friends Online (exact Chrysalis top bar!)
        drawGlyphCentered(ren, fonts.icons, icon::kGroup, {cx + 8.f, cy},
                          nxui::Color(0x7A68F8FFu), 19.f);
        cx += 21.f;
        nxui::Vec2 oSz = fonts.small.measure(onStr);
        ren.drawText(onStr, {cx, cy - oSz.y * 0.5f - 0.5f}, &fonts.small, nxui::Color(0x7A68F8FFu));
        cx += oSz.x + 14.f;

        // Warm Orange Messages / Unread Counter (highlighted pill when > 0!)
        nxui::Vec2 dSz = fonts.small.measure(dmStr);
        if (unreadDms > 0) {
            const nxui::Rect badge{cx - 6.f, cy - 13.f, 22.f + dSz.x + 12.f, 26.f};
            ren.drawRoundedRect(badge, pal.badgeTrophy.withAlpha(0.18f), 13.f);
            ren.drawRoundedRectOutline(badge, pal.badgeTrophy.withAlpha(0.75f), 13.f, 1.2f);
        }
        drawGlyphCentered(ren, fonts.icons, icon::kChat, {cx + 8.f, cy},
                          pal.badgeTrophy, 18.f);
        cx += 21.f;
        ren.drawText(dmStr, {cx, cy - dSz.y * 0.5f - 0.5f}, &fonts.small, pal.badgeTrophy);
    } else {
        nxui::Vec2 nSz = fonts.small.measure(shortName);
        ren.drawText(shortName, {cx, cy - nSz.y * 0.5f - 0.5f}, &fonts.small, pal.textPrimary);
        cx += nSz.x + 14.f;

        drawGlyphCentered(ren, fonts.icons, icon::kGamepad, {cx + 8.f, cy},
                          nxui::Color(0x7A68F8FFu), 18.f);
        cx += 20.f;
        nxui::Vec2 gSz = fonts.small.measure(gamesStr);
        ren.drawText(gamesStr, {cx, cy - gSz.y * 0.5f - 0.5f}, &fonts.small, nxui::Color(0x7A68F8FFu));
        cx += gSz.x;

        if (!ptsStr.empty()) {
            cx += 12.f;
            drawGlyphCentered(ren, fonts.icons, icon::kTrophy, {cx + 8.f, cy},
                              pal.badgeTrophy, 18.f);
            cx += 20.f;
            nxui::Vec2 pSz = fonts.small.measure(ptsStr);
            ren.drawText(ptsStr, {cx, cy - pSz.y * 0.5f - 0.5f}, &fonts.small, pal.badgeTrophy);
        }
    }

    // ── Top-Right Status Pill (exact Chrysalis preview1.webp!) ───────────────────
    char battBuf[16]{};
    std::snprintf(battBuf, sizeof(battBuf), "%d%%", status.batteryPercent);
    std::string battStr(battBuf);

    nxui::Vec2 clkSz  = fonts.body.measure(status.clockText);
    nxui::Vec2 battSz = fonts.small.measure(battStr);
    const float rw = 14.f + 26.f + 10.f + 22.f + 12.f + 22.f + 4.f + battSz.x + 14.f + clkSz.x + 16.f;
    const nxui::Rect rightPill{1280.f - 26.f - rw, 18.f, rw, 46.f};
    drawSurface(ren, rightPill, 23.f, pal, glassTarget);

    float rx = rightPill.x + 12.f;
    rx += drawButtonChip(ren, rx, cy, "R", pal, fonts) + 10.f;

    // Wi-Fi icon
    const nxui::Color wifiCol = status.wifiConnected
        ? nxui::Color(0x49B6F7FFu)
        : pal.textMuted;
    drawGlyphCentered(ren, fonts.icons, status.wifiConnected ? icon::kWifi : icon::kWifiOff,
                      {rx + 10.f, cy}, wifiCol, 20.f);
    rx += 32.f;

    // Battery icon + %
    const nxui::Color battCol = status.charging
        ? nxui::Color(0xF6B338FFu)
        : (status.batteryPercent <= 15 ? nxui::Color(0xF25C68FFu) : pal.accentMint);
    drawGlyphCentered(ren, fonts.icons, status.charging ? icon::kBatteryChg : icon::kBattery,
                      {rx + 10.f, cy}, battCol, 20.f);
    rx += 22.f;
    ren.drawText(battStr, {rx, cy - battSz.y * 0.5f - 0.5f}, &fonts.small, pal.textSecondary);
    rx += battSz.x + 14.f;

    // Crisp Clock
    ren.drawText(status.clockText, {rx, cy - clkSz.y * 0.5f - 0.5f}, &fonts.body, pal.textPrimary);

    // Optional subtle SoC Temp + GPU MHz pill nestled cleanly left of top-right status pill
    if (showSocTemp && (status.socTempC > 0 || status.gpuMhz > 0)) {
        char thBuf[32]{};
        if (status.socTempC > 0 && status.gpuMhz > 0)
            std::snprintf(thBuf, sizeof(thBuf), "%dC · %dMHz", status.socTempC, status.gpuMhz);
        else if (status.socTempC > 0)
            std::snprintf(thBuf, sizeof(thBuf), "%dC", status.socTempC);
        else
            std::snprintf(thBuf, sizeof(thBuf), "%dMHz", status.gpuMhz);
        nxui::Vec2 tsz = fonts.small.measure(thBuf);
        const float tw = tsz.x + 28.f;
        const nxui::Rect tp{rightPill.x - tw - 10.f, 22.f, tw, 38.f};
        drawSurface(ren, tp, 19.f, pal, glassTarget);
        const nxui::Color tempCol = (status.socTempC >= 60) ? nxui::Color(0xF25C68FFu)
                                  : (status.socTempC >= 48) ? pal.badgeTrophy : pal.accentMint;
        ren.drawText(thBuf, {tp.center().x - tsz.x * 0.5f, tp.center().y - tsz.y * 0.5f - 0.5f},
                     &fonts.small, tempCol);
    }
}

DockLayout computeDockLayout(float screenW, float screenH) {
    DockLayout out{};
    constexpr int kCount = 8;
    constexpr float kItem = 45.f;
    constexpr float kGap = 10.f;
    constexpr float kPadX = 16.f;
    const float pillW = kPadX * 2.f + kCount * kItem + (kCount - 1) * kGap;
    const float pillH = 57.f;
    out.pillRect = {(screenW - pillW) * 0.5f, screenH - pillH - 12.f, pillW, pillH};
    for (int i = 0; i < kCount; ++i) {
        float ix = out.pillRect.x + kPadX + i * (kItem + kGap);
        float iy = out.pillRect.y + (pillH - kItem) * 0.5f;
        out.itemRects[i] = {ix, iy, kItem, kItem};
    }
    return out;
}

void drawBottomDock(nxui::Renderer& ren, const DockLayout& layout,
                    int focusedIdx, bool dockFocused,
                    HomeLayoutMode layoutMode, VisualMode visualMode,
                    const ChrysalisPalette& pal, ChrysalisFonts& fonts, int glassTarget,
                    const DockIconSet* dockIcons,
                    bool settingsBadge) {
    drawSurface(ren, layout.pillRect, layout.pillRect.height * 0.5f, pal, glassTarget,
                pal.useLiquidGlass ? nullptr : &pal.dockBg);

    struct DockSpec {
        uint32_t glyph;
        nxui::Color bg;
        nxui::Color fg;
        int iconIdx;
        const char* label;
    };

    const uint32_t modeGlyph = (visualMode == VisualMode::Light) ? icon::kSun
                             : (visualMode == VisualMode::Dark)  ? icon::kMoon
                                                                 : icon::kBlur;

    uint32_t layoutGlyph = icon::kGridView;
    const char* layoutLabel = "Grid View";
    int layoutIconIdx = 1;
    switch (layoutMode) {
        case HomeLayoutMode::HeroShelf:
            layoutGlyph = icon::kGridView;   layoutLabel = "Grid View";   layoutIconIdx = 1; break;
        case HomeLayoutMode::FullGrid:
            layoutGlyph = icon::kHeroView;   layoutLabel = "Cover Flow";  layoutIconIdx = 2; break;
        case HomeLayoutMode::CinemaCovers:
            layoutGlyph = icon::kFullscreen; layoutLabel = "PlayStation (Top)"; layoutIconIdx = 2; break;
        case HomeLayoutMode::DeckStage:
            layoutGlyph = icon::kHeroView;   layoutLabel = "Hero View";   layoutIconIdx = 2; break;
    }

    const DockSpec specs[8] = {
        {icon::kApps,      pal.accentMint.withAlpha(0.18f), pal.accentMint,       0, "Home"},
        {layoutGlyph,      nxui::Color(0x557CF8FFu),        nxui::Color::white(), layoutIconIdx, layoutLabel},
        {icon::kSnapshots,    nxui::Color(0xFF6B8BFFu),        nxui::Color::white(), 3, "Snapshots"},
        {icon::kEshop,     nxui::Color(0xFF7B24FFu),        nxui::Color::white(), 4, "Nintendo eShop"},
        {icon::kBrowser,   nxui::Color(0x2D8CFFFFu),        nxui::Color::white(), 5, "Web Browser"},
        {icon::kMusic,     nxui::Color(0xFF3E52FFu),        nxui::Color::white(), 8, "YouTube Music"},
        {modeGlyph,        nxui::Color(0x8C62F8FFu),        nxui::Color::white(), 6, "Visual Mode"},
        {icon::kSettings,  nxui::Color(0x24C992FFu),        nxui::Color::white(), 7, "Settings"},
    };

    (void)dockIcons;
    for (int i = 0; i < 8; ++i) {
        const bool active = dockFocused && (focusedIdx == i);
        nxui::Rect ir = active ? layout.itemRects[i].expanded(3.5f) : layout.itemRects[i];
        if (active) ir.y -= 2.5f;

        ren.drawCircle(ir.center(), ir.width * 0.5f, specs[i].bg);
        drawGlyphCentered(ren, fonts.icons, specs[i].glyph, ir.center(), specs[i].fg,
                          active ? 24.f : 21.f);
        if (i == 7 && settingsBadge) {
            const nxui::Vec2 bc{ir.right() - 4.5f, ir.y + 4.5f};
            ren.drawCircle(bc, 6.8f, pal.cardBg);
            ren.drawCircle(bc, 5.0f, nxui::Color(0xFF5A6EFFu));
        }
        if (active) {
            ren.drawRoundedRectOutline(ir.expanded(2.f), pal.accentMint,
                                       (ir.width + 4.f) * 0.5f, 3.2f);
        }

        // Cute floating 3DS/Wii U tooltip pill right above focused dock icon!
        if (active) {
            nxui::Vec2 lsz = fonts.micro.measure(specs[i].label);
            const float tw = lsz.x + 18.f;
            const nxui::Rect tip{ir.center().x - tw * 0.5f, layout.pillRect.y - 29.f, tw, 23.f};
            ren.drawRoundedRect(tip, nxui::Color(0x161B24E6u), 11.5f);
            ren.drawRoundedRectOutline(tip, pal.accentMint.withAlpha(0.8f), 11.5f, 1.f);
            ren.drawText(specs[i].label, {tip.center().x - lsz.x * 0.5f, tip.center().y - lsz.y * 0.5f - 0.5f},
                         &fonts.micro, nxui::Color::white());
        }
    }
}

// ═════════════════════════════════════════════════════════════════════════════
// v2.0 Tactile Retro-Modern Primitives & Reusable Widgets
// ═════════════════════════════════════════════════════════════════════════════

void drawPlatformMicroBadge(nxui::Renderer& r, nxui::Font& font,
                            float x, float y,
                            const std::string& platformTag,
                            bool isHomebrew, bool isRetro) {
    const PlatformBadgeStyle st = resolvePlatformBadge(platformTag, isHomebrew, isRetro);
    const nxui::Vec2 tsz = font.valid() ? font.measure(st.label) : nxui::Vec2{14.f, 11.f};
    const float sc = (tsz.y > 13.5f && tsz.y > 1.f) ? (11.5f / tsz.y) : 1.0f;
    const float bh = 18.f;
    const float bw = std::max(20.f, tsz.x * sc + 8.f);
    const float rad = 6.f;
    const nxui::Rect badge{x, y, bw, bh};

    // Crisp drop shadow + vibrant colored pill + hairline white rim
    r.drawRoundedRect({badge.x, badge.y + 1.5f, badge.width, badge.height},
                      nxui::Color(0.f, 0.f, 0.f, 0.36f), rad);
    r.drawRoundedRect(badge, st.color, rad);
    r.drawRoundedRectOutline(badge, nxui::Color(1.f, 1.f, 1.f, 0.42f), rad, 1.f);

    if (font.valid()) {
        const float tx = badge.center().x - (tsz.x * sc) * 0.5f;
        const float ty = badge.center().y - (tsz.y * sc) * 0.5f - 0.5f;
        r.drawText(st.label, {tx, ty}, &font, nxui::Color::white(), sc);
    }
}

void drawGameStatusBadge(nxui::Renderer& r, nxui::Font& font,
                         float x, float y,
                         uint8_t status, bool compact) {
    StatusBadgeMetrics m{};
    if (!resolveStatusBadge(font, status, compact, m)) return;

    const float rad = m.height * 0.5f;
    const nxui::Rect badge{x, y, m.width, m.height};

    r.drawRoundedRect({badge.x, badge.y + 1.5f, badge.width, badge.height},
                      nxui::Color(0.f, 0.f, 0.f, 0.32f), rad);
    r.drawRoundedRect(badge, m.bg, rad);
    r.drawRoundedRectOutline(badge, m.border, rad, 1.f);

    const float textW = m.textSz.x * m.scale;
    const float textH = m.textSz.y * m.scale;
    if (!compact) {
        const float dotR = 3.0f;
        const float contentW = dotR * 2.f + 5.f + textW;
        const float startX = badge.center().x - contentW * 0.5f;
        r.drawCircle({startX + dotR, badge.center().y}, dotR, nxui::Color(1.f, 1.f, 1.f, 0.92f));
        if (font.valid()) {
            r.drawText(m.label, {startX + dotR * 2.f + 5.f, badge.center().y - textH * 0.5f - 0.5f},
                       &font, nxui::Color::white(), m.scale);
        }
    } else if (font.valid()) {
        r.drawText(m.label, {badge.center().x - textW * 0.5f, badge.center().y - textH * 0.5f - 0.5f},
                   &font, nxui::Color::white(), m.scale);
    }
}

void drawSectionCard(nxui::Renderer& r, nxui::Font& font,
                     const ChrysalisPalette& pal, const nxui::Rect& rect,
                     const char* headerTitle) {
    if (rect.width <= 4.f || rect.height <= 4.f) return;
    const float rad = std::min(pal.cardRadius, 18.f);

    drawShadow(r, rect, rad, pal.isDark ? 0.24f : 0.11f);
    r.drawRoundedRect(rect, pal.cardBg, rad);
    drawSurfaceTopSpecular(r, rect, rad, pal, 0.30f, 0.12f, 1.6f);
    if (!pal.isDark && rect.width >= 28.f && rect.height >= 24.f) {
        r.drawRoundedRectOutline(rect.shrunk(1.f), nxui::Color(1.f, 1.f, 1.f, 0.48f),
                                 std::max(0.f, rad - 1.f), 1.f);
    }
    r.drawRoundedRectOutline(rect, pal.surfacePillBorder, rad, 1.1f);

    if (headerTitle && headerTitle[0] != '\0' && rect.height >= 36.f) {
        const std::string upper = toUpperAscii(headerTitle);
        const float pipX = rect.x + 16.f;
        const float pipY = rect.y + 12.f;
        const float pipH = 13.f;
        r.drawRoundedRect({pipX, pipY, 3.5f, pipH}, pal.accentMint, 1.75f);

        if (font.valid()) {
            const nxui::Vec2 sz = font.measure(upper);
            const float sc = (sz.y > 14.5f && sz.y > 1.f) ? (12.5f / sz.y) : 1.0f;
            const float maxW = std::max(24.f, rect.width - 42.f);
            const std::string fit = (sz.x * sc > maxW) ? ellipsize(upper, font, maxW / sc) : upper;
            const nxui::Color hdrCol = nxui::Color::lerp(pal.textSecondary, pal.accentMint, 0.22f);
            r.drawText(fit, {pipX + 10.f, pipY + (pipH - sz.y * sc) * 0.5f - 0.5f},
                       &font, hdrCol, sc);
        }

        if (rect.height >= 44.f) {
            r.drawRect({rect.x + 14.f, rect.y + 33.f, std::max(0.f, rect.width - 28.f), 1.f},
                       pal.cardDivider);
        }
    }
}

void drawSectionCard(nxui::Renderer& r, nxui::Font& font,
                     const ChrysalisTheme& t, const nxui::Rect& rect,
                     const char* headerTitle) {
    drawSectionCard(r, font, t.palette(), rect, headerTitle);
}

void drawPillToggle(nxui::Renderer& r, const ChrysalisPalette& pal,
                    float x, float y, bool on,
                    float animT, bool focused) {
    constexpr float kW = 46.f;
    constexpr float kH = 24.f;
    constexpr float kRad = kH * 0.5f;
    const float p = (animT >= 0.f) ? std::clamp(animT, 0.f, 1.f) : (on ? 1.f : 0.f);
    const nxui::Rect track{x, y, kW, kH};

    if (focused) {
        r.drawRoundedRectOutline(track.expanded(3.f), pal.accentMint.withAlpha(0.32f), kRad + 3.f, 3.2f);
    }

    const nxui::Color offBg = pal.isDark ? nxui::Color(0x393F4DFFu) : nxui::Color(0xCBD3E2FFu);
    const nxui::Color trackCol = nxui::Color::lerp(offBg, pal.accentMint, p);
    r.drawRoundedRect(track, trackCol, kRad);
    drawSurfaceTopSpecular(r, track, kRad, pal, 0.24f, 0.12f, 1.4f);

    const nxui::Color rimCol = focused
        ? pal.accentMint.lighter(1.15f)
        : nxui::Color::lerp(pal.surfacePillBorder, pal.accentMint.lighter(1.16f).withAlpha(0.65f), p);
    r.drawRoundedRectOutline(track, rimCol, kRad, focused ? 1.5f : 1.0f);

    const float thumbR = 9.f;
    const float cx = nxui::lerpf(x + 12.f, x + kW - 12.f, p);
    const float cy = y + kH * 0.5f;

    if (p > 0.08f) {
        r.drawCircle({cx, cy}, thumbR + 2.0f, pal.accentMint.lighter(1.25f).withAlpha(0.34f * p));
    }
    r.drawCircle({cx, cy + 1.2f}, thumbR + 0.3f, nxui::Color(0.f, 0.f, 0.f, 0.24f));
    r.drawCircle({cx, cy}, thumbR, nxui::Color::white());
    r.drawRoundedRectOutline({cx - thumbR, cy - thumbR, thumbR * 2.f, thumbR * 2.f},
                             nxui::Color(0.f, 0.f, 0.f, 0.12f), thumbR, 0.9f);
}

void drawPillToggle(nxui::Renderer& r, const ChrysalisTheme& t,
                    float x, float y, bool on,
                    float animT, bool focused) {
    drawPillToggle(r, t.palette(), x, y, on, animT, focused);
}

void drawSliderBar(nxui::Renderer& r, nxui::Font& font,
                   const ChrysalisPalette& pal, const nxui::Rect& barRect,
                   float value01, const char* labelRight,
                   bool focused) {
    if (barRect.width < 20.f || barRect.height < 6.f) return;
    const float val = std::clamp(value01, 0.f, 1.f);

    char pctBuf[16]{};
    std::string labelStr;
    if (labelRight && labelRight[0] != '\0') {
        labelStr = labelRight;
    } else {
        std::snprintf(pctBuf, sizeof(pctBuf), "%d%%", static_cast<int>(std::round(val * 100.f)));
        labelStr = pctBuf;
    }

    const bool showBadge = font.valid() && (barRect.width >= 96.f);
    nxui::Vec2 lsz = showBadge ? font.measure(labelStr) : nxui::Vec2{};
    const float lScale = (showBadge && lsz.y > 14.5f && lsz.y > 1.f) ? (12.5f / lsz.y) : 1.0f;
    const float badgeW = showBadge ? std::max(44.f, lsz.x * lScale + 14.f) : 0.f;
    const float badgeGap = showBadge ? 12.f : 0.f;

    const float knobPad = 9.f;
    const float trackX = barRect.x + knobPad;
    const float trackW = std::max(18.f, barRect.width - knobPad * 2.f - badgeW - badgeGap);
    const float trackH = std::clamp(barRect.height * 0.34f, 6.f, 10.f);
    const float trackY = barRect.center().y - trackH * 0.5f;
    const float trackRad = trackH * 0.5f;
    const nxui::Rect track{trackX, trackY, trackW, trackH};

    const nxui::Color trackBg = pal.isDark ? nxui::Color(0x363C4AFFu) : nxui::Color(0xD2DAE8FFu);
    r.drawRoundedRect(track, trackBg, trackRad);
    r.drawRoundedRectOutline(track, pal.surfacePillBorder, trackRad, 0.9f);

    if (val > 0.004f) {
        const float fillW = std::clamp(trackW * val, trackH, trackW);
        const nxui::Rect fill{trackX, trackY, fillW, trackH};
        r.drawRoundedRect(fill, pal.accentMint, trackRad);
        drawSurfaceTopSpecular(r, fill, trackRad, pal, 0.24f, 0.12f, 1.4f);
    }

    // Circular knob
    const float knobR = focused ? 9.5f : 8.0f;
    const nxui::Vec2 knobC{trackX + trackW * val, barRect.center().y};
    if (focused) {
        r.drawCircle(knobC, knobR + 4.5f, pal.accentMint.withAlpha(0.28f));
    }
    r.drawCircle({knobC.x, knobC.y + 1.4f}, knobR + 0.4f, nxui::Color(0.f, 0.f, 0.f, 0.26f));
    r.drawCircle(knobC, knobR, nxui::Color::white());
    r.drawRoundedRectOutline({knobC.x - knobR, knobC.y - knobR, knobR * 2.f, knobR * 2.f},
                             pal.accentMint, knobR, focused ? 2.4f : 1.8f);

    // Right value pill badge
    if (showBadge) {
        const float bh = 22.f;
        const nxui::Rect badge{barRect.right() - badgeW, barRect.center().y - bh * 0.5f, badgeW, bh};
        const nxui::Color badgeBg = focused
            ? pal.accentMint.withAlpha(pal.isDark ? 0.24f : 0.16f)
            : pal.cardSubtle;
        const nxui::Color badgeRim = focused
            ? pal.accentMint.withAlpha(0.75f)
            : pal.surfacePillBorder;
        r.drawRoundedRect(badge, badgeBg, bh * 0.5f);
        r.drawRoundedRectOutline(badge, badgeRim, bh * 0.5f, 1.f);

        const nxui::Color txtCol = focused
            ? (pal.isDark ? pal.accentMint.lighter(1.12f) : pal.accentMint.darker(0.74f))
            : pal.textSecondary;
        r.drawText(labelStr,
                   {badge.center().x - (lsz.x * lScale) * 0.5f,
                    badge.center().y - (lsz.y * lScale) * 0.5f - 0.5f},
                   &font, txtCol, lScale);
    }
}

void drawSliderBar(nxui::Renderer& r, nxui::Font& font,
                   const ChrysalisTheme& t, const nxui::Rect& barRect,
                   float value01, const char* labelRight,
                   bool focused) {
    drawSliderBar(r, font, t.palette(), barRect, value01, labelRight, focused);
}

void drawScrollbar(nxui::Renderer& r, const ChrysalisPalette& pal,
                   const nxui::Rect& trackRect,
                   float scrollFrac, float visibleFrac) {
    if (trackRect.width <= 0.f || trackRect.height <= 4.f) return;
    const float vis = std::clamp(visibleFrac, 0.f, 1.f);
    if (vis >= 0.999f) return;
    const float sf = std::clamp(scrollFrac, 0.f, 1.f);

    const float rad = trackRect.width * 0.5f;
    const nxui::Color trackBg = pal.isDark
        ? nxui::Color(1.f, 1.f, 1.f, 0.08f)
        : nxui::Color(0.08f, 0.12f, 0.20f, 0.09f);
    r.drawRoundedRect(trackRect, trackBg, rad);

    const float minThumb = std::min(trackRect.height, 26.f);
    const float thumbH = std::clamp(trackRect.height * vis, minThumb, trackRect.height);
    const float travel = std::max(0.f, trackRect.height - thumbH);
    const nxui::Rect thumb{trackRect.x, trackRect.y + travel * sf, trackRect.width, thumbH};

    const nxui::Color thumbCol = nxui::Color::lerp(pal.textMuted, pal.accentMint, 0.55f)
                                     .withAlpha(pal.isDark ? 0.80f : 0.74f);
    r.drawRoundedRect(thumb, thumbCol, rad);
    if (trackRect.width >= 5.f && thumbH >= 14.f) {
        r.drawRoundedRect({thumb.x + 1.f, thumb.y + 2.f, 1.5f, thumbH - 4.f},
                          nxui::Color(1.f, 1.f, 1.f, 0.30f), 0.75f);
    }
}

void drawScrollbar(nxui::Renderer& r, const ChrysalisTheme& t,
                   const nxui::Rect& trackRect,
                   float scrollFrac, float visibleFrac) {
    drawScrollbar(r, t.palette(), trackRect, scrollFrac, visibleFrac);
}

void drawSegmentedStorageBar(nxui::Renderer& r, nxui::Font& font,
                             const ChrysalisPalette& pal, const nxui::Rect& rect,
                             float gamesFrac, float albumFrac,
                             float cacheFrac, float otherFrac) {
    if (rect.width < 24.f || rect.height < 8.f) return;

    float g = std::max(0.f, gamesFrac);
    float a = std::max(0.f, albumFrac);
    float c = std::max(0.f, cacheFrac);
    float o = std::max(0.f, otherFrac);
    float sum = g + a + c + o;
    if (sum > 1.f) {
        g /= sum; a /= sum; c /= sum; o /= sum;
        sum = 1.f;
    }
    const float freeFrac = std::max(0.f, 1.f - sum);

    const bool showLegend = font.valid() && (rect.height >= 36.f);
    const float barH = showLegend ? std::clamp(rect.height * 0.40f, 12.f, 18.f) : rect.height;
    const nxui::Rect barRect{rect.x, rect.y, rect.width, barH};
    const float barRad = barH * 0.5f;

    const nxui::Color freeBg = pal.isDark ? nxui::Color(0x2E3442FFu) : nxui::Color(0xDCE2EEFFu);
    r.drawRoundedRect(barRect, freeBg, barRad);

    struct Seg {
        const char* name;
        float frac;
        nxui::Color col;
    };
    const Seg segs[4] = {
        {"Games", g, pal.accentMint},
        {"Album", a, nxui::Color(0xFF6B7EFFu)},
        {"Cache", c, nxui::Color(0x49AEF8FFu)},
        {"Other", o, nxui::Color(0x8C97ADFFu)},
    };

    // Draw individual rounded segments inside recessed bar track with crisp 2px separation
    const nxui::Rect inner = barRect.shrunk(2.f);
    if (inner.width > 4.f && inner.height > 2.f) {
        int activeCount = 0;
        for (const auto& s : segs) {
            if (s.frac > 0.002f) ++activeCount;
        }
        const float gap = (activeCount > 1) ? 2.f : 0.f;
        const float availW = std::max(0.f, inner.width - gap * static_cast<float>(std::max(0, activeCount - 1)));
        const float innerRad = inner.height * 0.5f;

        float widths[4] = {};
        float totalW = 0.f;
        for (int i = 0; i < 4; ++i) {
            if (segs[i].frac > 0.002f) {
                widths[i] = std::max(5.f, availW * segs[i].frac);
                totalW += widths[i];
            }
        }
        if (totalW > availW && totalW > 0.01f) {
            const float shrink = availW / totalW;
            for (float& w : widths) w *= shrink;
        }

        float sx = inner.x;
        for (int i = 0; i < 4; ++i) {
            if (widths[i] <= 0.5f) continue;
            const float segRad = std::min(innerRad, widths[i] * 0.5f);
            r.drawRoundedRect({sx, inner.y, widths[i], inner.height}, segs[i].col, segRad);
            sx += widths[i] + gap;
        }
    }

    drawSurfaceTopSpecular(r, barRect, barRad, pal, 0.28f, 0.12f, 1.5f);
    r.drawRoundedRectOutline(barRect, pal.surfacePillBorder, barRad, 1.f);

    if (showLegend) {
        const float ly = barRect.bottom() + 9.f;
        float lx = rect.x + 2.f;

        struct LegendItem {
            const char* name;
            float frac;
            nxui::Color col;
        };
        const LegendItem items[5] = {
            {"Games", g, pal.accentMint},
            {"Album", a, nxui::Color(0xFF6B7EFFu)},
            {"Cache", c, nxui::Color(0x49AEF8FFu)},
            {"Other", o, nxui::Color(0x8C97ADFFu)},
            {"Free",  freeFrac, pal.isDark ? nxui::Color(0x525B6EFFu) : nxui::Color(0xB8C2D4FFu)},
        };

        for (const auto& it : items) {
            char lbl[32]{};
            std::snprintf(lbl, sizeof(lbl), "%s %d%%", it.name, static_cast<int>(std::round(it.frac * 100.f)));
            const nxui::Vec2 tsz = font.measure(lbl);
            const float sc = (tsz.y > 14.f && tsz.y > 1.f) ? (12.f / tsz.y) : 1.0f;
            const float itemW = 10.f + 5.f + tsz.x * sc;
            if (lx + itemW > rect.right() + 2.f) break;

            const float cy = ly + (tsz.y * sc) * 0.5f;
            r.drawCircle({lx + 4.f, cy}, 4.f, it.col);
            r.drawText(lbl, {lx + 12.f, ly - 0.5f}, &font, pal.textSecondary, sc);
            lx += itemW + 14.f;
        }
    }
}

void drawSegmentedStorageBar(nxui::Renderer& r, nxui::Font& font,
                             const ChrysalisTheme& t, const nxui::Rect& rect,
                             float gamesFrac, float albumFrac,
                             float cacheFrac, float otherFrac) {
    drawSegmentedStorageBar(r, font, t.palette(), rect, gamesFrac, albumFrac, cacheFrac, otherFrac);
}

void drawFftVisualizer(nxui::Renderer& r, const ChrysalisPalette& pal,
                       const nxui::Rect& rect,
                       const float* bands, int bandCount,
                       float alpha, bool mirrored) {
    if (!bands || bandCount <= 0 || rect.width <= 4.f || rect.height <= 4.f || alpha <= 0.01f)
        return;

    const float a = std::clamp(alpha, 0.f, 1.f);
    // Adapt bar count smoothly to rect width so mini-pills stay crisp even with 32 input bands
    const int maxFit = std::max(1, static_cast<int>((rect.width + 1.5f) / 3.5f));
    const int effCount = std::min(bandCount, maxFit);
    const float gap = (effCount > 1)
        ? std::clamp(rect.width / (static_cast<float>(effCount) * 4.5f), 1.5f, 5.f)
        : 0.f;
    const float barW = std::max(2.f, (rect.width - gap * static_cast<float>(effCount - 1)) / static_cast<float>(effCount));
    const float rad = std::min(barW * 0.5f, 4.f);

    float h = 0.f, s = 0.f, l = 0.f;
    pal.accentMint.toHSL(h, s, l);
    const nxui::Color highCol = nxui::Color::fromHSL(std::fmod(h + 0.12f, 1.f),
                                                     std::min(1.f, s + 0.08f),
                                                     std::min(0.76f, l + 0.12f), 1.f);

    for (int i = 0; i < effCount; ++i) {
        const int b0 = (i * bandCount) / effCount;
        const int b1 = std::max(b0 + 1, ((i + 1) * bandCount) / effCount);
        float peak = 0.f;
        float avg = 0.f;
        for (int b = b0; b < b1; ++b) {
            const float v = std::clamp(bands[b], 0.f, 1.f);
            peak = std::max(peak, v);
            avg += v;
        }
        avg /= static_cast<float>(b1 - b0);
        const float energy = std::clamp(0.55f * peak + 0.45f * avg, 0.06f, 1.f);

        const float bx = rect.x + static_cast<float>(i) * (barW + gap);
        const float freqT = (effCount > 1) ? static_cast<float>(i) / static_cast<float>(effCount - 1) : 0.f;
        const nxui::Color barCol = nxui::Color::lerp(pal.accentMint, highCol, freqT * 0.80f);
        const nxui::Color capCol = nxui::Color::lerp(barCol, nxui::Color::white(), 0.52f);

        if (!mirrored) {
            const float barH = std::max(std::min(barW, rect.height * 0.28f), rect.height * energy);
            const float by = rect.bottom() - barH;
            const nxui::Rect bar{bx, by, barW, barH};

            if (energy > 0.35f && barW >= 4.f) {
                r.drawRoundedRect(bar.expanded(1.5f), barCol.withAlpha(0.20f * a * energy), rad + 1.5f);
            }
            r.drawRoundedRect(bar, barCol.withAlpha(0.92f * a), rad);
            if (barH >= 7.f) {
                const float capH = std::min(3.5f, barH * 0.30f);
                r.drawRoundedRect({bx, by, barW, capH}, capCol.withAlpha(0.95f * a), std::min(rad, capH * 0.5f));
            }
        } else {
            const float halfMax = rect.height * 0.5f;
            const float halfH = std::max(std::min(barW * 0.5f, halfMax * 0.25f), halfMax * energy);
            const float midY = rect.center().y;
            const nxui::Rect topBar{bx, midY - halfH, barW, halfH};
            const nxui::Rect botBar{bx, midY, barW, halfH};

            if (energy > 0.35f && barW >= 4.f) {
                r.drawRoundedRect({bx - 1.5f, midY - halfH - 1.5f, barW + 3.f, halfH * 2.f + 3.f},
                                  barCol.withAlpha(0.18f * a * energy), rad + 1.5f);
            }
            r.drawRoundedRect(topBar, barCol.withAlpha(0.94f * a), rad);
            r.drawRoundedRect(botBar, barCol.withAlpha(0.50f * a), rad);
            if (halfH >= 6.f) {
                const float capH = std::min(3.f, halfH * 0.30f);
                r.drawRoundedRect({bx, midY - halfH, barW, capH}, capCol.withAlpha(0.95f * a), std::min(rad, capH * 0.5f));
            }
        }
    }
}

void drawFftVisualizer(nxui::Renderer& r, const ChrysalisTheme& t,
                       const nxui::Rect& rect,
                       const float* bands, int bandCount,
                       float alpha, bool mirrored) {
    drawFftVisualizer(r, t.palette(), rect, bands, bandCount, alpha, mirrored);
}

void drawEmptyStateCard(nxui::Renderer& r, nxui::Font& font,
                        const ChrysalisPalette& pal, const nxui::Rect& rect,
                        const char* title, const char* subtitle,
                        const char* actionHint) {
    if (rect.width < 40.f || rect.height < 40.f) return;
    const float rad = std::min(pal.cardRadius, 24.f);

    drawShadow(r, rect, rad, pal.isDark ? 0.28f : 0.13f);
    r.drawRoundedRect(rect, pal.cardBg, rad);
    drawSurfaceTopSpecular(r, rect, rad, pal, 0.32f, 0.12f, 1.6f);
    const nxui::Color rimCol = nxui::Color::lerp(pal.surfacePillBorder, pal.accentMint.withAlpha(0.36f), 0.45f);
    r.drawRoundedRectOutline(rect, rimCol, rad, 1.2f);

    const bool hasTitle    = (title && title[0] != '\0');
    const bool hasSubtitle = (subtitle && subtitle[0] != '\0');
    const bool hasHint     = (actionHint && actionHint[0] != '\0');
    const bool showEmblem  = (rect.height >= 148.f);

    const float maxTextW = std::max(40.f, rect.width - 56.f);
    std::vector<std::string> subLines;
    if (hasSubtitle && font.valid()) {
        subLines = wrapLines(subtitle, font, maxTextW, 2);
    }

    const float titleScale = (font.valid() && font.ptSize() <= 16) ? 1.15f : 1.0f;
    const nxui::Vec2 titleSz = (hasTitle && font.valid()) ? font.measure(title) : nxui::Vec2{0.f, 0.f};
    const float titleH = hasTitle ? (titleSz.y * titleScale) : 0.f;
    const float subLineH = (font.valid() && !subLines.empty()) ? (font.measure("Ag").y + 4.f) : 0.f;
    const float subH = static_cast<float>(subLines.size()) * subLineH;
    const float emblemH = showEmblem ? 56.f : 0.f;
    const float hintH = hasHint ? 32.f : 0.f;

    float totalH = emblemH + (showEmblem && hasTitle ? 14.f : 0.f)
                 + titleH + (hasTitle && !subLines.empty() ? 8.f : 0.f)
                 + subH + ((hasTitle || !subLines.empty()) && hasHint ? 18.f : 0.f)
                 + hintH;
    float cy = rect.center().y - totalH * 0.5f;

    if (showEmblem) {
        const nxui::Vec2 ec{rect.center().x, cy + 26.f};
        r.drawCircle(ec, 27.f, pal.accentMint.withAlpha(0.13f));
        r.drawCircle(ec, 20.f, pal.accentMint.withAlpha(0.22f));
        r.drawRoundedRectOutline({ec.x - 20.f, ec.y - 20.f, 40.f, 40.f},
                                 pal.accentMint.withAlpha(0.65f), 20.f, 1.4f);
        // Clean geometric 2x2 Chrysalis squircle grid emblem (zero extra icon font dependency)
        const float sq = 7.5f;
        const float gp = 3.f;
        const float gx = ec.x - sq - gp * 0.5f;
        const float gy = ec.y - sq - gp * 0.5f;
        r.drawRoundedRect({gx, gy, sq, sq}, pal.accentMint, 2.5f);
        r.drawRoundedRect({gx + sq + gp, gy, sq, sq}, pal.accentMint.withAlpha(0.65f), 2.5f);
        r.drawRoundedRect({gx, gy + sq + gp, sq, sq}, pal.accentMint.withAlpha(0.65f), 2.5f);
        r.drawRoundedRect({gx + sq + gp, gy + sq + gp, sq, sq}, pal.accentMint.withAlpha(0.38f), 2.5f);
        cy += emblemH + 14.f;
    }

    if (hasTitle && font.valid()) {
        const std::string fitTitle = (titleSz.x * titleScale > maxTextW)
            ? ellipsize(title, font, maxTextW / titleScale)
            : std::string(title);
        const nxui::Vec2 fsz = font.measure(fitTitle);
        r.drawText(fitTitle, {rect.center().x - (fsz.x * titleScale) * 0.5f, cy},
                   &font, pal.textPrimary, titleScale);
        cy += titleH + (!subLines.empty() ? 8.f : 0.f);
    }

    if (!subLines.empty() && font.valid()) {
        for (const auto& line : subLines) {
            const nxui::Vec2 lsz = font.measure(line);
            r.drawText(line, {rect.center().x - lsz.x * 0.5f, cy}, &font, pal.textSecondary);
            cy += subLineH;
        }
    }

    if (hasHint && font.valid()) {
        cy += (hasTitle || !subLines.empty()) ? 16.f : 0.f;
        const std::string fitHint = ellipsize(actionHint, font, std::max(40.f, maxTextW - 28.f));
        const nxui::Vec2 hsz = font.measure(fitHint);
        const float sc = (hsz.y > 16.f && hsz.y > 1.f) ? (14.f / hsz.y) : 1.0f;
        const float pw = std::min(rect.width - 40.f, hsz.x * sc + 30.f);
        const nxui::Rect pill{rect.center().x - pw * 0.5f, cy, pw, hintH};
        r.drawRoundedRect(pill, pal.accentMint.withAlpha(pal.isDark ? 0.22f : 0.15f), hintH * 0.5f);
        drawSurfaceTopSpecular(r, pill, hintH * 0.5f, pal, 0.28f, 0.12f, 1.5f);
        r.drawRoundedRectOutline(pill, pal.accentMint.withAlpha(0.76f), hintH * 0.5f, 1.2f);
        const nxui::Color txtCol = pal.isDark ? nxui::Color::white() : pal.accentMint.darker(0.72f);
        r.drawText(fitHint,
                   {pill.center().x - (hsz.x * sc) * 0.5f,
                    pill.center().y - (hsz.y * sc) * 0.5f - 0.5f},
                   &font, txtCol, sc);
    }
}

void drawEmptyStateCard(nxui::Renderer& r, nxui::Font& font,
                        const ChrysalisTheme& t, const nxui::Rect& rect,
                        const char* title, const char* subtitle,
                        const char* actionHint) {
    drawEmptyStateCard(r, font, t.palette(), rect, title, subtitle, actionHint);
}

void drawButtonHintPill(nxui::Renderer& r, nxui::Font& font,
                        const ChrysalisPalette& pal, float x, float y,
                        const char* glyph, const char* label,
                        float* outWidth) {
    const bool hasGlyph = (glyph && glyph[0] != '\0');
    const bool hasLabel = (label && label[0] != '\0');
    if (!hasGlyph && !hasLabel) {
        if (outWidth) *outWidth = 0.f;
        return;
    }

    constexpr float kH = 28.f;
    constexpr float kRad = kH * 0.5f;
    constexpr float kCapH = 20.f;

    const nxui::Vec2 gsz = (hasGlyph && font.valid()) ? font.measure(glyph) : nxui::Vec2{};
    const float gScale = (hasGlyph && gsz.y > 13.5f && gsz.y > 1.f) ? (12.f / gsz.y) : 1.0f;
    const float capW = hasGlyph ? std::max(kCapH, gsz.x * gScale + 10.f) : 0.f;

    const nxui::Vec2 lsz = (hasLabel && font.valid()) ? font.measure(label) : nxui::Vec2{};
    const float lScale = (hasLabel && lsz.y > 16.f && lsz.y > 1.f) ? (14.f / lsz.y) : 1.0f;
    const float lblW = hasLabel ? (lsz.x * lScale) : 0.f;

    const float padL = hasGlyph ? 5.f : 12.f;
    const float gap  = (hasGlyph && hasLabel) ? 7.f : 0.f;
    const float padR = hasLabel ? 12.f : 5.f;
    const float totalW = padL + capW + gap + lblW + padR;
    if (outWidth) *outWidth = totalW;

    const nxui::Rect pill{x, y, totalW, kH};
    drawShadow(r, pill, kRad, pal.isDark ? 0.22f : 0.10f);
    r.drawRoundedRect(pill, pal.surfacePill, kRad);
    drawSurfaceTopSpecular(r, pill, kRad, pal, 0.30f, 0.12f, 1.5f);
    r.drawRoundedRectOutline(pill, pal.surfacePillBorder, kRad, 1.f);

    float cx = x + padL;
    if (hasGlyph) {
        const nxui::Rect cap{cx, pill.center().y - kCapH * 0.5f, capW, kCapH};
        r.drawRoundedRect(cap, pal.btnBadgeBg, kCapH * 0.5f);
        if (font.valid()) {
            r.drawText(glyph,
                       {cap.center().x - (gsz.x * gScale) * 0.5f,
                        cap.center().y - (gsz.y * gScale) * 0.5f - 0.5f},
                       &font, pal.btnBadgeText, gScale);
        }
        cx += capW + gap;
    }

    if (hasLabel && font.valid()) {
        r.drawText(label, {cx, pill.center().y - (lsz.y * lScale) * 0.5f - 0.5f},
                   &font, pal.textPrimary, lScale);
    }
}

void drawButtonHintPill(nxui::Renderer& r, nxui::Font& font,
                        const ChrysalisTheme& t, float x, float y,
                        const char* glyph, const char* label,
                        float* outWidth) {
    drawButtonHintPill(r, font, t.palette(), x, y, glyph, label, outWidth);
}

void drawQrMatrix(nxui::Renderer& r, const nxui::Rect& rect,
                  int qrSize, const std::vector<uint8_t>& modules) {
    if (rect.width <= 16.f || rect.height <= 16.f) return;

    const float side = std::min(rect.width, rect.height);
    const nxui::Rect card{rect.center().x - side * 0.5f, rect.center().y - side * 0.5f, side, side};
    const float rad = std::min(16.f, side * 0.08f);

    // High-contrast quiet-zone white card so phone cameras lock instantaneously
    drawShadow(r, card, rad, 0.24f);
    r.drawRoundedRect(card, nxui::Color::white(), rad);
    r.drawRoundedRectOutline(card, nxui::Color(0x0000001Eu), rad, 1.2f);

    if (qrSize <= 0 || qrSize > 256 ||
        static_cast<size_t>(qrSize) * static_cast<size_t>(qrSize) > modules.size()) {
        return;
    }

    // Reserve >= 2 modules quiet zone on every side (total = qrSize + 4)
    const float rawCell = side / static_cast<float>(qrSize + 4);
    const float cell = (rawCell >= 2.f) ? std::floor(rawCell) : rawCell;
    if (cell <= 0.25f) return;

    const float matrixPx = cell * static_cast<float>(qrSize);
    const float ox = std::floor(card.center().x - matrixPx * 0.5f);
    const float oy = std::floor(card.center().y - matrixPx * 0.5f);
    const nxui::Color darkCol(0x0A0D12FFu);

    // Horizontal run-length merge per row: fewer quads AND zero subpixel hairline seams
    for (int row = 0; row < qrSize; ++row) {
        const int rowOff = row * qrSize;
        int col = 0;
        while (col < qrSize) {
            if (!modules[static_cast<size_t>(rowOff + col)]) {
                ++col;
                continue;
            }
            int runEnd = col + 1;
            while (runEnd < qrSize && modules[static_cast<size_t>(rowOff + runEnd)]) {
                ++runEnd;
            }
            r.drawRect({ox + static_cast<float>(col) * cell,
                        oy + static_cast<float>(row) * cell,
                        static_cast<float>(runEnd - col) * cell,
                        cell},
                       darkCol);
            col = runEnd;
        }
    }
}

void drawPortraitCoverTile(nxui::Renderer& r, nxui::Font& font,
                           const ChrysalisPalette& pal, const nxui::Rect& rect,
                           const nxui::Texture* coverTex,
                           const nxui::Texture* fallbackIcon,
                           const std::string& title,
                           bool focused, float focusAnim,
                           bool suspended, uint8_t gameStatus,
                           const std::string& platformTag,
                           bool showPlatformBadge) {
    if (rect.width < 24.f || rect.height < 36.f) return;

    const float fa = std::clamp(focusAnim, 0.f, 1.f);
    const float glowT = focused ? std::max(fa, 0.35f) : fa;
    const float rad = std::min(pal.tileRadius, rect.width * 0.12f);

    // Elevated shadow + smooth focus bloom ring
    drawShadow(r, rect, rad, (pal.isDark ? 0.34f : 0.18f) + glowT * 0.14f);
    if (glowT > 0.02f) {
        r.drawRoundedRectOutline(rect.expanded(7.f), pal.accentMint.withAlpha(0.14f * glowT), rad + 7.f, 5.f);
        r.drawRoundedRectOutline(rect.expanded(4.f), pal.accentMint.withAlpha(0.32f * glowT), rad + 4.f, 4.f);
        r.drawRoundedRectOutline(rect.expanded(1.5f), pal.accentMint.withAlpha(std::min(1.f, 0.55f + 0.45f * glowT)),
                                 rad + 1.5f, 4.2f);
    }

    // Outer porcelain/glass frame
    r.drawRoundedRect(rect, pal.tileFrame, rad);
    drawSurfaceTopSpecular(r, rect, rad, pal, 0.32f, 0.12f, 1.6f);
    r.drawRoundedRectOutline(rect, pal.surfacePillBorder, rad, 1.f);

    const float pad = std::max(3.5f, rect.width * 0.028f);
    const nxui::Rect inner = rect.shrunk(pad);
    const float innerRad = std::max(6.f, rad - pad * 0.75f);

    const bool hasCover = (coverTex && coverTex->valid());
    const bool hasIcon  = (fallbackIcon && fallbackIcon->valid());

    if (hasCover) {
        drawTextureCoverRounded(r, coverTex, inner, innerRad);
    } else {
        // Curated poster backdrop derived deterministically from title hash
        uint32_t hash = 2166136261u;
        for (char c : title) hash = (hash ^ static_cast<uint8_t>(c)) * 16777619u;
        const float hue = static_cast<float>(hash % 360) / 360.f;
        const nxui::Color topTone = nxui::Color::fromHSL(hue, 0.46f, pal.isDark ? 0.28f : 0.40f, 1.f);
        const nxui::Color botTone = nxui::Color::fromHSL(std::fmod(hue + 0.06f, 1.f), 0.52f,
                                                         pal.isDark ? 0.14f : 0.22f, 1.f);
        r.drawRoundedRect(inner, topTone, innerRad);
        r.drawRoundedRect({inner.x, inner.y + inner.height * 0.45f, inner.width, inner.height * 0.55f},
                          botTone.withAlpha(0.85f), innerRad);

        if (hasIcon) {
            const float iconSide = std::min(inner.width * 0.76f, inner.height * 0.52f);
            const nxui::Rect iconRect{
                inner.center().x - iconSide * 0.5f,
                inner.y + inner.height * 0.16f,
                iconSide, iconSide
            };
            const float iconRad = std::min(16.f, iconSide * 0.18f);
            drawShadow(r, iconRect, iconRad, 0.32f);
            drawTextureCoverRounded(r, fallbackIcon, iconRect, iconRad);
            r.drawRoundedRectOutline(iconRect, nxui::Color(1.f, 1.f, 1.f, 0.32f), iconRad, 1.1f);
        } else if (font.valid() && !title.empty()) {
            const std::string init = utf8Initials(title);
            const nxui::Vec2 isz = font.measure(init);
            const float sc = std::clamp((inner.width * 0.30f) / std::max(1.f, isz.y), 1.0f, 2.6f);
            r.drawText(init,
                       {inner.center().x - (isz.x * sc) * 0.5f,
                        inner.y + inner.height * 0.34f - (isz.y * sc) * 0.5f},
                       &font, nxui::Color(1.f, 1.f, 1.f, 0.88f), sc);
        }
    }

    // Subtle hairline border around poster art (never draw flat white bars over artwork)
    r.drawRoundedRectOutline(inner, nxui::Color(1.f, 1.f, 1.f, 0.18f), innerRad, 1.f);

    // Rounded bottom scrim matching innerRad (no sharp corners protruding past rounded frame)
    const bool showBottomTitle = (!hasCover && !title.empty()) || (hasCover && glowT > 0.15f && !title.empty());
    if (showBottomTitle || suspended) {
        const float scrimH = std::min(inner.height * 0.36f, (!hasCover ? 82.f : 56.f));
        const float lowerH = std::min(scrimH, std::max(innerRad * 2.f, scrimH * 0.62f));
        r.drawRoundedRect({inner.x, inner.bottom() - scrimH, inner.width, scrimH},
                          nxui::Color(0x0A0E1666u), innerRad);
        r.drawRoundedRect({inner.x, inner.bottom() - lowerH, inner.width, lowerH},
                          nxui::Color(0x0A0E169Cu), innerRad);
    }

    // Top-left iiSU platform micro-badge
    if (showPlatformBadge) {
        const std::string up = toUpperAscii(platformTag);
        const bool isHb = (up == "HB" || up == "HOMEBREW" || up == "NRO");
        const bool isRetro = (!isHb && !up.empty() && up != "NS" && up != "SWITCH" && up != "NINTENDO SWITCH");
        drawPlatformMicroBadge(r, font, inner.x + 7.f, inner.y + 7.f, platformTag, isHb, isRetro);
    }

    // Top-right compact completion status badge (zero overlap with top-left platform badge)
    if (gameStatus >= 1 && gameStatus <= 5) {
        StatusBadgeMetrics sm{};
        if (resolveStatusBadge(font, gameStatus, true, sm)) {
            drawGameStatusBadge(r, font, inner.right() - sm.width - 7.f, inner.y + 7.f, gameStatus, true);
        }
    }

    // Bottom badges & title
    if (suspended) {
        const float ph = 20.f;
        const float pw = std::min(inner.width - 16.f, 78.f);
        const nxui::Rect pp{inner.center().x - pw * 0.5f, inner.bottom() - ph - 8.f, pw, ph};
        r.drawRoundedRect(pp, pal.accentMint, ph * 0.5f);
        if (font.valid()) {
            const nxui::Vec2 psz = font.measure("PLAYING");
            const float sc = (psz.y > 13.f && psz.y > 1.f) ? (11.5f / psz.y) : 1.0f;
            r.drawText("PLAYING",
                       {pp.center().x - (psz.x * sc) * 0.5f,
                        pp.center().y - (psz.y * sc) * 0.5f - 0.5f},
                       &font, nxui::Color::white(), sc);
            if (!hasCover && !title.empty()) {
                const float maxW = std::max(24.f, inner.width - 20.f);
                const std::string fit = ellipsize(title, font, maxW);
                const nxui::Vec2 tsz = font.measure(fit);
                r.drawText(fit, {inner.center().x - tsz.x * 0.5f, pp.y - tsz.y - 6.f},
                           &font, nxui::Color::white());
            }
        }
    } else if (!hasCover && font.valid() && !title.empty()) {
        const float maxW = std::max(24.f, inner.width - 20.f);
        const auto lines = wrapLines(title, font, maxW, 2);
        const float lh = font.measure("Ag").y + 2.f;
        const float blockH = static_cast<float>(lines.size()) * lh;
        float ty = inner.bottom() - blockH - 12.f;
        for (const auto& ln : lines) {
            const nxui::Vec2 lsz = font.measure(ln);
            r.drawText(ln, {inner.center().x - lsz.x * 0.5f, ty}, &font, nxui::Color::white());
            ty += lh;
        }
    } else if (hasCover && glowT > 0.15f && font.valid() && !title.empty()) {
        const float maxW = std::max(24.f, inner.width - 20.f);
        const std::string fit = ellipsize(title, font, maxW);
        const nxui::Vec2 tsz = font.measure(fit);
        const float sc = (tsz.y > 16.f && tsz.y > 1.f) ? (14.f / tsz.y) : 1.0f;
        r.drawText(fit,
                   {inner.center().x - (tsz.x * sc) * 0.5f,
                    inner.bottom() - (tsz.y * sc) - 10.f},
                   &font, nxui::Color(1.f, 1.f, 1.f, std::clamp(glowT, 0.f, 1.f)), sc);
    }
}

void drawPortraitCoverTile(nxui::Renderer& r, nxui::Font& font,
                           const ChrysalisTheme& t, const nxui::Rect& rect,
                           const nxui::Texture* coverTex,
                           const nxui::Texture* fallbackIcon,
                           const std::string& title,
                           bool focused, float focusAnim,
                           bool suspended, uint8_t gameStatus,
                           const std::string& platformTag,
                           bool showPlatformBadge) {
    drawPortraitCoverTile(r, font, t.palette(), rect, coverTex, fallbackIcon, title,
                          focused, focusAnim, suspended, gameStatus, platformTag, showPlatformBadge);
}

} // namespace chrysalis::draw
