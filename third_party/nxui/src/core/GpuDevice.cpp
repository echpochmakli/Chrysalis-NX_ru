#include <nxui/core/GpuDevice.hpp>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <array>
#include <cstdarg>
#ifdef NXUI_BACKEND_DEKO3D
#include <malloc.h>
#include <unistd.h>
#endif

#ifdef NXUI_BACKEND_DEKO3D
extern "C" {
    void __nx_win_exit(void);
    void __nx_win_init(void);
    // Weak in libnx (0): __nx_win_init opens this managed layer id.
    extern u64 __nx_vi_layer_id;
    extern char* fake_heap_start;
    extern char* fake_heap_end;
}
#endif

namespace nxui {

void GpuDevice::logGpu(const char* fmt, ...) {
    char buf[256];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (s_logSink) s_logSink(buf);
    else std::fprintf(stderr, "%s\n", buf);
}

static void dkDebugCallback(void* userData, const char* context, DkResult result,
                            const char* message) {
    (void)userData;
    GpuDevice::logGpu("[GpuDevice] deko3d ctx=%s result=%d msg=%s",
                      context ? context : "?", (int)result, message ? message : "");
}

bool GpuDevice::initialize() {
    // Measure actual granted process heap (NOT InfoType_TotalMemorySize, which
    // reports the process ceiling even when Switch 1 + sysmodules + a suspended
    // game leave only 64-128 MiB in the Applet Pool!).
    size_t heapBytes = 0;
    if (fake_heap_end > fake_heap_start) {
        heapBytes = static_cast<size_t>(fake_heap_end - fake_heap_start);
    } else {
        u64 total = 0, used = 0;
        if (R_SUCCEEDED(svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0)) &&
            R_SUCCEEDED(svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0)) &&
            total > used) {
            heapBytes = static_cast<size_t>(total - used);
        }
    }

    uint32_t stagingBytes = kUploadStagingBytes; // 4 MiB on 176+ MiB heaps
    if (heapBytes >= 240u * 1024u * 1024u) {
        m_imageBudget    = 56ull * 1024ull * 1024ull;
        m_cpuHeapReserve = 28ull * 1024ull * 1024ull;
        stagingBytes     = 4u * 1024u * 1024u;
    } else if (heapBytes >= 176u * 1024u * 1024u) {
        m_imageBudget    = 44ull * 1024ull * 1024ull;
        m_cpuHeapReserve = 22ull * 1024ull * 1024ull;
        stagingBytes     = 4u * 1024u * 1024u;
    } else if (heapBytes >= 120u * 1024u * 1024u) {
        m_imageBudget    = 32ull * 1024ull * 1024ull;
        m_cpuHeapReserve = 14ull * 1024ull * 1024ull;
        stagingBytes     = 2u * 1024u * 1024u;
    } else if (heapBytes > 0) {
        // Switch 1 tight 64-96 MiB Applet Pool (heavy game suspended + sysmodules):
        // 1 MiB per staging slot saves 6 MiB immediately; strip uploads handle full 1280x720!
        m_imageBudget    = 22ull * 1024ull * 1024ull;
        m_cpuHeapReserve = 8ull * 1024ull * 1024ull;
        stagingBytes     = 1u * 1024u * 1024u;
    } else {
        m_imageBudget    = kDefaultImageBudget;
        m_cpuHeapReserve = 20ull * 1024ull * 1024ull;
    }

    m_dev   = dk::DeviceMaker{}.setCbDebug(dkDebugCallback).create();
    if (!m_dev) return false;
    m_queue = dk::QueueMaker{m_dev}.setFlags(DkQueueFlags_Graphics).create();
    if (!m_queue) return false;

    for (int i = 0; i < NUM_FB; ++i) {
        if (!m_cmdPool[i].create(m_dev, CMD_BUF_SIZE, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached))
            return false;
        m_cmdbuf[i] = dk::CmdBufMaker{m_dev}.create();
        m_cmdbuf[i].addMemory(m_cmdPool[i].block, 0, CMD_BUF_SIZE);
    }

    for (int i = 0; i < NUM_UPLOAD_SLOTS; ++i) {
        auto& slot = m_uploadSlots[i];
        if (!slot.cmdPool.create(m_dev, kUploadCmdBufSize,
                                 DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached)) {
            return false;
        }
        slot.cmdbuf = dk::CmdBufMaker{m_dev}.create();
        slot.cmdbuf.addMemory(slot.cmdPool.block, 0, kUploadCmdBufSize);
        if (!slot.stagingPool.create(m_dev, stagingBytes,
                                     DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached)) {
            if (!slot.stagingPool.create(m_dev, 1u * 1024u * 1024u,
                                         DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached)) {
                return false;
            }
        }
        slot.inFlight = false;
    }
    m_uploadSlot = 0;
    m_uploadBatchActive = false;
    m_uploadBatchCount = 0;
    m_frameCount = 0;

    if (!m_codePool.create(m_dev, CODE_POOL_SIZE,
            DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code)) {
        return false;
    }

    uint32_t dataSize = 0;
    for (int i = 0; i < NUM_FB; ++i) {
        dataSize += VTX_BUF_SIZE + 256;
        dataSize += IDX_BUF_SIZE + 256;
        dataSize += VS_UBO_SIZE + 256;
        dataSize += FS_UBO_SIZE * FS_UBO_RING + 256;
    }
    dataSize += MAX_TEXTURES * sizeof(DkImageDescriptor) + DK_IMAGE_DESCRIPTOR_ALIGNMENT;
    dataSize += MAX_SAMPLERS * sizeof(DkSamplerDescriptor) + DK_SAMPLER_DESCRIPTOR_ALIGNMENT;
    dataSize = (dataSize + kGpuAlign - 1) & ~(kGpuAlign - 1);
    if (!m_dataPool.create(m_dev, dataSize, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached)) {
        return false;
    }

    for (int i = 0; i < NUM_FB; ++i) {
        m_vtxOff[i]   = m_dataPool.alloc(VTX_BUF_SIZE, 256);
        m_idxOff[i]   = m_dataPool.alloc(IDX_BUF_SIZE, 256);
        m_vsUboOff[i] = m_dataPool.alloc(VS_UBO_SIZE, DK_UNIFORM_BUF_ALIGNMENT);
        m_fsUboOff[i] = m_dataPool.alloc(FS_UBO_SIZE * FS_UBO_RING, DK_UNIFORM_BUF_ALIGNMENT);
    }
    m_imgDescOff = m_dataPool.alloc(MAX_TEXTURES * sizeof(DkImageDescriptor), DK_IMAGE_DESCRIPTOR_ALIGNMENT);
    m_samDescOff = m_dataPool.alloc(MAX_SAMPLERS * sizeof(DkSamplerDescriptor), DK_SAMPLER_DESCRIPTOR_ALIGNMENT);

    if (!createFramebuffers()) return false;
    if (!createDepthStencil()) return false;
    // Offscreen blur targets are optional on ultra-tight Switch 1 pools
    createOffscreenTargets();

    std::array<DkImage const*, NUM_FB> fbArray;
    for (int i = 0; i < NUM_FB; ++i) fbArray[i] = &m_fbImages[i];
    m_swapchain = dk::SwapchainMaker{m_dev, nwindowGetDefault(), fbArray}.create();
    if (!m_swapchain) return false;

    return true;
}

bool GpuDevice::createFramebuffers() {
    dk::ImageLayout fbLayout;
    dk::ImageLayoutMaker{m_dev}
        .setFlags(DkImageFlags_UsageRender | DkImageFlags_UsagePresent |
                  DkImageFlags_Usage2DEngine | DkImageFlags_HwCompression)
        .setFormat(DkImageFormat_RGBA8_Unorm)
        .setDimensions(FB_WIDTH, FB_HEIGHT)
        .initialize(fbLayout);

    uint64_t fbSize  = fbLayout.getSize();
    uint64_t fbAlign = fbLayout.getAlignment();
    uint32_t totalFb = 0;
    for (int i = 0; i < NUM_FB; ++i) {
        totalFb = (totalFb + fbAlign - 1) & ~(fbAlign - 1);
        totalFb += fbSize;
    }
    if (!m_fbPool.create(m_dev, totalFb, DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image))
        return false;

    uint32_t off = 0;
    for (int i = 0; i < NUM_FB; ++i) {
        off = (off + fbAlign - 1) & ~(fbAlign - 1);
        m_fbImages[i].initialize(fbLayout, m_fbPool.block, off);
        off += fbSize;
    }
    return true;
}

bool GpuDevice::createDepthStencil() {
    dk::ImageLayout dsLayout;
    dk::ImageLayoutMaker{m_dev}
        .setFlags(DkImageFlags_UsageRender | DkImageFlags_HwCompression)
        .setFormat(DkImageFormat_S8)
        .setDimensions(FB_WIDTH, FB_HEIGHT)
        .initialize(dsLayout);

    uint32_t dsSize = dsLayout.getSize();
    dsSize = (dsSize + kGpuAlign - 1) & ~(kGpuAlign - 1);
    if (!m_dsPool.create(m_dev, dsSize, DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image))
        return false;
    m_dsImage.initialize(dsLayout, m_dsPool.block, 0);
    return true;
}

bool GpuDevice::createOffscreenTargets() {
    m_offscreenReady = false;
    // Half-resolution offscreen targets for blur (640x360)
    constexpr uint32_t offW = FB_WIDTH / 2;
    constexpr uint32_t offH = FB_HEIGHT / 2;

    dk::ImageLayout offLayout;
    dk::ImageLayoutMaker{m_dev}
        .setFlags(DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine)
        .setFormat(DkImageFormat_RGBA8_Unorm)
        .setDimensions(offW, offH)
        .initialize(offLayout);

    uint64_t offSize  = offLayout.getSize();
    uint64_t offAlign = offLayout.getAlignment();
    uint32_t totalOff = 0;
    for (int i = 0; i < NUM_OFFSCREEN; ++i) {
        totalOff = (totalOff + offAlign - 1) & ~(offAlign - 1);
        totalOff += offSize;
    }
    if (!hasSafeProcessHeadroom(totalOff) ||
        !m_offPool.create(m_dev, totalOff, DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image)) {
        return false;
    }

    uint32_t off = 0;
    for (int i = 0; i < NUM_OFFSCREEN; ++i) {
        off = (off + offAlign - 1) & ~(offAlign - 1);
        m_offImages[i].initialize(offLayout, m_offPool.block, off);
        off += offSize;
    }
    m_offscreenReady = true;
    return true;
}

size_t GpuDevice::freeHeapBytes() {
    size_t unclaimed = 0;
    if (fake_heap_end > fake_heap_start) {
        char* curBrk = static_cast<char*>(::sbrk(0));
        if (curBrk && curBrk != reinterpret_cast<char*>(-1) &&
            curBrk >= fake_heap_start && curBrk <= fake_heap_end) {
            unclaimed = static_cast<size_t>(fake_heap_end - curBrk);
        }
    }
    const struct mallinfo mi = ::mallinfo();
    return unclaimed + static_cast<size_t>(mi.fordblks);
}

bool GpuDevice::hasSafeProcessHeadroom(uint32_t bytes) const {
    if (bytes == 0 || bytes > UINT32_MAX - (kGpuAlign * 2u))
        return false;
    const uint32_t aligned = (bytes + kGpuAlign - 1) & ~(kGpuAlign - 1);
    u64 total = 0, used = 0;
    if (R_SUCCEEDED(svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0)) &&
        R_SUCCEEDED(svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0)) &&
        total > used) {
        const u64 headroom = m_allocationHeadroom;
        const u64 freeMemory = total - used;
        if (freeMemory < static_cast<u64>(aligned) + headroom)
            return false;
    }
    // Check TRUE remaining space inside newlib's fixed fake_heap arena so GPU
    // dkMemBlock allocations can NEVER starve CPU worker threads (SteamGridDB,
    // AlbumManager, Discord, audio) into std::bad_alloc!
    if (fake_heap_end > fake_heap_start) {
        const size_t freeHeap = freeHeapBytes();
        if (freeHeap < static_cast<size_t>(aligned) + static_cast<size_t>(m_cpuHeapReserve))
            return false;
    }
    // Probe memalign BEFORE calling into deko3d (exact allocator used by
    // dk::detail::Device::allocMem, +4 KiB for deko3d metadata):
    // deko3d calls RaiseError(DkResult_OutOfMemory = 2359-0003) -> svcBreak
    // unconditionally if allocation fails due to heap exhaustion OR fragmentation!
    void* probe = ::memalign(kGpuAlign, static_cast<size_t>(aligned) + kGpuAlign);
    if (!probe) return false;
    std::free(probe);
    return true;
}

int GpuDevice::beginFrame() {
    if (!m_swapchain || !m_queue) return -1;
    m_slot = m_queue.acquireImage(m_swapchain);
    if (m_slot < 0 || m_slot >= NUM_FB) {
        m_slot = -1;
        return -1;
    }
    ++m_frameCount;

    // Wait for the GPU to finish the PREVIOUS frame that used this slot's
    // command memory / vertex buffer before we overwrite them.
    m_frameFences[m_slot].wait();

    // Reclaim any evicted texture memory whose GPU frames have finished (0 waitIdle!)
    pumpRetiredImageMemory(false);

    // Reset command buffer and re-feed its memory (clear invalidates memory
    // tracking — following the deko3d sample framework pattern).
    m_cmdbuf[m_slot].clear();
    m_cmdbuf[m_slot].addMemory(m_cmdPool[m_slot].block, 0, CMD_BUF_SIZE);
    return m_slot;
}

void GpuDevice::endFrame() {
    if (!m_swapchain || !m_queue || m_slot < 0 || m_slot >= NUM_FB) return;
    // Signal the fence for this slot so the NEXT time beginFrame()
    // acquires the same slot, it can wait for completion.
    m_cmdbuf[m_slot].signalFence(m_frameFences[m_slot]);

    auto cmdList = m_cmdbuf[m_slot].finishList();
    m_queue.submitCommands(cmdList);
    m_queue.presentImage(m_swapchain, m_slot);
}

bool GpuDevice::downloadFramebufferRgba(std::vector<uint8_t>& outRgba,
                                        int& outW, int& outH,
                                        bool halfRes) {
    if (m_slot < 0 || !m_queue)
        return false;

    waitForTextureUploads();
    waitIdle();

    const int fullW = FB_WIDTH;
    const int fullH = FB_HEIGHT;
    const bool useHalf = halfRes && m_offscreenReady;
    outW = useHalf ? fullW / 2 : fullW;
    outH = useHalf ? fullH / 2 : fullH;
    if (outW <= 0 || outH <= 0)
        return false;

    const uint32_t byteSize = static_cast<uint32_t>(outW) * static_cast<uint32_t>(outH) * 4u;
    const uint32_t stagingSize = (byteSize + kGpuAlign - 1) & ~(kGpuAlign - 1);
    if (!hasSafeProcessHeadroom(stagingSize))
        return false;
    // MemBlockMaker::create() returns a plain handle; only UniqueMemBlock frees it.
    dk::UniqueMemBlock staging = dk::MemBlockMaker{m_dev, stagingSize}
        .setFlags(DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached)
        .create();
    if (!staging || !staging.getCpuAddr())
        return false;

    // Full-res path needs an uncompressed blit target: swapchain images use
    // HwCompression, and copyImageToBuffer from those is unreliable / soft.
    dk::Image tempImage;
    dk::UniqueMemBlock tempImageMem;
    if (!useHalf) {
        dk::ImageLayout layout;
        dk::ImageLayoutMaker{m_dev}
            .setFlags(DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine)
            .setFormat(DkImageFormat_RGBA8_Unorm)
            .setDimensions(static_cast<uint32_t>(fullW), static_cast<uint32_t>(fullH))
            .initialize(layout);
        const uint32_t imgSize =
            (static_cast<uint32_t>(layout.getSize()) + kGpuAlign - 1) & ~(kGpuAlign - 1);
        if (!hasSafeProcessHeadroom(imgSize))
            return false;
        tempImageMem = dk::MemBlockMaker{m_dev, imgSize}
            .setFlags(DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image)
            .create();
        if (!tempImageMem)
            return false;
        tempImage.initialize(layout, tempImageMem, 0);
    }

    auto& dlSlot = m_uploadSlots[0];
    dlSlot.cmdbuf.clear();
    dlSlot.cmdbuf.addMemory(dlSlot.cmdPool.block, 0, kUploadCmdBufSize);

    dk::ImageView srcView{m_fbImages[m_slot]};
    dlSlot.cmdbuf.barrier(DkBarrier_Full, DkInvalidateFlags_Image);
    if (useHalf) {
        dk::ImageView dstView{m_offImages[0]};
        const DkImageRect srcRect{0, 0, 0,
                                  static_cast<uint32_t>(fullW),
                                  static_cast<uint32_t>(fullH), 1};
        const DkImageRect dstRect{0, 0, 0,
                                  static_cast<uint32_t>(outW),
                                  static_cast<uint32_t>(outH), 1};
        dlSlot.cmdbuf.blitImage(srcView, srcRect, dstView, dstRect, 0);
        dlSlot.cmdbuf.barrier(DkBarrier_Full, DkInvalidateFlags_Image);
        srcView = dk::ImageView{m_offImages[0]};
    } else {
        dk::ImageView dstView{tempImage};
        const DkImageRect rect{0, 0, 0,
                               static_cast<uint32_t>(fullW),
                               static_cast<uint32_t>(fullH), 1};
        dlSlot.cmdbuf.blitImage(srcView, rect, dstView, rect, 0);
        dlSlot.cmdbuf.barrier(DkBarrier_Full, DkInvalidateFlags_Image);
        srcView = dstView;
    }

    const DkImageRect copyRect{0, 0, 0,
                               static_cast<uint32_t>(outW),
                               static_cast<uint32_t>(outH), 1};
    dlSlot.cmdbuf.copyImageToBuffer(
        srcView, copyRect,
        DkCopyBuf{staging.getGpuAddr(), 0, 0});

    // Force a 3D-engine sync so the copy finishes before CPU reads.
    // See deko3d notes on copyImageToBuffer + L2 invalidation.
    const uint32_t threedNop = 0x80000040u;
    dlSlot.cmdbuf.replayCmds({threedNop});
    dlSlot.cmdbuf.barrier(DkBarrier_None, DkInvalidateFlags_L2Cache);

    m_queue.submitCommands(dlSlot.cmdbuf.finishList());
    m_queue.waitIdle();

    outRgba.resize(byteSize);
    std::memcpy(outRgba.data(), staging.getCpuAddr(), byteSize);
    return true;
}

bool GpuDevice::captureLastApplicationRgba(std::vector<uint8_t>& outRgba,
                                           int& outW, int& outH) {
#ifdef NXUI_BACKEND_DEKO3D
    const AppletType at = appletGetAppletType();
    if (at != AppletType_LibraryApplet && at != AppletType_SystemApplet)
        return false;

    constexpr int kCapW = 1280;
    constexpr int kCapH = 720;
    constexpr size_t kCapBytes =
        static_cast<size_t>(kCapW) * static_cast<size_t>(kCapH) * 4u; // 0x384000

    std::vector<uint8_t> buf(kCapBytes);
    bool flag = false;
    const Result rc = appletGetLastApplicationCaptureImageEx(buf.data(), buf.size(), &flag);
    if (R_FAILED(rc) || !flag)
        return false;

    // Reject completely blank/uninitialized capture buffers (e.g. cold boot).
    bool hasNonZero = false;
    constexpr size_t kTotalPixels = static_cast<size_t>(kCapW) * static_cast<size_t>(kCapH);
    constexpr size_t kSampleStep = kTotalPixels / 64u;
    for (size_t px = 0; px < kTotalPixels; px += kSampleStep) {
        const size_t off = px * 4u;
        if (buf[off] != 0 || buf[off + 1] != 0 || buf[off + 2] != 0) {
            hasNonZero = true;
            break;
        }
    }
    if (!hasNonZero)
        return false;

    // Horizon's capture buffer often leaves alpha=0 (RGBX); force opaque alpha
    // so blended rendering displays the captured game frame cleanly.
    for (size_t i = 3; i < kCapBytes; i += 4u)
        buf[i] = 0xFFu;

    outRgba = std::move(buf);
    outW = kCapW;
    outH = kCapH;
    return true;
#else
    (void)outRgba;
    (void)outW;
    (void)outH;
    return false;
#endif
}

void GpuDevice::waitIdle() {
    if (m_queue) m_queue.waitIdle();
}

void GpuDevice::setSwapInterval(uint32_t interval) {
    if (interval == 0 || interval == m_swapInterval || !m_swapchain)
        return;
    m_swapchain.setSwapInterval(interval);
    m_swapInterval = interval;
}

void GpuDevice::recreateSwapchain() {
#ifdef NXUI_BACKEND_DEKO3D
    if (!m_dev || !m_queue)
        return;

    // The vi layer/swapchain goes stale across a console sleep: after wake,
    // PresentQueue::acquireImage() blocks forever and the menu freezes on the
    // last presented frame. Wait for in-flight commands, drop the old swapchain
    // so vi releases its buffers, then rebuild it against the current default
    // window.
    waitForTextureUploads();
    m_queue.waitIdle();

    m_swapchain = {};

    std::array<DkImage const*, NUM_FB> fbArray;
    for (int i = 0; i < NUM_FB; ++i)
        fbArray[i] = &m_fbImages[i];
    m_swapchain = dk::SwapchainMaker{m_dev, nwindowGetDefault(), fbArray}.create();

    // Immediately present the pre-sleep framebuffer so the vi layer never
    // flashes black/garbage during the wake transition. The framebuffers still
    // hold the last frame rendered before sleep, so the screen stays seamless.
    if (m_swapchain) {
        const int slot = m_queue.acquireImage(m_swapchain);
        if (slot >= 0)
            m_queue.presentImage(m_swapchain, slot);
    }

    // Force the next beginFrame() to re-acquire a slot from the fresh swapchain.
    m_slot = -1;
    // A new swapchain presents every vblank; the next setSwapInterval re-applies.
    m_swapInterval = 1;
    logGpu("[GpuDevice] swapchain re-created after sleep (valid=%d)", (bool)m_swapchain);
#endif
}

void GpuDevice::remountDisplayForCaptureMitm() {
#ifdef NXUI_BACKEND_DEKO3D
    if (!m_dev || !m_queue)
        return;

    waitForTextureUploads();
    m_queue.waitIdle();
    m_swapchain = {};

    // Drop the boot-time NWindow (opened before FT's vi mitm existed).
    // Re-opening the *same* managed layer does not produce setPreallocatedBuffer
    // traffic the mitm can see — create a fresh managed layer so binder
    // handshake matches a HOME-return process restart (~60fps fences).
    ::__nx_win_exit();
    u64 newLayer = 0;
    const Result layerRc = appletCreateManagedDisplayLayer(&newLayer);
    if (R_SUCCEEDED(layerRc) && newLayer != 0)
        ::__nx_vi_layer_id = newLayer;
    ::__nx_win_init();

    std::array<DkImage const*, NUM_FB> fbArray;
    for (int i = 0; i < NUM_FB; ++i)
        fbArray[i] = &m_fbImages[i];
    m_swapchain = dk::SwapchainMaker{m_dev, nwindowGetDefault(), fbArray}.create();

    if (m_swapchain) {
        const int slot = m_queue.acquireImage(m_swapchain);
        if (slot >= 0)
            m_queue.presentImage(m_swapchain, slot);
    }

    m_slot = -1;
    m_swapInterval = 1;
    logGpu("[GpuDevice] display remounted for FT capture mitm (valid=%d newLayer=0x%llx layerRc=0x%x)",
           (bool)m_swapchain, (unsigned long long)newLayer, layerRc);
#else
    recreateSwapchain();
#endif
}

dk::UniqueMemBlock GpuDevice::allocImageMemory(uint32_t size) {
    if (size == 0 || size > UINT32_MAX - (kGpuAlign - 1))
        return {};
    size = (size + kGpuAlign - 1) & ~(kGpuAlign - 1);
    if ((size > m_imageBudget || m_imageMemUsed > m_imageBudget - size || !hasSafeProcessHeadroom(size)) &&
        !m_retiredMemBlocks.empty()) {
        // Reclaim deferred retired textures immediately before refusing on tight VRAM/RAM pools
        waitForTextureUploads();
        waitIdle();
        pumpRetiredImageMemory(true);
    }
    if (size > m_imageBudget || m_imageMemUsed > m_imageBudget - size) {
        GpuDevice::logGpu( "[GpuDevice] image budget exceeded (%llu + %u > %llu), skipping\n",
                     (unsigned long long)m_imageMemUsed, size,
                     (unsigned long long)m_imageBudget);
        return {};  // return empty MemBlock — caller should check validity
    }
    if (!hasSafeProcessHeadroom(size)) {
        GpuDevice::logGpu("[GpuDevice] refusing %u image bytes (low process/heap headroom)\n", size);
        return {};
    }
    auto blk = dk::MemBlockMaker{m_dev, size}
        .setFlags(DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image)
        .create();
    if (!blk) {
        GpuDevice::logGpu("[GpuDevice] image allocation failed (%u bytes)\n", size);
        return {};
    }
    m_imageMemUsed += size;
    return blk;
}

void GpuDevice::deferFreeImageMemory(dk::UniqueMemBlock&& block, uint32_t size) {
    if (!block) {
        if (size > 0) freeImageMemory(size);
        return;
    }
    if (!m_queue || !m_dev) {
        // Device already shutting down
        block = {};
        if (size > 0) {
            size = (size + kGpuAlign - 1) & ~(kGpuAlign - 1);
            m_imageMemUsed = (size <= m_imageMemUsed) ? (m_imageMemUsed - size) : 0;
        }
        return;
    }
    const uint32_t aligned = (size > 0) ? ((size + kGpuAlign - 1) & ~(kGpuAlign - 1)) : 0u;
    m_retiredMemBytes += aligned;
    m_retiredMemBlocks.push_back(RetiredMemBlock{std::move(block), aligned, m_frameCount + 4});
}

void GpuDevice::pumpRetiredImageMemory(bool forceAll) {
    if (m_retiredMemBlocks.empty())
        return;
    size_t write = 0;
    for (size_t i = 0; i < m_retiredMemBlocks.size(); ++i) {
        auto& item = m_retiredMemBlocks[i];
        if (forceAll || item.readyFrame <= m_frameCount) {
            if (item.size > 0) {
                m_imageMemUsed = (item.size <= m_imageMemUsed) ? (m_imageMemUsed - item.size) : 0;
                m_retiredMemBytes = (item.size <= m_retiredMemBytes) ? (m_retiredMemBytes - item.size) : 0;
            }
            item.block = {};
        } else {
            if (write != i) m_retiredMemBlocks[write] = std::move(item);
            ++write;
        }
    }
    m_retiredMemBlocks.resize(write);
    if (m_retiredMemBlocks.empty()) m_retiredMemBytes = 0;
}

void GpuDevice::freeImageMemory(uint32_t size) {
    // A Texture owns a standalone dk::MemBlock which is released immediately
    // after this bookkeeping hook returns. Waiting only for the upload queue
    // is insufficient: an already submitted graphics frame may still sample
    // that image, producing a GPU read page fault when edit-mode destroys its
    // temporary ghost texture. Drain both upload work and graphics work before
    // allowing the MemBlock destructor to run.
    waitForTextureUploads();
    waitIdle();
    if (size == 0)
        return;
    size = (size + kGpuAlign - 1) & ~(kGpuAlign - 1);
    if (size <= m_imageMemUsed)
        m_imageMemUsed -= size;
    else
        m_imageMemUsed = 0;
}

GpuDevice::ImageAlloc GpuDevice::allocImageFromPool(uint32_t size, uint32_t alignment) {
    if (size == 0 || size > UINT32_MAX - (kGpuAlign - 1))
        return {};
    if (alignment < kGpuAlign) alignment = kGpuAlign;
    size = (size + kGpuAlign - 1) & ~(kGpuAlign - 1);
    if ((size > m_imageBudget || m_imageMemUsed > m_imageBudget - size) && !m_retiredMemBlocks.empty()) {
        waitForTextureUploads();
        waitIdle();
        pumpRetiredImageMemory(true);
    }
    if (size > m_imageBudget || m_imageMemUsed > m_imageBudget - size) {
        GpuDevice::logGpu( "[GpuDevice] pool budget exceeded (%llu + %u > %llu)\n",
                     (unsigned long long)m_imageMemUsed, size,
                     (unsigned long long)m_imageBudget);
        return {};
    }

    // Try to fit in an existing chunk (no new kernel allocation needed).
    for (auto& chunk : m_imageChunks) {
        uint32_t aligned = (chunk.used + alignment - 1) & ~(alignment - 1);
        if (aligned >= chunk.used && aligned <= chunk.size && size <= chunk.size - aligned) {
            chunk.used = aligned + size;
            m_imageMemUsed += size;
            m_poolMemUsed  += size;
            return {chunk.block, aligned};
        }
    }

    // Need a new chunk — verify process & malloc heap headroom against the full chunkSize.
    uint32_t chunkSize = std::max(kImageChunkSize, size);
    chunkSize = (chunkSize + kGpuAlign - 1) & ~(kGpuAlign - 1);

    if (!hasSafeProcessHeadroom(chunkSize) && !m_retiredMemBlocks.empty()) {
        waitForTextureUploads();
        waitIdle();
        pumpRetiredImageMemory(true);
    }
    if (!hasSafeProcessHeadroom(chunkSize)) {
        GpuDevice::logGpu("[GpuDevice] pool refusing %u chunk bytes (low process/heap headroom)\n", chunkSize);
        return {};
    }

    auto blk = dk::MemBlockMaker{m_dev, chunkSize}
        .setFlags(DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image)
        .create();
    if (!blk) {
        GpuDevice::logGpu("[GpuDevice] pooled image allocation failed (%u bytes)\n",
                          chunkSize);
        return {};
    }
    m_imageChunks.push_back({std::move(blk), chunkSize, size});
    m_imageMemUsed += size;
    m_poolMemUsed  += size;
    return {m_imageChunks.back().block, 0};
}

void GpuDevice::resetImagePool() {
    if (!m_imageChunks.empty()) {
        waitForTextureUploads();
        waitIdle();
        m_imageChunks.clear();
    }
    // Only subtract pool memory; individual allocations remain tracked.
    if (m_poolMemUsed <= m_imageMemUsed)
        m_imageMemUsed -= m_poolMemUsed;
    else
        m_imageMemUsed = 0;
    m_poolMemUsed = 0;
}

void GpuDevice::waitForUploadSlot(int idx) {
    auto& slot = m_uploadSlots[idx];
    if (!slot.inFlight)
        return;
    // Always flush before waiting so an unflushed fence can NEVER deadlock!
    m_queue.flush();
    slot.fence.wait();
    slot.inFlight = false;
}

void GpuDevice::flushUploadSlot(int idx) {
    auto& slot = m_uploadSlots[idx];
    // Ensure copied texels are visible to subsequent 3D/fragment texture reads
    // submitted on the same queue without requiring a CPU-side waitIdle().
    slot.cmdbuf.barrier(DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
    slot.cmdbuf.signalFence(slot.fence);
    m_queue.submitCommands(slot.cmdbuf.finishList());
    // Flush immediately so any later fence wait never blocks on an unflushed queue.
    m_queue.flush();
    slot.inFlight = true;
}

bool GpuDevice::uploadTexture(dk::Image& dst, const void* pixels, uint32_t size,
                              uint32_t w, uint32_t h)
{
    // deko3d does not report a bad upload, it calls svcBreak: a crash report
    // resolving to dk::detail::RaiseError under ImageLayout::calcLevelOffset is
    // what that looks like, and one arrived from a 1TB card where the menu had
    // uploaded a great many icons. Nothing here checked the arguments first, so
    // a zero-sized or mismatched upload took the process with it instead of
    // failing. These are the cases that can be caught without asking deko3d.
    if (!pixels || size == 0 || w == 0 || h == 0) {
        std::fprintf(stderr,
                     "[GpuDevice] refusing texture upload %ux%u size=%u pixels=%p\n",
                     w, h, size, pixels);
        return false;
    }
    if (size < (uint64_t)w * h * 4) {
        std::fprintf(stderr,
                     "[GpuDevice] refusing texture upload %ux%u: %u bytes is short of %llu\n",
                     w, h, size, (unsigned long long)((uint64_t)w * h * 4));
        return false;
    }

    // Stream oversized textures in horizontal row strips through the ALREADY-ALLOCATED
    // slot.stagingPool — ZERO dynamic dk::MemBlockMaker::create() calls during upload!
    // Prevents deko3d's unconditional RaiseError(DkResult_OutOfMemory = 2359-0003) crash.
    auto uploadOversizedSync = [&](UploadSlot& slot) -> bool {
        const uint64_t rowBytes64 = static_cast<uint64_t>(w) * 4ull;
        if (!slot.stagingPool.cpuBase || rowBytes64 == 0 || rowBytes64 > slot.stagingPool.size) {
            GpuDevice::logGpu("[GpuDevice] staging pool (%u B) too small for %ux%u row (%llu B)\n",
                              slot.stagingPool.size, w, h, (unsigned long long)rowBytes64);
            return false;
        }
        const uint32_t rowBytes = static_cast<uint32_t>(rowBytes64);
        const uint32_t maxRows  = std::max<uint32_t>(1u, slot.stagingPool.size / rowBytes);
        const auto* srcBytes    = static_cast<const uint8_t*>(pixels);
        dk::ImageView view{dst};

        for (uint32_t y = 0; y < h; y += maxRows) {
            const uint32_t stripH = std::min<uint32_t>(maxRows, h - y);
            const size_t stripBytes = static_cast<size_t>(stripH) * static_cast<size_t>(rowBytes);
            std::memcpy(slot.stagingPool.cpuBase,
                        srcBytes + static_cast<size_t>(y) * static_cast<size_t>(rowBytes),
                        stripBytes);
            slot.cmdbuf.clear();
            slot.cmdbuf.addMemory(slot.cmdPool.block, 0, kUploadCmdBufSize);
            slot.cmdbuf.copyBufferToImage(
                {slot.stagingPool.gpuAddr(0), 0, 0},
                view,
                {0, y, 0, w, stripH, 1});
            slot.cmdbuf.barrier(DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
            slot.cmdbuf.signalFence(slot.fence);
            m_queue.submitCommands(slot.cmdbuf.finishList());
            m_queue.flush();
            slot.fence.wait();
        }
        slot.inFlight = false;
        return true;
    };

    if (m_uploadBatchActive) {
        auto* slot = &m_uploadSlots[m_uploadSlot];
        if (size > slot->stagingPool.size) {
            // Oversized texture inside an active batch: flush queued copies,
            // upload synchronously via tempStaging, then resume the batch slot.
            if (m_uploadBatchCount > 0) {
                flushUploadSlot(m_uploadSlot);
                m_uploadSlot = (m_uploadSlot + 1) % NUM_UPLOAD_SLOTS;
                waitForUploadSlot(m_uploadSlot);
                m_uploadBatchCount = 0;
                slot = &m_uploadSlots[m_uploadSlot];
            }
            const bool ok = uploadOversizedSync(*slot);
            slot->stagingPool.used = 0;
            slot->cmdbuf.clear();
            slot->cmdbuf.addMemory(slot->cmdPool.block, 0, kUploadCmdBufSize);
            return ok;
        }

        uint32_t stagingOffset = slot->stagingPool.alloc(size, 256);
        if (stagingOffset == UINT32_MAX && m_uploadBatchCount > 0) {
            // Staging slot filled mid-batch: flush with fence and rotate to the
            // other upload slot instead of failing the batch.
            flushUploadSlot(m_uploadSlot);
            m_uploadSlot = (m_uploadSlot + 1) % NUM_UPLOAD_SLOTS;
            waitForUploadSlot(m_uploadSlot);
            slot = &m_uploadSlots[m_uploadSlot];
            slot->stagingPool.used = 0;
            slot->cmdbuf.clear();
            slot->cmdbuf.addMemory(slot->cmdPool.block, 0, kUploadCmdBufSize);
            m_uploadBatchCount = 0;
            stagingOffset = slot->stagingPool.alloc(size, 256);
        }
        if (stagingOffset == UINT32_MAX) {
            GpuDevice::logGpu("[GpuDevice] upload batch staging budget exceeded (%u bytes)\n", size);
            return false;
        }

        std::memcpy(slot->stagingPool.cpuAddr(stagingOffset), pixels, size);
        dk::ImageView view{dst};
        slot->cmdbuf.copyBufferToImage(
            {slot->stagingPool.gpuAddr(stagingOffset), 0, 0},
            view,
            {0, 0, 0, w, h, 1});
        ++m_uploadBatchCount;
        return true;
    }

    // Fenced double-buffered upload ring: wait only for this slot's prior
    // fence (if still in flight), submit + flush, and rotate — avoids stalling
    // the entire graphics pipeline with m_queue.waitIdle() on every texture.
    waitForUploadSlot(m_uploadSlot);
    auto& slot = m_uploadSlots[m_uploadSlot];

    if (size <= slot.stagingPool.size && slot.stagingPool.cpuBase) {
        std::memcpy(slot.stagingPool.cpuBase, pixels, size);
        slot.cmdbuf.clear();
        slot.cmdbuf.addMemory(slot.cmdPool.block, 0, kUploadCmdBufSize);
        dk::ImageView view{dst};
        slot.cmdbuf.copyBufferToImage(
            {slot.stagingPool.gpuAddr(0), 0, 0},
            view,
            {0, 0, 0, w, h, 1});
        flushUploadSlot(m_uploadSlot);
        m_uploadSlot = (m_uploadSlot + 1) % NUM_UPLOAD_SLOTS;
        return true;
    }

    const bool ok = uploadOversizedSync(slot);
    m_uploadSlot = (m_uploadSlot + 1) % NUM_UPLOAD_SLOTS;
    return ok;
}

void GpuDevice::beginTextureUploadBatch() {
    if (m_uploadBatchActive)
        return;
    waitForUploadSlot(m_uploadSlot);

    auto& slot = m_uploadSlots[m_uploadSlot];
    slot.stagingPool.used = 0;
    slot.cmdbuf.clear();
    slot.cmdbuf.addMemory(slot.cmdPool.block, 0, kUploadCmdBufSize);
    m_uploadBatchCount = 0;
    m_uploadBatchActive = true;
}

void GpuDevice::waitForTextureUploads() {
    bool any = false;
    for (int i = 0; i < NUM_UPLOAD_SLOTS; ++i) {
        if (m_uploadSlots[i].inFlight) {
            any = true;
            break;
        }
    }
    if (!any)
        return;
    // Guarantee the GPU queue has flushed all upload fences before blocking
    // (otherwise waiting on an unflushed fence deadlocks permanently!).
    m_queue.flush();
    for (int i = 0; i < NUM_UPLOAD_SLOTS; ++i) {
        if (m_uploadSlots[i].inFlight) {
            m_uploadSlots[i].fence.wait();
            m_uploadSlots[i].inFlight = false;
        }
    }
}

void GpuDevice::endTextureUploadBatch() {
    if (!m_uploadBatchActive)
        return;
    m_uploadBatchActive = false;
    if (m_uploadBatchCount == 0)
        return;

    flushUploadSlot(m_uploadSlot);
    m_uploadSlot = (m_uploadSlot + 1) % NUM_UPLOAD_SLOTS;
    m_uploadBatchCount = 0;
}

void GpuDevice::shutdown() {
    if (m_uploadBatchActive)
        endTextureUploadBatch();
    waitForTextureUploads();
    if (m_queue) m_queue.waitIdle();
    pumpRetiredImageMemory(true);
    m_swapchain    = {};
    for (int i = 0; i < NUM_FB; ++i)
        m_cmdbuf[i] = {};
    for (int i = 0; i < NUM_UPLOAD_SLOTS; ++i) {
        m_uploadSlots[i].cmdbuf = {};
        m_uploadSlots[i].inFlight = false;
    }
    m_queue        = {};
    m_imageChunks.clear();
    m_imageMemUsed = 0;
    m_retiredMemBytes = 0;
    m_poolMemUsed  = 0;
    m_frameCount   = 0;
    m_fbPool      = {};
    m_dsPool      = {};
    m_offPool     = {};
    m_offscreenReady = false;
    for (int i = 0; i < NUM_FB; ++i)
        m_cmdPool[i] = {};
    for (int i = 0; i < NUM_UPLOAD_SLOTS; ++i) {
        m_uploadSlots[i].cmdPool = {};
        m_uploadSlots[i].stagingPool = {};
    }
    m_codePool    = {};
    m_dataPool  = {};
    m_imagePool = {};
    m_dev       = {};
}

} // namespace nxui
