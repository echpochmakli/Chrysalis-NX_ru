#pragma once
#include <nxui/core/ImageDecode.hpp>
#include <webp/decode.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace cocoon::img {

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
    if (::fstat(fd, &st) != 0 || st.st_size <= 8 || st.st_size > 24 * 1024 * 1024) {
        ::close(fd);
        return {};
    }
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
}

} // namespace cocoon::img
