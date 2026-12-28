#pragma once
#include <nxui/core/ImageDecode.hpp>
#include <nxui/core/Types.hpp>
#include <webp/decode.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <new>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace chrysalis::img {

struct DecodedImage {
    std::vector<uint8_t> rgba;
    int width = 0;
    int height = 0;
    bool valid() const { return !rgba.empty() && width > 0 && height > 0; }
};

inline bool isWebpHeader(const uint8_t* data, size_t size) {
    return data && size >= 12 &&
           std::memcmp(data, "RIFF", 4) == 0 &&
           std::memcmp(data + 8, "WEBP", 4) == 0;
}

// Fast integer fixed-point bilinear downscale to fit within (maxW, maxH).
inline DecodedImage shrinkToFit(const uint8_t* src, int sw, int sh, int maxW, int maxH) {
    DecodedImage out;
    if (!src || sw <= 0 || sh <= 0) return out;
    if ((maxW <= 0 || sw <= maxW) && (maxH <= 0 || sh <= maxH)) {
        out.width = sw;
        out.height = sh;
        out.rgba.assign(src, src + static_cast<size_t>(sw) * sh * 4);
        return out;
    }
    float scale = 1.0f;
    if (maxW > 0) scale = std::min(scale, static_cast<float>(maxW) / sw);
    if (maxH > 0) scale = std::min(scale, static_cast<float>(maxH) / sh);
    const int dw = std::max(1, static_cast<int>(std::round(sw * scale)));
    const int dh = std::max(1, static_cast<int>(std::round(sh * scale)));
    out.width = dw;
    out.height = dh;
    out.rgba.resize(static_cast<size_t>(dw) * dh * 4);

    // Precompute X coordinates & 8-bit weights once outside the row loop!
    struct XTap { uint32_t o0, o1; uint32_t wx, iwx; };
    std::vector<XTap> xtap(static_cast<size_t>(dw));
    const float xRatio = static_cast<float>(sw) / static_cast<float>(dw);
    for (int x = 0; x < dw; ++x) {
        float fx = (x + 0.5f) * xRatio - 0.5f;
        if (fx < 0.f) fx = 0.f;
        int x0 = static_cast<int>(fx);
        int x1 = x0 + 1;
        if (x0 >= sw) x0 = sw - 1;
        if (x1 >= sw) x1 = sw - 1;
        uint32_t wx = static_cast<uint32_t>((fx - x0) * 256.f + 0.5f);
        if (wx > 256u) wx = 256u;
        xtap[x] = {static_cast<uint32_t>(x0) * 4u, static_cast<uint32_t>(x1) * 4u, wx, 256u - wx};
    }

    const float yRatio = static_cast<float>(sh) / static_cast<float>(dh);
    const size_t srcStride = static_cast<size_t>(sw) * 4u;
    for (int y = 0; y < dh; ++y) {
        float fy = (y + 0.5f) * yRatio - 0.5f;
        if (fy < 0.f) fy = 0.f;
        int y0 = static_cast<int>(fy);
        int y1 = y0 + 1;
        if (y0 >= sh) y0 = sh - 1;
        if (y1 >= sh) y1 = sh - 1;
        uint32_t wy = static_cast<uint32_t>((fy - y0) * 256.f + 0.5f);
        if (wy > 256u) wy = 256u;
        const uint32_t iwy = 256u - wy;

        const uint8_t* row0 = src + static_cast<size_t>(y0) * srcStride;
        const uint8_t* row1 = src + static_cast<size_t>(y1) * srcStride;
        uint8_t* dst = out.rgba.data() + static_cast<size_t>(y) * dw * 4u;

        for (int x = 0; x < dw; ++x) {
            const auto& t = xtap[x];
            const uint8_t* p00 = row0 + t.o0;
            const uint8_t* p10 = row0 + t.o1;
            const uint8_t* p01 = row1 + t.o0;
            const uint8_t* p11 = row1 + t.o1;
            const uint32_t wx = t.wx, iwx = t.iwx;
            for (int c = 0; c < 4; ++c) {
                uint32_t top = p00[c] * iwx + p10[c] * wx;
                uint32_t bot = p01[c] * iwx + p11[c] * wx;
                dst[c] = static_cast<uint8_t>((top * iwy + bot * wy + 32768u) >> 16);
            }
            dst += 4;
        }
    }
    return out;
}

inline DecodedImage shrinkBilinear(const uint8_t* src, int sw, int sh, int maxSide) {
    return shrinkToFit(src, sw, sh, maxSide, maxSide);
}

inline DecodedImage decodeMemory(const uint8_t* bytes, size_t size, int maxSide = 0) {
    DecodedImage out;
    if (!bytes || size < 8) return out;

    if (isWebpHeader(bytes, size)) {
        int w = 0, h = 0;
        if (!WebPGetInfo(bytes, size, &w, &h)) return out;
        if (!nxui::image::sizeAllowed(w, h, "webp")) return out;
        nxui::image::BigDecode guard(w, h);
        uint8_t* rgba = WebPDecodeRGBA(bytes, size, &w, &h);
        if (!rgba) return out;
        out = shrinkBilinear(rgba, w, h, maxSide);
        WebPFree(rgba);
        return out;
    }

    int w = 0, h = 0;
    if (!nxui::image::checkSize(bytes, size, w, h)) return out;
    nxui::image::BigDecode guard(w, h);
    int ch = 0;
    uint8_t* rgba = stbi_load_from_memory(bytes, static_cast<int>(size), &w, &h, &ch, 4);
    if (!rgba) return out;
    out = shrinkBilinear(rgba, w, h, maxSide);
    stbi_image_free(rgba);
    return out;
}

inline DecodedImage decodeFile(const std::string& path, int maxSide = 0) {
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) return {};
    struct stat st{};
    if (::fstat(fd, &st) != 0 || st.st_size <= 8 || st.st_size > 16 * 1024 * 1024) {
        ::close(fd);
        return {};
    }
    try {
        std::vector<uint8_t> buf(static_cast<size_t>(st.st_size));
        size_t got = 0;
        while (got < buf.size()) {
            const size_t chunk = std::min<size_t>(262144u, buf.size() - got);
            const ssize_t r = ::read(fd, buf.data() + got, chunk);
            if (r <= 0) { ::close(fd); return {}; }
            got += static_cast<size_t>(r);
        }
        ::close(fd);
        return decodeMemory(buf.data(), buf.size(), maxSide);
    } catch (const std::bad_alloc&) {
        ::close(fd);
        return {};
    }
}

// ── v2.0 Additive Image Baking & Analysis Helpers ────────────────────────────

inline bool isPngHeader(const uint8_t* data, size_t size) {
    static constexpr uint8_t kSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    return data && size >= 8 && std::memcmp(data, kSig, 8) == 0;
}

inline bool isJpegHeader(const uint8_t* data, size_t size) {
    return data && size >= 3 && data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF;
}

inline bool isSupportedImageMagic(const uint8_t* data, size_t size) {
    return isPngHeader(data, size) || isJpegHeader(data, size) || isWebpHeader(data, size);
}

// Decode full-resolution RGBA8 (honors sizeAllowed + BigDecode).
// When maxW/maxH > 0 and source exceeds them, downscales DIRECTLY from the
// stbi/WebP buffer before freeing it so a 4K image never occupies 2x33 MiB at once!
inline DecodedImage shrinkToFitPremul(const uint8_t* src, int sw, int sh, int maxW, int maxH);

inline DecodedImage decodeMemoryRaw(const uint8_t* bytes, size_t size, int maxW = 0, int maxH = 0) {
    DecodedImage out;
    if (!bytes || size < 8) return out;
    try {
        if (isWebpHeader(bytes, size)) {
            int w = 0, h = 0;
            if (!WebPGetInfo(bytes, size, &w, &h)) return out;
            if (!nxui::image::sizeAllowed(w, h, "webp")) return out;
            nxui::image::BigDecode guard(w, h);
            uint8_t* rgba = WebPDecodeRGBA(bytes, size, &w, &h);
            if (!rgba) return out;
            try {
                if ((maxW > 0 && w > maxW) || (maxH > 0 && h > maxH)) {
                    out = shrinkToFitPremul(rgba, w, h, maxW, maxH);
                } else {
                    out.width = w;
                    out.height = h;
                    out.rgba.assign(rgba, rgba + static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
                }
            } catch (const std::bad_alloc&) {
                out = {};
            }
            WebPFree(rgba);
            return out;
        }

        int w = 0, h = 0;
        if (!nxui::image::checkSize(bytes, size, w, h)) return out;
        nxui::image::BigDecode guard(w, h);
        int ch = 0;
        uint8_t* rgba = stbi_load_from_memory(bytes, static_cast<int>(size), &w, &h, &ch, 4);
        if (!rgba) return out;
        try {
            if ((maxW > 0 && w > maxW) || (maxH > 0 && h > maxH)) {
                out = shrinkToFitPremul(rgba, w, h, maxW, maxH);
            } else {
                out.width = w;
                out.height = h;
                out.rgba.assign(rgba, rgba + static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
            }
        } catch (const std::bad_alloc&) {
            out = {};
        }
        stbi_image_free(rgba);
        return out;
    } catch (const std::bad_alloc&) {
        return {};
    }
}

// Premultiplied-alpha downscale to fit within (maxW, maxH).
// Eliminates dark fringing halos on downscaled transparent PNG logos and
// uses area-box averaging when downscaling >= 2x to prevent aliasing.
inline DecodedImage shrinkToFitPremul(const uint8_t* src, int sw, int sh, int maxW, int maxH) {
    DecodedImage out;
    if (!src || sw <= 0 || sh <= 0) return out;
    if ((maxW <= 0 || sw <= maxW) && (maxH <= 0 || sh <= maxH)) {
        out.width = sw;
        out.height = sh;
        out.rgba.assign(src, src + static_cast<size_t>(sw) * static_cast<size_t>(sh) * 4u);
        return out;
    }

    float scale = 1.0f;
    if (maxW > 0) scale = std::min(scale, static_cast<float>(maxW) / static_cast<float>(sw));
    if (maxH > 0) scale = std::min(scale, static_cast<float>(maxH) / static_cast<float>(sh));
    const int dw = std::max(1, static_cast<int>(std::round(sw * scale)));
    const int dh = std::max(1, static_cast<int>(std::round(sh * scale)));
    out.width = dw;
    out.height = dh;
    out.rgba.resize(static_cast<size_t>(dw) * static_cast<size_t>(dh) * 4u);

    const size_t srcStride = static_cast<size_t>(sw) * 4u;

    if (sw >= dw * 2 || sh >= dh * 2) {
        // Premultiplied-alpha area box filter
        for (int y = 0; y < dh; ++y) {
            const int sy0 = static_cast<int>((static_cast<int64_t>(y) * sh) / dh);
            int sy1 = static_cast<int>((static_cast<int64_t>(y + 1) * sh) / dh);
            if (sy1 <= sy0) sy1 = std::min(sh, sy0 + 1);
            uint8_t* dst = out.rgba.data() + static_cast<size_t>(y) * static_cast<size_t>(dw) * 4u;

            for (int x = 0; x < dw; ++x) {
                const int sx0 = static_cast<int>((static_cast<int64_t>(x) * sw) / dw);
                int sx1 = static_cast<int>((static_cast<int64_t>(x + 1) * sw) / dw);
                if (sx1 <= sx0) sx1 = std::min(sw, sx0 + 1);

                uint64_t sumR = 0, sumG = 0, sumB = 0, sumA = 0, cnt = 0;
                for (int sy = sy0; sy < sy1; ++sy) {
                    const uint8_t* row = src + static_cast<size_t>(sy) * srcStride;
                    for (int sx = sx0; sx < sx1; ++sx) {
                        const uint8_t* p = row + static_cast<size_t>(sx) * 4u;
                        const uint64_t a = p[3];
                        sumR += static_cast<uint64_t>(p[0]) * a;
                        sumG += static_cast<uint64_t>(p[1]) * a;
                        sumB += static_cast<uint64_t>(p[2]) * a;
                        sumA += a;
                        ++cnt;
                    }
                }

                const uint64_t outA = cnt ? ((sumA + cnt / 2u) / cnt) : 0u;
                if (outA == 0u || sumA == 0u) {
                    dst[0] = dst[1] = dst[2] = dst[3] = 0u;
                } else {
                    dst[0] = static_cast<uint8_t>(std::min<uint64_t>(255u, (sumR + sumA / 2u) / sumA));
                    dst[1] = static_cast<uint8_t>(std::min<uint64_t>(255u, (sumG + sumA / 2u) / sumA));
                    dst[2] = static_cast<uint8_t>(std::min<uint64_t>(255u, (sumB + sumA / 2u) / sumA));
                    dst[3] = static_cast<uint8_t>(std::min<uint64_t>(255u, outA));
                }
                dst += 4;
            }
        }
        return out;
    }

    // Premultiplied-alpha fixed-point bilinear filter
    struct XTap { uint32_t o0, o1; uint32_t wx, iwx; };
    std::vector<XTap> xtap(static_cast<size_t>(dw));
    const float xRatio = static_cast<float>(sw) / static_cast<float>(dw);
    for (int x = 0; x < dw; ++x) {
        float fx = (x + 0.5f) * xRatio - 0.5f;
        if (fx < 0.f) fx = 0.f;
        int x0 = static_cast<int>(fx);
        int x1 = x0 + 1;
        if (x0 >= sw) x0 = sw - 1;
        if (x1 >= sw) x1 = sw - 1;
        uint32_t wx = static_cast<uint32_t>((fx - x0) * 256.f + 0.5f);
        if (wx > 256u) wx = 256u;
        xtap[static_cast<size_t>(x)] = {
            static_cast<uint32_t>(x0) * 4u, static_cast<uint32_t>(x1) * 4u, wx, 256u - wx
        };
    }

    const float yRatio = static_cast<float>(sh) / static_cast<float>(dh);
    for (int y = 0; y < dh; ++y) {
        float fy = (y + 0.5f) * yRatio - 0.5f;
        if (fy < 0.f) fy = 0.f;
        int y0 = static_cast<int>(fy);
        int y1 = y0 + 1;
        if (y0 >= sh) y0 = sh - 1;
        if (y1 >= sh) y1 = sh - 1;
        uint32_t wy = static_cast<uint32_t>((fy - y0) * 256.f + 0.5f);
        if (wy > 256u) wy = 256u;
        const uint32_t iwy = 256u - wy;

        const uint8_t* row0 = src + static_cast<size_t>(y0) * srcStride;
        const uint8_t* row1 = src + static_cast<size_t>(y1) * srcStride;
        uint8_t* dst = out.rgba.data() + static_cast<size_t>(y) * static_cast<size_t>(dw) * 4u;

        for (int x = 0; x < dw; ++x) {
            const auto& t = xtap[static_cast<size_t>(x)];
            const uint8_t* p00 = row0 + t.o0;
            const uint8_t* p10 = row0 + t.o1;
            const uint8_t* p01 = row1 + t.o0;
            const uint8_t* p11 = row1 + t.o1;

            const uint32_t w00 = t.iwx * iwy;
            const uint32_t w10 = t.wx  * iwy;
            const uint32_t w01 = t.iwx * wy;
            const uint32_t w11 = t.wx  * wy;

            const uint64_t wa00 = static_cast<uint64_t>(w00) * p00[3];
            const uint64_t wa10 = static_cast<uint64_t>(w10) * p10[3];
            const uint64_t wa01 = static_cast<uint64_t>(w01) * p01[3];
            const uint64_t wa11 = static_cast<uint64_t>(w11) * p11[3];
            const uint64_t sumWA = wa00 + wa10 + wa01 + wa11;

            const uint32_t outA = static_cast<uint32_t>((sumWA + 32768u) >> 16);
            if (outA == 0u || sumWA == 0u) {
                dst[0] = dst[1] = dst[2] = dst[3] = 0u;
            } else {
                const uint64_t r = (wa00 * p00[0] + wa10 * p10[0] + wa01 * p01[0] + wa11 * p11[0] + sumWA / 2u) / sumWA;
                const uint64_t g = (wa00 * p00[1] + wa10 * p10[1] + wa01 * p01[1] + wa11 * p11[1] + sumWA / 2u) / sumWA;
                const uint64_t b = (wa00 * p00[2] + wa10 * p10[2] + wa01 * p01[2] + wa11 * p11[2] + sumWA / 2u) / sumWA;
                dst[0] = static_cast<uint8_t>(std::min<uint64_t>(255u, r));
                dst[1] = static_cast<uint8_t>(std::min<uint64_t>(255u, g));
                dst[2] = static_cast<uint8_t>(std::min<uint64_t>(255u, b));
                dst[3] = static_cast<uint8_t>(std::min<uint32_t>(255u, outA));
            }
            dst += 4;
        }
    }
    return out;
}

inline DecodedImage decodeMemoryPremul(const uint8_t* bytes, size_t size, int maxW, int maxH) {
    DecodedImage raw = decodeMemoryRaw(bytes, size);
    if (!raw.valid()) return {};
    if ((maxW <= 0 || raw.width <= maxW) && (maxH <= 0 || raw.height <= maxH)) return raw;
    return shrinkToFitPremul(raw.rgba.data(), raw.width, raw.height, maxW, maxH);
}

// CardsNX transparent-edge detector: samples 64 edge pixels (16/side).
// Returns true if >= 60% of perimeter pixels are transparent (alpha < 40).
inline bool clearEdges(const DecodedImage& im) {
    if (!im.valid() || im.width < 2 || im.height < 2) return false;
    const int w = im.width;
    const int h = im.height;
    int clearCount = 0;
    constexpr int kPerSide = 16;
    auto sampleAlpha = [&](int x, int y) -> uint8_t {
        x = std::clamp(x, 0, w - 1);
        y = std::clamp(y, 0, h - 1);
        return im.rgba[(static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * 4u + 3u];
    };
    for (int i = 0; i < kPerSide; ++i) {
        const int x = (i * (w - 1)) / (kPerSide - 1);
        const int y = (i * (h - 1)) / (kPerSide - 1);
        if (sampleAlpha(x, 0) < 40)     ++clearCount;
        if (sampleAlpha(x, h - 1) < 40) ++clearCount;
        if (sampleAlpha(0, y) < 40)     ++clearCount;
        if (sampleAlpha(w - 1, y) < 40) ++clearCount;
    }
    return clearCount * 100 >= (kPerSide * 4) * 60;
}

// CardsNX DMCA / removed-notice & blank-placeholder detector.
// Rejects completely blank images and opaque flat-color banners (>80% within ±10 of dominant RGB555 bin).
inline bool removedNotice(const DecodedImage& im) {
    if (!im.valid() || im.width < 4 || im.height < 4) return true;
    const int w = im.width;
    const int h = im.height;
    constexpr int kGrid = 48;
    constexpr int kTotal = kGrid * kGrid;

    int visibleCount = 0;
    int opaqueCount = 0;
    std::vector<uint16_t> hist(32768u, 0u);

    struct Sample { uint8_t r, g, b; };
    std::vector<Sample> samples;
    samples.reserve(kTotal);

    for (int gy = 0; gy < kGrid; ++gy) {
        const int y = (gy * (h - 1)) / (kGrid - 1);
        const size_t rowOff = static_cast<size_t>(y) * static_cast<size_t>(w) * 4u;
        for (int gx = 0; gx < kGrid; ++gx) {
            const int x = (gx * (w - 1)) / (kGrid - 1);
            const uint8_t* p = im.rgba.data() + rowOff + static_cast<size_t>(x) * 4u;
            if (p[3] >= 16) ++visibleCount;
            if (p[3] >= 200) {
                ++opaqueCount;
                const uint32_t bin = (static_cast<uint32_t>(p[0] >> 3) << 10)
                                   | (static_cast<uint32_t>(p[1] >> 3) << 5)
                                   | static_cast<uint32_t>(p[2] >> 3);
                ++hist[bin];
                samples.push_back(Sample{p[0], p[1], p[2]});
            }
        }
    }

    // Completely invisible / empty PNG
    if (visibleCount < 4) return true;
    // Transparent clear logos aren't opaque flat-color DMCA notices
    if (opaqueCount * 100 < kTotal * 85) return false;

    uint32_t bestBin = 0;
    uint16_t bestCnt = 0;
    for (uint32_t b = 0; b < 32768u; ++b) {
        if (hist[b] > bestCnt) {
            bestCnt = hist[b];
            bestBin = b;
        }
    }
    const int domR = static_cast<int>(((bestBin >> 10) & 31u) * 8u + 4u);
    const int domG = static_cast<int>(((bestBin >> 5) & 31u) * 8u + 4u);
    const int domB = static_cast<int>((bestBin & 31u) * 8u + 4u);

    int flatCount = 0;
    for (const auto& s : samples) {
        if (std::abs(static_cast<int>(s.r) - domR) <= 10 &&
            std::abs(static_cast<int>(s.g) - domG) <= 10 &&
            std::abs(static_cast<int>(s.b) - domB) <= 10) {
            ++flatCount;
        }
    }
    return flatCount * 100 > static_cast<int>(samples.size()) * 80;
}

// HeliumNX edge flood-fill background removal for opaque logos (JPEG / solid-backdrop PNG).
// Only runs when the border is a uniform solid color; restores anti-aliased rim alpha cleanly
// while keeping interior black/white letter fills intact.
inline bool clearBackground(DecodedImage& im) {
    if (!im.valid() || im.width < 8 || im.height < 8) return false;
    if (clearEdges(im)) return false; // Already transparent!

    const int w = im.width;
    const int h = im.height;
    auto pxAt = [&](int x, int y) -> uint8_t* {
        return im.rgba.data() + (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * 4u;
    };

    // Sample 4 corners + edge midpoints to verify a consistent solid backdrop
    const std::array<std::pair<int, int>, 8> probes = {{
        {0, 0}, {w - 1, 0}, {0, h - 1}, {w - 1, h - 1},
        {w / 2, 0}, {w / 2, h - 1}, {0, h / 2}, {w - 1, h / 2}
    }};
    int sumR = 0, sumG = 0, sumB = 0, cornerOpaque = 0;
    for (int i = 0; i < 4; ++i) {
        const uint8_t* p = pxAt(probes[i].first, probes[i].second);
        if (p[3] >= 200) {
            sumR += p[0]; sumG += p[1]; sumB += p[2];
            ++cornerOpaque;
        }
    }
    if (cornerOpaque < 3) return false;
    const int bgR = sumR / cornerOpaque;
    const int bgG = sumG / cornerOpaque;
    const int bgB = sumB / cornerOpaque;

    auto maxDiffBg = [&](const uint8_t* p) -> int {
        return std::max({std::abs(static_cast<int>(p[0]) - bgR),
                         std::abs(static_cast<int>(p[1]) - bgG),
                         std::abs(static_cast<int>(p[2]) - bgB)});
    };

    int matchingProbes = 0;
    for (const auto& pt : probes) {
        const uint8_t* p = pxAt(pt.first, pt.second);
        if (p[3] >= 200 && maxDiffBg(p) <= 28) ++matchingProbes;
    }
    if (matchingProbes < 6) return false;

    const size_t total = static_cast<size_t>(w) * static_cast<size_t>(h);
    std::vector<uint8_t> mask(total, 0u); // 1 = flooded background
    std::vector<int> queue;
    queue.reserve(static_cast<size_t>(w + h) * 4u);

    auto trySeed = [&](int x, int y) {
        const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x);
        if (mask[idx]) return;
        const uint8_t* p = im.rgba.data() + idx * 4u;
        if (p[3] < 40 || maxDiffBg(p) <= 34) {
            mask[idx] = 1u;
            queue.push_back(static_cast<int>(idx));
        }
    };

    for (int x = 0; x < w; ++x) { trySeed(x, 0); trySeed(x, h - 1); }
    for (int y = 1; y < h - 1; ++y) { trySeed(0, y); trySeed(w - 1, y); }

    size_t head = 0;
    while (head < queue.size()) {
        const int idx = queue[head++];
        const int x = idx % w;
        const int y = idx / w;
        const int nx[4] = {x - 1, x + 1, x, x};
        const int ny[4] = {y, y, y - 1, y + 1};
        for (int k = 0; k < 4; ++k) {
            if (nx[k] < 0 || nx[k] >= w || ny[k] < 0 || ny[k] >= h) continue;
            const size_t nIdx = static_cast<size_t>(ny[k]) * static_cast<size_t>(w) + static_cast<size_t>(nx[k]);
            if (mask[nIdx]) continue;
            const uint8_t* p = im.rgba.data() + nIdx * 4u;
            if (p[3] < 40 || maxDiffBg(p) <= 34) {
                mask[nIdx] = 1u;
                queue.push_back(static_cast<int>(nIdx));
            }
        }
    }

    // Safety guard: abort if flood cleared <4% or >95% of image
    if (queue.size() * 100 < total * 4 || queue.size() * 100 > total * 95) return false;

    for (size_t i = 0; i < total; ++i) {
        if (mask[i]) {
            uint8_t* p = im.rgba.data() + i * 4u;
            p[0] = p[1] = p[2] = p[3] = 0u;
        }
    }

    // Anti-aliased rim alpha restoration on 1px boundary pixels adjacent to cleared background
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x);
            if (mask[idx]) continue;
            bool touchesBg = false;
            for (int dy = -1; dy <= 1 && !touchesBg; ++dy) {
                const int yy = y + dy;
                if (yy < 0 || yy >= h) continue;
                for (int dx = -1; dx <= 1; ++dx) {
                    const int xx = x + dx;
                    if (xx < 0 || xx >= w) continue;
                    if (mask[static_cast<size_t>(yy) * static_cast<size_t>(w) + static_cast<size_t>(xx)]) {
                        touchesBg = true;
                        break;
                    }
                }
            }
            if (!touchesBg) continue;
            uint8_t* p = im.rgba.data() + idx * 4u;
            const int d = maxDiffBg(p);
            if (d < 96 && p[3] > 0) {
                const int a = std::clamp((d * 255) / 96, 1, 255);
                auto unblend = [&](int c, int bg) -> uint8_t {
                    const int v = bg + ((c - bg) * 255) / a;
                    return static_cast<uint8_t>(std::clamp(v, 0, 255));
                };
                p[0] = unblend(p[0], bgR);
                p[1] = unblend(p[1], bgG);
                p[2] = unblend(p[2], bgB);
                p[3] = static_cast<uint8_t>((static_cast<int>(p[3]) * a) / 255);
            }
        }
    }
    return true;
}

// HeliumNX transparent-border trim (alpha <= 8) so clear logos size consistently.
inline bool trimClear(DecodedImage& im, int pad = 2) {
    if (!im.valid() || im.width < 2 || im.height < 2) return false;
    const int w = im.width;
    const int h = im.height;
    int minX = w, minY = h, maxX = -1, maxY = -1;

    for (int y = 0; y < h; ++y) {
        const uint8_t* row = im.rgba.data() + static_cast<size_t>(y) * static_cast<size_t>(w) * 4u;
        for (int x = 0; x < w; ++x) {
            if (row[static_cast<size_t>(x) * 4u + 3u] > 8u) {
                if (x < minX) minX = x;
                if (x > maxX) maxX = x;
                if (y < minY) minY = y;
                if (y > maxY) maxY = y;
            }
        }
    }
    if (maxX < minX || maxY < minY) return false;

    minX = std::max(0, minX - pad);
    minY = std::max(0, minY - pad);
    maxX = std::min(w - 1, maxX + pad);
    maxY = std::min(h - 1, maxY + pad);

    const int nw = maxX - minX + 1;
    const int nh = maxY - minY + 1;
    if (nw >= w - 1 && nh >= h - 1) return false;

    std::vector<uint8_t> cropped(static_cast<size_t>(nw) * static_cast<size_t>(nh) * 4u);
    const size_t srcStride = static_cast<size_t>(w) * 4u;
    const size_t dstStride = static_cast<size_t>(nw) * 4u;
    for (int y = 0; y < nh; ++y) {
        const uint8_t* srcRow = im.rgba.data() + static_cast<size_t>(minY + y) * srcStride + static_cast<size_t>(minX) * 4u;
        uint8_t* dstRow = cropped.data() + static_cast<size_t>(y) * dstStride;
        std::memcpy(dstRow, srcRow, dstStride);
    }
    im.width = nw;
    im.height = nh;
    im.rgba = std::move(cropped);
    return true;
}

// HeliumNX subject-aware horizontal focus score (0..1) using squared luminance gradient energy.
inline float busiestX(const DecodedImage& im) {
    if (!im.valid() || im.width < 4 || im.height < 4) return 0.5f;
    const int w = im.width;
    const int h = im.height;
    const int y0 = std::max(1, h / 8);
    const int y1 = std::min(h - 1, h - h / 8);
    const int yStep = std::max(1, (y1 - y0) / 128);
    const int xStep = std::max(1, w / 256);
    const size_t stride = static_cast<size_t>(w) * 4u;

    auto lumAt = [&](int x, int y) -> int {
        const uint8_t* p = im.rgba.data() + static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4u;
        return (77 * static_cast<int>(p[0]) + 150 * static_cast<int>(p[1]) + 29 * static_cast<int>(p[2])) >> 8;
    };

    double weightedX = 0.0;
    double totalEnergy = 0.0;
    for (int x = 1; x < w - 1; x += xStep) {
        double colEnergy = 0.0;
        for (int y = y0; y < y1; y += yStep) {
            const int gx = lumAt(x + 1, y) - lumAt(x - 1, y);
            const int gy = lumAt(x, y + 1) - lumAt(x, y - 1);
            colEnergy += static_cast<double>(gx * gx + gy * gy);
        }
        weightedX += static_cast<double>(x) * colEnergy;
        totalEnergy += colEnergy;
    }
    if (totalEnergy < 100.0) return 0.5f;
    return std::clamp(static_cast<float>(weightedX / (totalEnergy * static_cast<double>(w))), 0.0f, 1.0f);
}

// Crop wide/tall heroes toward target aspect (16:9) framing busiestX() at 0.58 * view
// (leaving left side cleaner for clear logos / pills), then downscale to fit targetW x targetH.
inline DecodedImage cropAndScaleHero(const DecodedImage& src, int targetW, int targetH) {
    if (!src.valid() || targetW <= 0 || targetH <= 0) return {};
    const int sw = src.width;
    const int sh = src.height;
    const float targetAspect = static_cast<float>(targetW) / static_cast<float>(targetH);
    const float srcAspect = static_cast<float>(sw) / static_cast<float>(sh);

    int x0 = 0, y0 = 0, cw = sw, ch = sh;
    if (srcAspect > targetAspect * 1.06f) {
        // Ultra-wide hero (e.g. 1920x620): subject-aware horizontal crop framed at 0.58 * view
        cw = std::clamp(static_cast<int>(std::round(sh * targetAspect)), 1, sw);
        const float cx = busiestX(src) * static_cast<float>(sw);
        x0 = std::clamp(static_cast<int>(std::round(cx - 0.58f * static_cast<float>(cw))), 0, sw - cw);
    } else if (srcAspect < targetAspect * 0.94f) {
        // Taller than target: bias slightly upward (0.42) to keep character faces/skies framed
        ch = std::clamp(static_cast<int>(std::round(sw / targetAspect)), 1, sh);
        y0 = std::clamp(static_cast<int>(std::round(static_cast<float>(sh - ch) * 0.42f)), 0, sh - ch);
    }

    if (x0 == 0 && y0 == 0 && cw == sw && ch == sh) {
        return shrinkToFit(src.rgba.data(), sw, sh, targetW, targetH);
    }

    DecodedImage cropped;
    cropped.width = cw;
    cropped.height = ch;
    cropped.rgba.resize(static_cast<size_t>(cw) * static_cast<size_t>(ch) * 4u);
    const size_t srcStride = static_cast<size_t>(sw) * 4u;
    const size_t dstStride = static_cast<size_t>(cw) * 4u;
    for (int y = 0; y < ch; ++y) {
        const uint8_t* sRow = src.rgba.data() + static_cast<size_t>(y0 + y) * srcStride + static_cast<size_t>(x0) * 4u;
        uint8_t* dRow = cropped.rgba.data() + static_cast<size_t>(y) * dstStride;
        std::memcpy(dRow, sRow, dstStride);
    }
    return shrinkToFit(cropped.rgba.data(), cw, ch, targetW, targetH);
}

// CardsNX seedOf()-style 24-bin HSL vibrancy histogram on a ~2048-pixel strided grid.
// Returns a rich harmonious accent color (alpha = 1.0) or transparent {0,0,0,0} if invalid.
inline nxui::Color extractAccentColor(const DecodedImage& im) {
    if (!im.valid()) return nxui::Color{0.f, 0.f, 0.f, 0.f};
    const size_t totalPx = static_cast<size_t>(im.width) * static_cast<size_t>(im.height);
    if (totalPx == 0) return nxui::Color{0.f, 0.f, 0.f, 0.f};

    const size_t step = std::max<size_t>(1u, totalPx / 2048u);
    constexpr int kBins = 24;
    constexpr float kTwoPi = 6.28318530718f;

    std::array<float, kBins> wBin{};
    std::array<float, kBins> cosSum{};
    std::array<float, kBins> sinSum{};
    std::array<float, kBins> sSum{};
    std::array<float, kBins> lSum{};

    double avgR = 0.0, avgG = 0.0, avgB = 0.0;
    size_t opaqueCnt = 0;

    for (size_t i = 0; i < totalPx; i += step) {
        const uint8_t* p = im.rgba.data() + i * 4u;
        if (p[3] < 128u) continue;
        const float r = static_cast<float>(p[0]) * (1.0f / 255.0f);
        const float g = static_cast<float>(p[1]) * (1.0f / 255.0f);
        const float b = static_cast<float>(p[2]) * (1.0f / 255.0f);
        avgR += r; avgG += g; avgB += b;
        ++opaqueCnt;

        float h = 0.f, s = 0.f, l = 0.f;
        nxui::Color(r, g, b, 1.f).toHSL(h, s, l);
        if (s >= 0.25f && l >= 0.12f && l <= 0.88f) {
            const float w = s * (1.0f - std::fabs(l - 0.5f));
            const int bin = std::clamp(static_cast<int>(h * static_cast<float>(kBins)), 0, kBins - 1);
            const float ang = h * kTwoPi;
            wBin[bin]   += w;
            cosSum[bin] += std::cos(ang) * w;
            sinSum[bin] += std::sin(ang) * w;
            sSum[bin]   += s * w;
            lSum[bin]   += l * w;
        }
    }

    if (opaqueCnt == 0) return nxui::Color{0.f, 0.f, 0.f, 0.f};

    int bestBin = 0;
    float bestSmooth = -1.f;
    for (int b = 0; b < kBins; ++b) {
        const float sm = wBin[b] + 0.5f * (wBin[(b + kBins - 1) % kBins] + wBin[(b + 1) % kBins]);
        if (sm > bestSmooth) {
            bestSmooth = sm;
            bestBin = b;
        }
    }

    if (bestSmooth > 0.01f && wBin[bestBin] > 0.001f) {
        const int bPrev = (bestBin + kBins - 1) % kBins;
        const int bNext = (bestBin + 1) % kBins;
        const float tw = wBin[bestBin] + 0.5f * (wBin[bPrev] + wBin[bNext]);
        const float cSum = cosSum[bestBin] + 0.5f * (cosSum[bPrev] + cosSum[bNext]);
        const float siSum = sinSum[bestBin] + 0.5f * (sinSum[bPrev] + sinSum[bNext]);
        float hue = std::atan2(siSum, cSum) / kTwoPi;
        if (hue < 0.f) hue += 1.f;
        const float sat = std::clamp((sSum[bestBin] + 0.5f * (sSum[bPrev] + sSum[bNext])) / tw, 0.45f, 0.90f);
        const float lit = std::clamp((lSum[bestBin] + 0.5f * (lSum[bPrev] + lSum[bNext])) / tw, 0.44f, 0.64f);
        return nxui::Color::fromHSL(hue, sat, lit, 1.0f);
    }

    // Monochrome / desaturated art fallback
    float h = 0.f, s = 0.f, l = 0.f;
    nxui::Color(static_cast<float>(avgR / opaqueCnt),
                static_cast<float>(avgG / opaqueCnt),
                static_cast<float>(avgB / opaqueCnt), 1.f).toHSL(h, s, l);
    return nxui::Color::fromHSL(h, std::clamp(s, 0.0f, 0.35f), std::clamp(l, 0.46f, 0.64f), 1.0f);
}

} // namespace chrysalis::img
