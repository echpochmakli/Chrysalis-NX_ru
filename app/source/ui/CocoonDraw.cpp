#include "ui/CocoonDraw.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <unordered_map>

namespace cocoon::draw {

namespace {
struct CachedGlyph {
    std::string utf8Str;
    nxui::Vec2 sz{};
};
std::unordered_map<uint64_t, CachedGlyph>& glyphCache() {
    static std::unordered_map<uint64_t, CachedGlyph> c;
    return c;
}
std::unordered_map<std::string, std::string>& ellipsizeCache() {
    static std::unordered_map<std::string, std::string> c;
    return c;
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

std::string ellipsize(const std::string& text, nxui::Font& font, float maxWidth) {
    if (!font.valid() || text.empty() || maxWidth <= 8.f) return text;
    auto& ec = ellipsizeCache();
    char hdr[32]{};
    std::snprintf(hdr, sizeof(hdr), "%d:%d:", font.ptSize(), static_cast<int>(maxWidth));
    std::string key;
    key.reserve(text.size() + 16);
    key.append(hdr);
    key.append(text);
    auto it = ec.find(key);
    if (it != ec.end()) return it->second;

    if (ec.size() > 300) ec.clear();

    if (font.measure(text).x <= maxWidth) {
        ec.emplace(std::move(key), text);
        return text;
    }
    std::string out = text;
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
            ec.emplace(std::move(key), cand);
            return cand;
        }
    }
    ec.emplace(std::move(key), "...");
    return "...";
}

std::vector<std::string> wrapLines(const std::string& text, nxui::Font& font,
                                   float maxWidth, int maxLines) {
    std::vector<std::string> lines;
    if (text.empty() || maxLines <= 0) return lines;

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
        if (!cur.empty() && static_cast<int>(lines.size()) < maxLines) {
            lines.push_back(cur);
        }
    }
    if (!lines.empty() && pos < text.size()) {
        lines.back() = ellipsize(lines.back() + "...", font, maxWidth);
    }
    return lines;
}

void drawShadow(nxui::Renderer& ren, const nxui::Rect& r, float radius, float alpha) {
    ren.drawRoundedRect({r.x - 2.f, r.y + 6.f, r.width + 4.f, r.height + 2.f},
                        nxui::Color(0.f, 0.f, 0.f, alpha * 0.45f), radius + 3.f);
    ren.drawRoundedRect({r.x, r.y + 3.f, r.width, r.height},
                        nxui::Color(0.f, 0.f, 0.f, alpha * 0.72f), radius + 1.f);
}

void drawSurface(nxui::Renderer& ren, const nxui::Rect& r, float radius,
                 const CocoonPalette& pal, int glassTarget,
                 const nxui::Color* overrideBg) {
    drawShadow(ren, r, radius, pal.isDark ? 0.28f : 0.14f);

    if (pal.useLiquidGlass && glassTarget >= 0 && !overrideBg) {
        auto& gs = ren.liquidGlassSettings();
        gs.blurIntensity = pal.glassBlur;
        gs.refractionIntensity = 0.055f;
        gs.glowIntensity = 0.18f;
        gs.opacityMultiplier = 0.34f;
        ren.drawLiquidGlass(glassTarget, r, radius, pal.surfacePill, pal.glassOpacity, 0.15f);
        ren.drawRoundedRect(r, pal.surfacePill.withAlpha(pal.surfacePill.a * 0.52f), radius);
        ren.drawRoundedRectOutline(r, pal.surfacePillBorder, radius, 1.3f);
        return;
    }

    const nxui::Color bg = overrideBg ? *overrideBg : pal.surfacePill;
    ren.drawRoundedRect(r, bg, radius);
    ren.drawRoundedRectOutline(r, pal.surfacePillBorder, radius, 1.1f);
}

void drawMintGlowRing(nxui::Renderer& ren, const nxui::Rect& r, float radius,
                      float pulseTime, const CocoonPalette& pal) {
    const float breath = 0.85f + 0.15f * std::sin(pulseTime * 3.8f);
    // Multi-layer soft Cocoon mint bloom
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
                         CocoonFonts& fonts) {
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

void drawCocoonPatternBg(nxui::Renderer& ren, const CocoonPalette& pal, float time) {
    ren.drawGradientRect({0.f, 0.f, 1280.f, 720.f}, pal.bgTop, pal.bgBottom);

    // Subtle Cocoon signature geometric tiles drifting gently (24 tiles vs 77 = 70% less GPU overdraw!)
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

void drawPicnicGinghamBg(nxui::Renderer& ren, bool isDark) {
    // Iconic Cocoon Picnic pastel pink gingham (Light) or deep sakura charcoal (Dark)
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

    // Crisp angled left panel (exact picnic.png aesthetic!)
    ren.drawRect({0.f, 0.f, 340.f, 720.f}, leftBg);
    ren.drawTriangle({340.f, 0.f}, {445.f, 720.f}, {340.f, 720.f}, leftBg);
}

float drawStatPill(nxui::Renderer& ren, float x, float y, float height,
                   const nxui::Color& bgColor, uint32_t glyphCp,
                   const std::string& text, CocoonFonts& fonts) {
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
                     const std::string& label, const CocoonPalette& pal, CocoonFonts& fonts) {
    nxui::Vec2 sz = fonts.micro.measure(label);
    const float w = std::max(24.f, sz.x + 12.f);
    const float h = 20.f;
    const float y = centerY - h * 0.5f;
    ren.drawRoundedRect({x, y, w, h}, pal.btnBadgeBg, 7.f);
    ren.drawText(label, {x + (w - sz.x) * 0.5f, y + (h - sz.y) * 0.5f - 0.5f},
                 &fonts.micro, pal.btnBadgeText);
    return w;
}

void drawCocoonFolder(nxui::Renderer& ren, const nxui::Rect& r,
                      const LibraryEntry& entry, bool focused, float pulseTime,
                      const CocoonPalette& pal, CocoonFonts& fonts, int glassTarget) {
    (void)glassTarget;
    const float rad = std::min(pal.tileRadius, r.width * 0.22f);

    if (focused) {
        drawMintGlowRing(ren, r, rad, pulseTime, pal);
    } else {
        drawShadow(ren, r, rad, pal.isDark ? 0.30f : 0.16f);
    }

    // Back folder tab sticking up on top-left (exact Cocoon preview1.webp / glassgrid.png!)
    const float tabH = r.height * 0.22f;
    const float tabW = r.width * 0.44f;
    const nxui::Color tabColor = entry.folderColorTop.lighter(1.12f);
    ren.drawRoundedRect({r.x + 1.f, r.y, tabW, tabH + rad}, tabColor, rad * 0.65f);

    // Main folder body slightly lower than tab top
    const float bodyY = r.y + r.height * 0.11f;
    const float bodyH = r.height - r.height * 0.11f;
    const nxui::Rect body{r.x, bodyY, r.width, bodyH};

    // Subtle pastel-to-rich vertical gradient inside squircle
    ren.drawRoundedRect(body, entry.folderColorTop, rad);
    ren.drawRoundedRect({body.x, body.y + body.height * 0.48f, body.width, body.height * 0.52f},
                        entry.folderColorBot.withAlpha(0.55f), rad);
    // Soft glossy inner top highlight
    ren.drawRoundedRectOutline(body.shrunk(1.f), nxui::Color(1.f, 1.f, 1.f, 0.38f),
                               std::max(4.f, rad - 1.f), 1.5f);

    // Centered crisp white vector glyph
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

void drawCocoonGameTile(nxui::Renderer& ren, const nxui::Rect& r,
                        const LibraryEntry& entry, bool focused, float pulseTime,
                        const CocoonPalette& pal, CocoonFonts& fonts,
                        bool isFavorite, int glassTarget,
                        bool isPlaying, bool showGiftWrap) {
    const float rad = std::min(pal.tileRadius, r.width * 0.22f);

    if (focused) {
        drawMintGlowRing(ren, r, rad, pulseTime, pal);
    } else {
        drawShadow(ren, r, rad, pal.isDark ? 0.30f : 0.16f);
    }

    // Outer Cocoon bezel frame (white in Light, dark slate in Dark, frosted glass in Glass mode)
    if (pal.useLiquidGlass && glassTarget >= 0) {
        ren.drawLiquidGlass(glassTarget, r, rad, pal.tileFrame, 0.72f, 0.1f);
        ren.drawRoundedRectOutline(r, nxui::Color(1.f, 1.f, 1.f, 0.36f), rad, 1.3f);
    } else {
        ren.drawRoundedRect(r, pal.tileFrame, rad);
        ren.drawRoundedRectOutline(r, pal.surfacePillBorder, rad, 1.f);
    }

    const float pad = std::max(4.f, r.width * 0.045f);
    const nxui::Rect inner = r.shrunk(pad);
    const float innerRad = std::max(6.f, rad - pad * 0.7f);

    if (showGiftWrap) {
        // 3DS-inspired Cocoon mint gift wrap for newly installed software!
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

        std::string init;
        if (!entry.title.empty()) init.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(entry.title[0]))));
        if (entry.title.size() > 1) init.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(entry.title[1]))));
        nxui::Vec2 sz = fonts.heading.measure(init);
        ren.drawText(init, {inner.center().x - sz.x * 0.5f, inner.center().y - sz.y * 0.5f},
                     &fonts.heading, nxui::Color::white());
    }

    // Subtle favorite heart pip in top-right corner
    if (isFavorite) {
        const nxui::Vec2 c{inner.right() - 13.f, inner.y + 13.f};
        ren.drawCircle(c, 10.f, nxui::Color(0xFF5A7EFFu));
        drawGlyphCentered(ren, fonts.icons, icon::kFavorite, c, nxui::Color::white(), 12.f);
    }

    // GameCard hot-swap badge in top-left corner (solid mint when inserted, muted when ejected)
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

    // Pulsing mint "PLAYING" pill on currently suspended software
    if (isPlaying) {
        const float pulse = 0.86f + 0.14f * std::sin(pulseTime * 4.2f);
        const float ph = 20.f;
        const float pw = std::min(inner.width - 12.f, 76.f);
        const nxui::Rect pp{inner.center().x - pw * 0.5f, inner.bottom() - ph - 6.f, pw, ph};
        ren.drawRoundedRect(pp, pal.accentMint.withAlpha(pulse), ph * 0.5f);
        nxui::Vec2 psz = fonts.micro.measure("PLAYING");
        ren.drawText("PLAYING", {pp.center().x - psz.x * 0.5f, pp.center().y - psz.y * 0.5f - 0.5f},
                     &fonts.micro, nxui::Color::white());
    }
}

void drawTopStatusPills(nxui::Renderer& ren, const SystemStatusSnapshot& status,
                        const std::string& profileName, const nxui::Texture* avatar,
                        int totalGames, int raPoints,
                        const CocoonPalette& pal, CocoonFonts& fonts, int glassTarget,
                        bool discordOnline, int friendsOnline, int unreadDms,
                        bool showSocTemp) {
    // ── Top-Left Profile + Live Discord Social Pill (exact Cocoon discord_social.png!) ──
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
        // Purple Friends Online (exact Cocoon top bar!)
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

    // ── Top-Right Status Pill (exact Cocoon preview1.webp!) ───────────────────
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
                    const CocoonPalette& pal, CocoonFonts& fonts, int glassTarget,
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

    const DockSpec specs[8] = {
        {icon::kApps,      nxui::Color(0x28E09E28u), pal.accentMint,       0, "Home"},
        {layoutMode == HomeLayoutMode::HeroShelf ? icon::kGridView : icon::kHeroView,
                           nxui::Color(0x557CF8FFu), nxui::Color::white(),
                           layoutMode == HomeLayoutMode::HeroShelf ? 1 : 2,
                           layoutMode == HomeLayoutMode::HeroShelf ? "Grid View" : "Hero View"},
        {icon::kPicnic,    nxui::Color(0xFF6B8BFFu), nxui::Color::white(), 3, "Picnic"},
        {icon::kEshop,     nxui::Color(0xFF7B24FFu), nxui::Color::white(), 4, "Nintendo eShop"},
        {icon::kBrowser,   nxui::Color(0x2D8CFFFFu), nxui::Color::white(), 5, "Web Browser"},
        {icon::kMusic,     nxui::Color(0xFF3E52FFu), nxui::Color::white(), 8, "YouTube Music"},
        {modeGlyph,        nxui::Color(0x8C62F8FFu), nxui::Color::white(), 6, "Visual Mode"},
        {icon::kSettings,  nxui::Color(0x24C992FFu), nxui::Color::white(), 7, "Settings"},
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

} // namespace cocoon::draw
