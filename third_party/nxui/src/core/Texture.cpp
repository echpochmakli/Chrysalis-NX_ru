#include <nxui/core/Texture.hpp>
#include <nxui/core/GpuDevice.hpp>
#include <nxui/core/Renderer.hpp>

#include <nxui/core/ImageDecode.hpp> // before the implementation below
#define STB_IMAGE_IMPLEMENTATION
#include <stb_image.h>

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <algorithm>

namespace nxui {

Texture::Texture(Texture&& o) noexcept
    : m_image(o.m_image)
    , m_mem(std::move(o.m_mem))
    , m_allocSize(o.m_allocSize)
    , m_gpu(o.m_gpu), m_renderer(o.m_renderer)
    , m_width(o.m_width), m_height(o.m_height)
    , m_slot(o.m_slot), m_valid(o.m_valid) {
    o.m_width = o.m_height = 0;
    o.m_slot = -1;
    o.m_valid = false;
    o.m_allocSize = 0;
    o.m_gpu = nullptr;
    o.m_renderer = nullptr;
}

Texture& Texture::operator=(Texture&& o) noexcept {
    if (this == &o) return *this;
    retireGpuResources();
    m_mem = nullptr;
    m_image = o.m_image;
    m_mem = std::move(o.m_mem);
    m_width = o.m_width;
    m_height = o.m_height;
    m_slot = o.m_slot;
    m_valid = o.m_valid;
    m_allocSize = o.m_allocSize;
    m_gpu = o.m_gpu;
    m_renderer = o.m_renderer;
    o.m_width = o.m_height = 0;
    o.m_slot = -1;
    o.m_valid = false;
    o.m_allocSize = 0;
    o.m_gpu = nullptr;
    o.m_renderer = nullptr;
    return *this;
}

// Giving a descriptor slot and an image back is not free at any moment: the
// frame already handed to the GPU still samples that image through that slot.
// releaseSlot puts the index straight back on the renderer's free list, so the
// next texture loaded claims it and rewrites the descriptor, and destroying the
// UniqueMemBlock returns the pixels themselves. Do that mid-frame and the GPU
// reads a descriptor pointing at memory that is no longer there: the frame
// comes out as noise and deko3d ends the process with svcBreak.
//
// That is the theme-switch crash. Changing theme re-primes the installed
// previews, each one move-assigned over the texture the current frame is
// drawing. The user's file was never corrupt -- both default covers are the
// same 1280x720 JPEG, and his copy is byte-for-byte the right size.
//
// The wait only happens when there is something live to retire, which is a
// theme change or a cache eviction, not every frame.
void Texture::retireGpuResources() {
    const bool holdsMemory = m_gpu && m_mem && m_allocSize > 0;
    if (m_slot < 0 && !holdsMemory)
        return;
    // Defer both descriptor slot and dk::MemBlock release by 4 frames so
    // texture evictions & Hero/Logo swaps NEVER stall the UI thread with gpu.waitIdle()!
    if (m_renderer && m_slot >= 0)
        m_renderer->releaseTextureSlot(m_slot);
    m_slot = -1;
    if (holdsMemory)
        m_gpu->deferFreeImageMemory(std::move(m_mem), m_allocSize);
    m_mem = nullptr;
    m_allocSize = 0;
    m_valid = false;
}

Texture::~Texture() {
    retireGpuResources();
}

bool Texture::loadFromPixels(GpuDevice& gpu, Renderer& ren,
                             const uint8_t* rgba, int w, int h)
{
    // deko3d does not return an error for dimensions it cannot lay out: it
    // calls svcBreak, which kills the process mid-frame. Validate BEFORE
    // clearing m_slot / m_allocSize so invalid dimensions or null pixel data
    // NEVER leak descriptor slots or GpuDevice::m_imageMemUsed.
    constexpr int kMaxSide = 16384;
    if (!rgba || w <= 0 || h <= 0 || w > kMaxSide || h > kMaxSide) {
        std::printf("[Texture] refusing %dx%d image (rgba=%p)\n",
                    w, h, static_cast<const void*>(rgba));
        retireGpuResources();
        m_mem = nullptr;
        m_width = m_height = 0;
        return false;
    }

    // Retire any live descriptor slot + MemBlock into the 4-frame deferred queue
    // (ZERO gpu.waitIdle() stall while scrolling HOME!).
    if (m_slot >= 0 || m_mem) {
        retireGpuResources();
    }

    m_gpu = &gpu;
    m_renderer = &ren;
    m_valid = false;
    m_slot  = -1;
    m_allocSize = 0;
    m_width  = w;
    m_height = h;

    dk::ImageLayout layout;
    dk::ImageLayoutMaker{gpu.device()}
        .setFlags(0)
        .setFormat(DkImageFormat_RGBA8_Unorm)
        .setDimensions(w, h)
        .initialize(layout);

    const uint32_t needed = layout.getSize();
    m_mem = gpu.allocImageMemoryOwned(needed);
    if (!m_mem) {
        std::printf("[Texture] allocImageMemory FAILED (%dx%d) — GPU budget exhausted\n", w, h);
        m_valid = false;
        m_slot = -1;
        m_allocSize = 0;
        m_width = m_height = 0;
        return false;
    }
    m_allocSize = needed;

    m_image.initialize(layout, m_mem, 0);

    const uint64_t byteSize64 = static_cast<uint64_t>(w) * static_cast<uint64_t>(h) * 4ULL;
    if (byteSize64 > UINT32_MAX ||
        !gpu.uploadTexture(m_image, rgba, static_cast<uint32_t>(byteSize64), w, h)) {
        std::printf("[Texture] uploadTexture FAILED (%dx%d)\n", w, h);
        retireGpuResources();
        m_width = m_height = 0;
        return false;
    }

    dk::ImageView view{m_image};
    m_slot = ren.registerTexture(view);
    if (m_slot < 0) {
        // Emergency reclaim of deferred descriptor slots if all 2048 were burst-allocated
        gpu.waitForTextureUploads();
        gpu.waitIdle();
        ren.reclaimReleasedTextureSlotsAfterIdle();
        m_slot = ren.registerTexture(view);
    }
    if (m_slot < 0) {
        std::printf("[Texture] registerTexture FAILED (%dx%d) — descriptor pool full\n", w, h);
        retireGpuResources();
        m_width = m_height = 0;
        return false;
    }
    m_valid = true;
    return true;
}

bool Texture::loadFromPixelsPooled(GpuDevice& gpu, Renderer& ren,
                                    const uint8_t* rgba, int w, int h)
{
    constexpr int kMaxSide = 16384;
    if (!rgba || w <= 0 || h <= 0 || w > kMaxSide || h > kMaxSide) {
        std::printf("[Texture] refusing pooled %dx%d image (rgba=%p)\n",
                    w, h, static_cast<const void*>(rgba));
        retireGpuResources();
        m_mem = nullptr;
        m_width = m_height = 0;
        return false;
    }

    retireGpuResources();
    m_mem = nullptr;

    m_gpu = &gpu;
    m_renderer = &ren;
    m_valid = false;
    m_slot  = -1;
    m_width  = w;
    m_height = h;

    dk::ImageLayout layout;
    dk::ImageLayoutMaker{gpu.device()}
        .setFlags(0)
        .setFormat(DkImageFormat_RGBA8_Unorm)
        .setDimensions(w, h)
        .initialize(layout);

    auto alloc = gpu.allocImageFromPool(layout.getSize(), layout.getAlignment());
    if (!alloc.valid()) {
        std::printf("[Texture] pool alloc FAILED (%dx%d) — budget exhausted\n", w, h);
        // Half a texture is worse than none: it can still be bound and drawn.
        m_valid = false;
        m_width = m_height = 0;
        return false;
    }
    // m_mem stays empty — pool owns the memory.
    m_image.initialize(layout, alloc.block, alloc.offset);

    const uint64_t byteSize64 = static_cast<uint64_t>(w) * static_cast<uint64_t>(h) * 4ULL;
    if (byteSize64 > UINT32_MAX ||
        !gpu.uploadTexture(m_image, rgba, static_cast<uint32_t>(byteSize64), w, h)) {
        std::printf("[Texture] uploadTexture FAILED (%dx%d)\n", w, h);
        // Half a texture is worse than none: it can still be bound and drawn.
        m_valid = false;
        m_width = m_height = 0;
        return false;
    }

    dk::ImageView view{m_image};
    m_slot = ren.registerTexture(view);
    if (m_slot < 0) {
        std::printf("[Texture] registerTexture FAILED (%dx%d) — descriptor pool full\n", w, h);
        // Half a texture is worse than none: it can still be bound and drawn.
        m_valid = false;
        m_width = m_height = 0;
        return false;
    }
    m_valid = true;
    return true;
}

bool Texture::loadFromFile(GpuDevice& gpu, Renderer& ren, const std::string& path, int maxSide) {
    // Size read first, over 4 MP refused, then shrunk to maxSide (ImageDecode.hpp).
    int w = 0, h = 0;
    uint8_t* data = image::decodeFile(path.c_str(), maxSide, w, h);
    if (!data) {
        // Half a texture is worse than none: it can still be bound and drawn.
        m_valid = false;
        return false;
    }
    bool ok = loadFromPixels(gpu, ren, data, w, h);
    // stbi_image_free uses free(), and malloc'd data also uses free()
    std::free(data);
    return ok;
}

bool Texture::loadFromMemory(GpuDevice& gpu, Renderer& ren,
                             const uint8_t* data, size_t dataSize, int maxSide)
{
    int w = 0, h = 0;
    uint8_t* pixels = image::decodeMemory(data, dataSize, maxSide, w, h);
    if (!pixels) return false;

    bool ok = loadFromPixels(gpu, ren, pixels, w, h);
    std::free(pixels);
    return ok;
}

bool Texture::loadFromSurface(GpuDevice& gpu, Renderer& ren,
                              const uint8_t* data, int w, int h, int pitch)
{
    constexpr int kMaxSide = 16384;
    if (!data || w <= 0 || h <= 0 || w > kMaxSide || h > kMaxSide || pitch < w * 4) {
        std::printf("[Texture] refusing surface %dx%d pitch=%d data=%p\n",
                    w, h, pitch, static_cast<const void*>(data));
        retireGpuResources();
        m_mem = nullptr;
        m_width = m_height = 0;
        return false;
    }
    // Convert to tightly packed RGBA if pitch != w*4
    if (pitch == w * 4) {
        return loadFromPixels(gpu, ren, data, w, h);
    }
    const std::size_t rowBytes = static_cast<std::size_t>(w) * 4u;
    std::vector<uint8_t> tight(rowBytes * static_cast<std::size_t>(h));
    for (int y = 0; y < h; ++y)
        std::memcpy(tight.data() + static_cast<std::size_t>(y) * rowBytes,
                    data + static_cast<std::size_t>(y) * static_cast<std::size_t>(pitch),
                    rowBytes);
    return loadFromPixels(gpu, ren, tight.data(), w, h);
}

} // namespace nxui

#include "GifDecode.inl"
