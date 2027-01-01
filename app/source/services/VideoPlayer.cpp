#include "services/VideoPlayer.hpp"
#include "core/WorkerAffinity.hpp"
#include <SDL2/SDL.h>
#include <SDL2/SDL_mixer.h>
#include <switch.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavformat/avio.h>
#include <libavutil/channel_layout.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

namespace chrysalis {
namespace {
constexpr int kMaxW = 1280;
constexpr int kMaxH = 720;
constexpr int kAvioBufSize = 32 * 1024;
constexpr uint64_t kCapsaBlockSize = 0x40000ULL; // Horizon caps:a requires 256 KiB aligned offset & size!

uint64_t nowNs() { return armTicksToNs(armGetSystemTick()); }
void napMs(int ms) { svcSleepThread(static_cast<int64_t>(ms) * 1'000'000LL); }

// Custom AVIO reader backed by Horizon OS caps:a AlbumMovieStream (works on SD, NAND, sysMMC & any emuMMC!)
struct CapsaStreamReader {
    u64 stream = 0;
    uint64_t size = 0;
    uint64_t pos = 0;
    int64_t cachedBlock = -1;
    size_t cachedBytes = 0;
    std::vector<uint8_t> blockBuf;

    CapsaStreamReader() : blockBuf(kCapsaBlockSize) {}
    ~CapsaStreamReader() {
        if (stream != 0) {
            capsaCloseAlbumMovieStream(stream);
            stream = 0;
        }
    }

    static int readPacket(void* opaque, uint8_t* buf, int bufSize) {
        auto* r = static_cast<CapsaStreamReader*>(opaque);
        if (!r || !buf || bufSize <= 0) return AVERROR(EINVAL);
        if (r->pos >= r->size) return AVERROR_EOF;

        const uint64_t blk = (r->pos / kCapsaBlockSize) * kCapsaBlockSize;
        if (static_cast<int64_t>(blk) != r->cachedBlock) {
            u64 actual = 0;
            Result rc = capsaReadMovieDataFromAlbumMovieReadStream(
                r->stream, static_cast<s64>(blk), r->blockBuf.data(), kCapsaBlockSize, &actual);
            if (R_FAILED(rc)) return AVERROR(EIO);
            if (actual == 0) return AVERROR_EOF;
            r->cachedBlock = static_cast<int64_t>(blk);
            r->cachedBytes = static_cast<size_t>(std::min<u64>(actual, kCapsaBlockSize));
        }

        const size_t offInBlk = static_cast<size_t>(r->pos - blk);
        if (offInBlk >= r->cachedBytes) return AVERROR_EOF;
        const uint64_t remFile = r->size - r->pos;
        const size_t remBlk = r->cachedBytes - offInBlk;
        const size_t take = std::min<size_t>(static_cast<size_t>(bufSize),
                                             std::min<size_t>(remBlk, static_cast<size_t>(remFile)));
        if (take == 0) return AVERROR_EOF;
        std::memcpy(buf, r->blockBuf.data() + offInBlk, take);
        r->pos += take;
        return static_cast<int>(take);
    }

    static int64_t seek(void* opaque, int64_t offset, int whence) {
        auto* r = static_cast<CapsaStreamReader*>(opaque);
        if (!r) return AVERROR(EINVAL);
        if (whence == AVSEEK_SIZE) return static_cast<int64_t>(r->size);
        const int baseWhence = whence & ~AVSEEK_FORCE;
        int64_t target = 0;
        if (baseWhence == SEEK_SET) target = offset;
        else if (baseWhence == SEEK_CUR) target = static_cast<int64_t>(r->pos) + offset;
        else if (baseWhence == SEEK_END) target = static_cast<int64_t>(r->size) + offset;
        else return AVERROR(EINVAL);
        if (target < 0) target = 0;
        if (static_cast<uint64_t>(target) > r->size) target = static_cast<int64_t>(r->size);
        r->pos = static_cast<uint64_t>(target);
        return target;
    }
};

// Custom AVIO reader backed by stdio FILE* (reliable fallback for sdmc:/ MP4 files!)
struct FileStreamReader {
    FILE* fp = nullptr;
    int64_t size = 0;
    ~FileStreamReader() {
        if (fp) { std::fclose(fp); fp = nullptr; }
    }

    static int readPacket(void* opaque, uint8_t* buf, int bufSize) {
        auto* r = static_cast<FileStreamReader*>(opaque);
        if (!r || !r->fp || !buf || bufSize <= 0) return AVERROR(EINVAL);
        size_t n = std::fread(buf, 1, static_cast<size_t>(bufSize), r->fp);
        if (n > 0) return static_cast<int>(n);
        return std::ferror(r->fp) ? AVERROR(EIO) : AVERROR_EOF;
    }

    static int64_t seek(void* opaque, int64_t offset, int whence) {
        auto* r = static_cast<FileStreamReader*>(opaque);
        if (!r || !r->fp) return AVERROR(EINVAL);
        if (whence == AVSEEK_SIZE) return r->size;
        const int baseWhence = whence & ~AVSEEK_FORCE;
        if (std::fseek(r->fp, static_cast<long>(offset), baseWhence) != 0) return AVERROR(EIO);
        long pos = std::ftell(r->fp);
        return (pos < 0) ? AVERROR(EIO) : static_cast<int64_t>(pos);
    }
};
} // namespace

void VideoPlayer::setError(const std::string& msg) {
    std::lock_guard<std::mutex> lk(m_errMu);
    m_lastError = msg;
}

void VideoPlayer::setVolume(float vol) {
    m_volume.store(std::clamp(vol, 0.0f, 1.0f), std::memory_order_relaxed);
}

void VideoPlayer::unhookAudioOnMainThread() {
    m_audioReady.store(false, std::memory_order_seq_cst);
    if (m_hooked.exchange(false, std::memory_order_acq_rel)) {
        Mix_HookMusic(nullptr, nullptr);
    }
}

uint32_t VideoPlayer::queuedAudioFrames() const {
    const uint32_t w = m_ringWrite.load(std::memory_order_acquire);
    const uint32_t r = m_ringRead.load(std::memory_order_acquire);
    return (w - r) / 2u;
}

void VideoPlayer::pushAudioSamples(const int16_t* samples, uint32_t sampleCount) {
    if (!samples || sampleCount == 0 || m_ringBuf.size() != kAudioRingSamples) return;
    // Keep stereo-aligned sample pairs
    sampleCount &= ~1u;
    uint32_t offset = 0;
    while (offset < sampleCount && !m_stop.load(std::memory_order_relaxed) &&
           !m_seekWanted.load(std::memory_order_relaxed)) {
        const uint32_t w = m_ringWrite.load(std::memory_order_relaxed);
        const uint32_t r = m_ringRead.load(std::memory_order_acquire);
        const uint32_t used = w - r;
        const uint32_t freeSpace = (used < kAudioRingSamples) ? (kAudioRingSamples - used) : 0u;
        if (freeSpace < 2u) {
            napMs(2);
            continue;
        }
        const uint32_t toWrite = std::min<uint32_t>(sampleCount - offset, freeSpace) & ~1u;
        if (toWrite == 0u) {
            napMs(2);
            continue;
        }
        const uint32_t idx = w & kAudioRingMask;
        const uint32_t first = std::min<uint32_t>(toWrite, kAudioRingSamples - idx);
        const uint32_t second = toWrite - first;
        std::memcpy(m_ringBuf.data() + idx, samples + offset, first * sizeof(int16_t));
        if (second > 0u) {
            std::memcpy(m_ringBuf.data(), samples + offset + first, second * sizeof(int16_t));
        }
        m_ringWrite.store(w + toWrite, std::memory_order_release);
        offset += toWrite;
    }
}

void VideoPlayer::resetAudioRingSafe() {
    // Dekker handshake: stop mixHook from reading ring and wait unconditionally for any
    // in-flight callback to exit so ring indices are never mutated concurrently (M-13).
    m_audioReady.store(false, std::memory_order_seq_cst);
    while (m_inMixHook.load(std::memory_order_seq_cst)) {
        napMs(1);
    }
    m_ringRead.store(0u, std::memory_order_relaxed);
    m_ringWrite.store(0u, std::memory_order_release);
}

void VideoPlayer::close() {
    {
        std::lock_guard<std::mutex> lk(m_stateMu);
        m_stop.store(true);
    }
    m_stateCv.notify_all();
    m_audioReady.store(false, std::memory_order_seq_cst);
#ifdef __SWITCH__
    if (m_nxThreadActive) {
        threadWaitForExit(&m_nxThread);
        threadClose(&m_nxThread);
        m_nxThread = {};
        m_nxThreadActive = false;
    }
#else
    if (m_thread.joinable()) m_thread.join();
#endif
    // Main/UI thread ONLY: unhook SDL_mixer music callback BEFORE releasing m_ringBuf!
    unhookAudioOnMainThread();
    m_open.store(false);
    m_ringRead.store(0u, std::memory_order_relaxed);
    m_ringWrite.store(0u, std::memory_order_relaxed);
    m_ringBuf.clear();
    m_ringBuf.shrink_to_fit();
    {
        std::lock_guard<std::mutex> lk(m_frameMu);
        m_frame.clear();
        m_frame.shrink_to_fit();
        m_fresh = false;
        m_w = m_h = 0;
    }
}

bool VideoPlayer::takeFrame(std::vector<uint8_t>& rgba, int& w, int& h) {
    // If decoder failed or stopped, cleanly unhook on the UI thread immediately
    if (m_failed.load(std::memory_order_relaxed) || m_stop.load(std::memory_order_relaxed)) {
        unhookAudioOnMainThread();
    }
    std::lock_guard<std::mutex> lk(m_frameMu);
    if (!m_fresh) return false;
    rgba.swap(m_frame);
    w = m_w;
    h = m_h;
    m_fresh = false;
    return true;
}

void VideoPlayer::togglePause() {
    setPaused(!m_paused.load());
}

void VideoPlayer::setPaused(bool p) {
    {
        std::lock_guard<std::mutex> lk(m_stateMu);
        const bool prev = m_paused.exchange(p);
        if (prev != p) {
            if (p) {
                m_pausedAtNs.store(nowNs(), std::memory_order_release);
            } else {
                const uint64_t pAt = m_pausedAtNs.exchange(0, std::memory_order_acq_rel);
                if (pAt != 0) {
                    const uint64_t now = nowNs();
                    if (now > pAt) {
                        m_wallStart.fetch_add(now - pAt, std::memory_order_acq_rel);
                    }
                }
            }
        }
    }
    m_stateCv.notify_all();
}

void VideoPlayer::skip(float deltaSec) {
    {
        std::lock_guard<std::mutex> lk(m_stateMu);
        m_seekBy.store(m_seekBy.load() + deltaSec);
        m_seekWanted.store(true);
    }
    m_stateCv.notify_all();
}

// Lock-free real-time SDL_mixer audout callback: ZERO mutexes, ZERO allocations, ZERO vector::erase!
void VideoPlayer::mixHook(void* self, uint8_t* stream, int len) {
    auto* p = static_cast<VideoPlayer*>(self);
    if (!stream || len <= 0) return;
    std::memset(stream, 0, static_cast<size_t>(len));
    if (!p) return;

    p->m_inMixHook.store(true, std::memory_order_seq_cst);
    if (!p->m_paused.load(std::memory_order_relaxed) &&
        p->m_audioReady.load(std::memory_order_seq_cst) &&
        p->m_ringBuf.size() == kAudioRingSamples) {
        const uint32_t want = (static_cast<uint32_t>(len) / sizeof(int16_t)) & ~1u;
        const uint32_t r = p->m_ringRead.load(std::memory_order_relaxed);
        const uint32_t w = p->m_ringWrite.load(std::memory_order_acquire);
        const uint32_t have = w - r;
        const uint32_t n = std::min<uint32_t>(want, have) & ~1u;
        if (n > 0u) {
            auto* dst = reinterpret_cast<int16_t*>(stream);
            const uint32_t idx = r & kAudioRingMask;
            const uint32_t first = std::min<uint32_t>(n, kAudioRingSamples - idx);
            const uint32_t second = n - first;
            const float vol = p->m_volume.load(std::memory_order_relaxed);
            if (vol >= 0.999f) {
                std::memcpy(dst, p->m_ringBuf.data() + idx, first * sizeof(int16_t));
                if (second > 0u) {
                    std::memcpy(dst + first, p->m_ringBuf.data(), second * sizeof(int16_t));
                }
            } else if (vol > 0.001f) {
                const int16_t* src1 = p->m_ringBuf.data() + idx;
                for (uint32_t i = 0; i < first; ++i) {
                    dst[i] = static_cast<int16_t>(
                        std::clamp(static_cast<int>(src1[i] * vol), -32768, 32767));
                }
                const int16_t* src2 = p->m_ringBuf.data();
                for (uint32_t i = 0; i < second; ++i) {
                    dst[first + i] = static_cast<int16_t>(
                        std::clamp(static_cast<int>(src2[i] * vol), -32768, 32767));
                }
            }
            p->m_ringRead.store(r + n, std::memory_order_release);
            p->m_heard.fetch_add(n / 2u, std::memory_order_relaxed);
        }
    }
    p->m_inMixHook.store(false, std::memory_order_release);
}

double VideoPlayer::clockSec() const {
    const int rate = m_rate.load(std::memory_order_relaxed);
    if (rate > 0) return m_base.load() + static_cast<double>(m_heard.load()) / rate;
    // Freeze wall clock while paused so audio-less videos never drift (M-13).
    const uint64_t pAt = m_pausedAtNs.load(std::memory_order_acquire);
    const uint64_t ref = (pAt != 0) ? pAt : nowNs();
    const uint64_t start = m_wallStart.load(std::memory_order_acquire);
    return m_base.load() + ((ref > start) ? static_cast<double>(ref - start) / 1e9 : 0.0);
}

bool VideoPlayer::startSource(Source src) {
    close();
    m_stop.store(false);
    m_paused.store(false);
    m_pausedAtNs.store(0, std::memory_order_release);
    m_ended.store(false);
    m_failed.store(false);
    m_seekWanted.store(false);
    m_seekBy.store(0.f);
    m_pos.store(0.f);
    m_dur.store(0.f);
    m_rate.store(0, std::memory_order_relaxed);
    m_audioReady.store(false, std::memory_order_seq_cst);
    m_inMixHook.store(false, std::memory_order_relaxed);
    m_ringRead.store(0u, std::memory_order_relaxed);
    m_ringWrite.store(0u, std::memory_order_relaxed);
    m_fresh = false;
    setError("");

    // Pre-allocate fixed-capacity lock-free audio ring and register Mix_HookMusic
    // strictly on the main/UI thread BEFORE starting the decoder thread!
    int freq = 0, channels = 0;
    Uint16 format = 0;
    if (Mix_QuerySpec(&freq, &format, &channels) && channels == 2 && freq > 0) {
        m_ringBuf.assign(kAudioRingSamples, 0);
        Mix_HookMusic(&VideoPlayer::mixHook, this);
        m_hooked.store(true, std::memory_order_release);
    }

    m_open.store(true);

#ifdef __SWITCH__
    struct LaunchCtx {
        VideoPlayer* self;
        Source src;
    };
    auto ctx = std::make_unique<LaunchCtx>(LaunchCtx{this, std::move(src)});
    // 512 KiB stack on worker cores 1/2 (matches CardsNX priority 0x2D + prevents H.264 stack overflow!)
    Result rc = threadCreate(&m_nxThread, [](void* arg) {
        std::unique_ptr<LaunchCtx> c(static_cast<LaunchCtx*>(arg));
        c->self->run(std::move(c->src));
    }, ctx.get(), nullptr, 512 * 1024, 0x2D, -2);
    if (R_FAILED(rc)) {
        unhookAudioOnMainThread();
        m_ringBuf.clear();
        m_ringBuf.shrink_to_fit();
        m_open.store(false);
        setError("Не удалось создать поток видеодекодера");
        return false;
    }
    LaunchCtx* raw = ctx.release();
    rc = threadStart(&m_nxThread);
    if (R_FAILED(rc)) {
        delete raw;
        threadClose(&m_nxThread);
        m_nxThread = {};
        unhookAudioOnMainThread();
        m_ringBuf.clear();
        m_ringBuf.shrink_to_fit();
        m_open.store(false);
        setError("Не удалось запустить поток видеодекодера");
        return false;
    }
    m_nxThreadActive = true;
    return true;
#else
    m_thread = std::thread([this, s = std::move(src)]() mutable { run(std::move(s)); });
    return true;
#endif
}

bool VideoPlayer::open(const std::string& path) {
    if (path.empty()) return false;
    Source src;
    src.useCapsa = false;
    src.path = path;
    return startSource(std::move(src));
}

#ifdef __SWITCH__
bool VideoPlayer::openCapsa(const CapsAlbumFileId& fileId) {
    Source src;
    src.useCapsa = true;
    src.fileId = fileId;
    return startSource(std::move(src));
}
#endif

void VideoPlayer::run(Source src) {
    moveToWorkerCores();

    std::unique_ptr<CapsaStreamReader> capsaReader;
    std::unique_ptr<FileStreamReader> fileReader;
    AVIOContext* avioCtx = nullptr;
    AVFormatContext* fmt = nullptr;

    auto cleanupDemux = [&]() {
        if (fmt) {
            fmt->pb = nullptr;
            avformat_close_input(&fmt);
        }
        if (avioCtx) {
            if (avioCtx->buffer) av_freep(&avioCtx->buffer);
            avio_context_free(&avioCtx);
        }
    };

    uint8_t* avioBuf = static_cast<uint8_t*>(av_malloc(kAvioBufSize));
    if (!avioBuf) {
        setError("Мало памяти для открытия видео");
        m_failed.store(true);
        m_ended.store(true);
        return;
    }

    if (src.useCapsa) {
        capsaReader = std::make_unique<CapsaStreamReader>();
        Result rc = capsaOpenAlbumMovieStream(&capsaReader->stream, &src.fileId);
        if (R_FAILED(rc) || capsaReader->stream == 0) {
            av_free(avioBuf);
            char buf[112]{};
            std::snprintf(buf, sizeof(buf), "Не удалось открыть видеопоток альбома (0x%X)", rc);
            setError(buf);
            m_failed.store(true);
            m_ended.store(true);
            return;
        }
        u64 streamSz = 0;
        rc = capsaGetAlbumMovieStreamSize(capsaReader->stream, &streamSz);
        if (R_FAILED(rc) || streamSz < 128) {
            av_free(avioBuf);
            setError("Видео в альбоме пусто или не читается");
            m_failed.store(true);
            m_ended.store(true);
            return;
        }
        capsaReader->size = streamSz;
        avioCtx = avio_alloc_context(avioBuf, kAvioBufSize, 0, capsaReader.get(),
                                     &CapsaStreamReader::readPacket, nullptr, &CapsaStreamReader::seek);
    } else {
        fileReader = std::make_unique<FileStreamReader>();
        fileReader->fp = std::fopen(src.path.c_str(), "rb");
        if (!fileReader->fp) {
            av_free(avioBuf);
            setError("Не удалось открыть видео на microSD");
            m_failed.store(true);
            m_ended.store(true);
            return;
        }
        std::fseek(fileReader->fp, 0, SEEK_END);
        fileReader->size = static_cast<int64_t>(std::ftell(fileReader->fp));
        std::fseek(fileReader->fp, 0, SEEK_SET);
        avioCtx = avio_alloc_context(avioBuf, kAvioBufSize, 0, fileReader.get(),
                                     &FileStreamReader::readPacket, nullptr, &FileStreamReader::seek);
    }

    if (!avioCtx) {
        av_free(avioBuf);
        setError("Ошибка выделения памяти для ввода и вывода видео");
        m_failed.store(true);
        m_ended.store(true);
        return;
    }

    fmt = avformat_alloc_context();
    if (!fmt) {
        cleanupDemux();
        setError("Ошибка выделения памяти для демультиплексора");
        m_failed.store(true);
        m_ended.store(true);
        return;
    }
    fmt->pb = avioCtx;
    fmt->flags |= AVFMT_FLAG_CUSTOM_IO;

    if (avformat_open_input(&fmt, nullptr, nullptr, nullptr) < 0) {
        cleanupDemux();
        setError("Не удалось разделить потоки MP4");
        m_failed.store(true);
        m_ended.store(true);
        return;
    }
    if (avformat_find_stream_info(fmt, nullptr) < 0) {
        cleanupDemux();
        setError("Не удалось прочитать данные потоков MP4");
        m_failed.store(true);
        m_ended.store(true);
        return;
    }
    if (fmt->duration > 0) m_dur.store(static_cast<float>(fmt->duration) / AV_TIME_BASE);
    const int vi = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    const int ai = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, vi, nullptr, 0);

    auto openCodec = [&](int index) -> AVCodecContext* {
        if (index < 0) return nullptr;
        const AVCodec* codec = avcodec_find_decoder(fmt->streams[index]->codecpar->codec_id);
        if (!codec) return nullptr;
        AVCodecContext* c = avcodec_alloc_context3(codec);
        if (!c) return nullptr;
        avcodec_parameters_to_context(c, fmt->streams[index]->codecpar);
        c->thread_count = 1; // Keep decode on our 512 KiB worker thread (cores 1/2) — avoids 128 KiB pthread stack overflow!
        if (index == vi) {
            c->flags2 |= AV_CODEC_FLAG2_FAST;
        }
        if (avcodec_open2(c, codec, nullptr) < 0) avcodec_free_context(&c);
        return c;
    };

    AVCodecContext* vc = openCodec(vi);
    AVCodecContext* ac = openCodec(ai);
    if (!vc) {
        avcodec_free_context(&ac);
        cleanupDemux();
        setError("Видеокодек не поддерживается");
        m_failed.store(true);
        m_ended.store(true);
        return;
    }

    SwrContext* swr = nullptr;
    int freq = 0, channels = 0;
    Uint16 format = 0;
    if (ac && m_hooked.load(std::memory_order_acquire) &&
        Mix_QuerySpec(&freq, &format, &channels) && channels == 2 && freq > 0) {
        AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
        AVChannelLayout inLayout = {};
        if (ac->ch_layout.order != AV_CHANNEL_ORDER_UNSPEC && ac->ch_layout.nb_channels > 0) {
            av_channel_layout_copy(&inLayout, &ac->ch_layout);
        } else {
            av_channel_layout_default(&inLayout, ac->ch_layout.nb_channels > 0 ? ac->ch_layout.nb_channels : 2);
        }
        if (swr_alloc_set_opts2(&swr, &stereo, AV_SAMPLE_FMT_S16, freq,
                                &inLayout, ac->sample_fmt, ac->sample_rate, 0, nullptr) >= 0 &&
            swr_init(swr) >= 0) {
            m_rate.store(freq, std::memory_order_release);
        } else {
            swr_free(&swr);
        }
        av_channel_layout_uninit(&inLayout);
    }

    SwsContext* sws = nullptr;
    std::vector<uint8_t> rgba;
    std::vector<int16_t> swrOutBuf;
    AVPacket* readPkt = av_packet_alloc();
    AVFrame* vFrame = av_frame_alloc();
    AVFrame* aFrame = av_frame_alloc();
    std::deque<AVPacket*> videoQueue;
    const AVRational vtb = fmt->streams[vi]->time_base;
    bool demuxEof = false;
    bool videoFlushed = false;
    bool audioFlushed = false;
    bool hasPresentedFrame = false;
    int consecutiveDrops = 0;

    auto seedClock = [&](double ptsSec) {
        std::lock_guard<std::mutex> lk(m_stateMu);
        const uint64_t t = nowNs();
        m_base.store(ptsSec);
        m_pos.store(static_cast<float>(ptsSec));
        m_heard.store(0);
        m_wallStart.store(t, std::memory_order_release);
        m_pausedAtNs.store(m_paused.load() ? t : 0, std::memory_order_release);
    };

    auto clearVideoQueue = [&]() {
        for (AVPacket* p : videoQueue) av_packet_free(&p);
        videoQueue.clear();
    };

    auto flushSwr = [&]() {
        if (!swr) return;
        const int cap = 4096;
        const size_t need = static_cast<size_t>(cap) * 2u;
        if (swrOutBuf.size() < need) swrOutBuf.resize(need);
        uint8_t* dst = reinterpret_cast<uint8_t*>(swrOutBuf.data());
        for (int i = 0; i < 8; ++i) {
            if (swr_convert(swr, &dst, cap, nullptr, 0) <= 0) break;
        }
    };

    auto decodeAudioPacket = [&](const AVPacket* pkt) {
        if (!ac || !swr) return;
        if (avcodec_send_packet(ac, pkt) < 0) return;
        while (!m_stop.load() && avcodec_receive_frame(ac, aFrame) == 0) {
            const int cap = swr_get_out_samples(swr, aFrame->nb_samples);
            if (cap > 0) {
                const size_t need = static_cast<size_t>(cap) * 2u;
                if (swrOutBuf.size() < need) swrOutBuf.resize(need);
                uint8_t* dst = reinterpret_cast<uint8_t*>(swrOutBuf.data());
                const int n = swr_convert(swr, &dst, cap,
                                          const_cast<const uint8_t**>(aFrame->extended_data), aFrame->nb_samples);
                if (n > 0) {
                    pushAudioSamples(swrOutBuf.data(), static_cast<uint32_t>(n) * 2u);
                }
            }
            av_frame_unref(aFrame);
        }
    };

    // Pre-read helper: pulls packets from the MP4 container so Switch's 1-second chunked GOPs
    // NEVER starve audio while waiting to present a video frame!
    auto pumpAudioAhead = [&]() {
        const int rate = m_rate.load(std::memory_order_relaxed);
        if (demuxEof || !ac || !swr || rate <= 0) return;
        const size_t targetSamples = static_cast<size_t>(rate / 2); // Keep ~0.5s of PCM buffered ahead
        while (!m_stop.load() && !m_seekWanted.load() && !demuxEof &&
               queuedAudioFrames() < targetSamples && videoQueue.size() < 90) {
            const int r = av_read_frame(fmt, readPkt);
            if (r < 0) {
                demuxEof = true;
                if (!audioFlushed) {
                    audioFlushed = true;
                    decodeAudioPacket(nullptr);
                }
                break;
            }
            if (readPkt->stream_index == ai) {
                decodeAudioPacket(readPkt);
                av_packet_unref(readPkt);
            } else if (readPkt->stream_index == vi) {
                AVPacket* copy = av_packet_alloc();
                if (copy) {
                    av_packet_move_ref(copy, readPkt);
                    videoQueue.push_back(copy);
                } else {
                    av_packet_unref(readPkt);
                }
            } else {
                av_packet_unref(readPkt);
            }
        }
    };

    auto presentFrame = [&](AVFrame* f, bool previewOnly) -> double {
        const double pts = (f->best_effort_timestamp == AV_NOPTS_VALUE)
            ? clockSec() : std::max(0.0, f->best_effort_timestamp * av_q2d(vtb));
        if (!previewOnly) {
            while (!m_stop.load() && !m_seekWanted.load() && (m_paused.load() || clockSec() + 0.005 < pts)) {
                if (m_paused.load()) {
                    std::unique_lock<std::mutex> lk(m_stateMu);
                    m_stateCv.wait(lk, [&]() {
                        return m_stop.load() || m_seekWanted.load() || !m_paused.load();
                    });
                    continue;
                }
                pumpAudioAhead();
                // If audio stream has completely drained at EOF, don't stall on final video frames
                if (m_rate.load(std::memory_order_relaxed) > 0 && demuxEof && queuedAudioFrames() == 0) break;
                const double remMs = (pts - clockSec()) * 1000.0;
                if (remMs <= 2.0) break;
                const int waitMs = std::clamp(static_cast<int>(remMs - 1.0), 1, 8);
                std::unique_lock<std::mutex> lk(m_stateMu);
                m_stateCv.wait_for(lk, std::chrono::milliseconds(waitMs), [&]() {
                    return m_stop.load() || m_seekWanted.load() || m_paused.load();
                });
            }
            if (m_stop.load() || m_seekWanted.load()) return pts;

            // Dynamic catch-up: shed non-reference frames inside H.264 decode if lagging,
            // and cap consecutive drops so video can NEVER go black/frozen while audio plays!
            const double lag = clockSec() - pts;
            if (lag > 0.16) {
                vc->skip_frame = AVDISCARD_NONREF;
                vc->skip_loop_filter = AVDISCARD_NONREF;
            } else if (lag < 0.05) {
                vc->skip_frame = AVDISCARD_DEFAULT;
                vc->skip_loop_filter = AVDISCARD_DEFAULT;
            }
            if (hasPresentedFrame && lag > 0.14 && consecutiveDrops < 3) {
                ++consecutiveDrops;
                return pts;
            }
        }

        int outW = f->width, outH = f->height;
        if (outW <= 0 || outH <= 0) return pts;
        if (outW > kMaxW || outH > kMaxH) {
            const double k = std::min(static_cast<double>(kMaxW) / outW, static_cast<double>(kMaxH) / outH);
            outW = static_cast<int>(outW * k) & ~1;
            outH = static_cast<int>(outH * k) & ~1;
        }
        const bool same = (outW == f->width && outH == f->height);
        sws = sws_getCachedContext(sws, f->width, f->height, static_cast<AVPixelFormat>(f->format),
                                   outW, outH, AV_PIX_FMT_RGBA,
                                   same ? SWS_POINT : SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
        if (!sws) return pts;
        rgba.resize(static_cast<size_t>(outW) * outH * 4u);
        uint8_t* dst[1] = {rgba.data()};
        const int lines[1] = {outW * 4};
        sws_scale(sws, f->data, f->linesize, 0, f->height, dst, lines);
        {
            std::lock_guard<std::mutex> lk(m_frameMu);
            m_frame.swap(rgba);
            m_w = outW;
            m_h = outH;
            m_fresh = true;
        }
        hasPresentedFrame = true;
        consecutiveDrops = 0;
        m_pos.store(static_cast<float>(pts));
        return pts;
    };

    // Decode & publish the first video frame BEFORE starting audio consumption so H.264
    // B-frame reorder priming (has_b_frames=5 on Switch captures) never puts audio ahead
    // of frame 0 or triggers a blank-video drop spiral!
    auto primeFirstVideoFrame = [&](double fallbackPts) -> double {
        double primedPts = fallbackPts;
        bool gotFrame = false;
        const size_t maxPrimeAudioFrames = static_cast<size_t>(kAudioRingSamples / 4u); // Leave >2s ring headroom while m_audioReady=false

        auto tryReceiveOne = [&]() -> bool {
            if (avcodec_receive_frame(vc, vFrame) == 0) {
                primedPts = presentFrame(vFrame, true);
                av_frame_unref(vFrame);
                gotFrame = true;
                return true;
            }
            return false;
        };

        while (!m_stop.load() && !m_seekWanted.load() && !gotFrame) {
            if (!videoQueue.empty()) {
                AVPacket* vp = videoQueue.front();
                videoQueue.pop_front();
                int sret = avcodec_send_packet(vc, vp);
                if (sret == AVERROR(EAGAIN)) {
                    tryReceiveOne();
                    if (!gotFrame && !m_stop.load() && !m_seekWanted.load())
                        sret = avcodec_send_packet(vc, vp);
                }
                if (!gotFrame && sret == 0) tryReceiveOne();
                av_packet_free(&vp);
                continue;
            }
            if (!demuxEof) {
                const int r = av_read_frame(fmt, readPkt);
                if (r < 0) {
                    demuxEof = true;
                    if (!audioFlushed && queuedAudioFrames() < maxPrimeAudioFrames) {
                        audioFlushed = true;
                        decodeAudioPacket(nullptr);
                    }
                    continue;
                }
                if (readPkt->stream_index == ai) {
                    if (queuedAudioFrames() < maxPrimeAudioFrames) {
                        decodeAudioPacket(readPkt);
                    }
                } else if (readPkt->stream_index == vi) {
                    int sret = avcodec_send_packet(vc, readPkt);
                    if (sret == AVERROR(EAGAIN)) {
                        tryReceiveOne();
                        if (!gotFrame && !m_stop.load() && !m_seekWanted.load())
                            sret = avcodec_send_packet(vc, readPkt);
                    }
                    if (!gotFrame && sret == 0) tryReceiveOne();
                }
                av_packet_unref(readPkt);
                continue;
            }
            if (!videoFlushed) {
                videoFlushed = true;
                avcodec_send_packet(vc, nullptr);
                tryReceiveOne();
            }
            break;
        }
        return primedPts;
    };

    auto drainVideo = [&]() {
        while (!m_stop.load() && !m_seekWanted.load() && avcodec_receive_frame(vc, vFrame) == 0) {
            presentFrame(vFrame, false);
            av_frame_unref(vFrame);
        }
    };

    // Pre-buffer initial audio AND prime video frame 0 BEFORE enabling audio consumption!
    seedClock(0.0);
    pumpAudioAhead();
    const double startPts = primeFirstVideoFrame(0.0);
    seedClock(startPts);
    if (m_rate.load(std::memory_order_relaxed) > 0 && m_hooked.load(std::memory_order_acquire) &&
        !m_stop.load()) {
        m_audioReady.store(true, std::memory_order_seq_cst);
    }

    while (!m_stop.load()) {
        if (m_seekWanted.exchange(false)) {
            if (m_stop.load()) break;
            float by = 0.f;
            {
                std::lock_guard<std::mutex> lk(m_stateMu);
                by = m_seekBy.exchange(0.f);
            }
            const double target = std::clamp(clockSec() + by, 0.0,
                                             std::max(0.0, static_cast<double>(m_dur.load()) - 0.5));
            resetAudioRingSafe();
            if (m_stop.load()) break;
            av_seek_frame(fmt, -1, static_cast<int64_t>(target * AV_TIME_BASE), AVSEEK_FLAG_BACKWARD);
            clearVideoQueue();
            avcodec_flush_buffers(vc);
            vc->skip_frame = AVDISCARD_DEFAULT;
            vc->skip_loop_filter = AVDISCARD_DEFAULT;
            if (ac) avcodec_flush_buffers(ac);
            flushSwr();
            demuxEof = false;
            videoFlushed = false;
            audioFlushed = false;
            consecutiveDrops = 0;
            m_ended.store(false);
            seedClock(target);
            pumpAudioAhead();
            const double seekPts = primeFirstVideoFrame(target);
            seedClock(seekPts);
            if (m_rate.load(std::memory_order_relaxed) > 0 && m_hooked.load(std::memory_order_acquire) &&
                !m_stop.load()) {
                m_audioReady.store(true, std::memory_order_seq_cst);
            }
            continue;
        }
        if (m_paused.load()) {
            std::unique_lock<std::mutex> lk(m_stateMu);
            m_stateCv.wait(lk, [&]() {
                return m_stop.load() || m_seekWanted.load() || !m_paused.load();
            });
            continue;
        }

        pumpAudioAhead();

        if (!videoQueue.empty()) {
            AVPacket* vp = videoQueue.front();
            videoQueue.pop_front();
            int sret = avcodec_send_packet(vc, vp);
            if (sret == AVERROR(EAGAIN)) {
                drainVideo();
                if (!m_stop.load() && !m_seekWanted.load())
                    sret = avcodec_send_packet(vc, vp);
            }
            if (sret == 0) drainVideo();
            av_packet_free(&vp);
            continue;
        }

        if (!demuxEof) {
            const int r = av_read_frame(fmt, readPkt);
            if (r < 0) {
                demuxEof = true;
                if (!audioFlushed) {
                    audioFlushed = true;
                    decodeAudioPacket(nullptr);
                }
                continue;
            }
            if (readPkt->stream_index == ai) {
                decodeAudioPacket(readPkt);
            } else if (readPkt->stream_index == vi) {
                int sret = avcodec_send_packet(vc, readPkt);
                if (sret == AVERROR(EAGAIN)) {
                    drainVideo();
                    if (!m_stop.load() && !m_seekWanted.load())
                        sret = avcodec_send_packet(vc, readPkt);
                }
                if (sret == 0) drainVideo();
            }
            av_packet_unref(readPkt);
            continue;
        }

        if (!videoFlushed) {
            videoFlushed = true;
            avcodec_send_packet(vc, nullptr);
            drainVideo();
            continue;
        }

        // Wait for remaining buffered audio to finish playing, then mark ended (stays alive for A=Replay!)
        if (m_rate.load(std::memory_order_relaxed) == 0 || queuedAudioFrames() == 0) {
            m_ended.store(true);
            std::unique_lock<std::mutex> lk(m_stateMu);
            m_stateCv.wait(lk, [&]() {
                return m_stop.load() || m_seekWanted.load();
            });
        } else {
            std::unique_lock<std::mutex> lk(m_stateMu);
            m_stateCv.wait_for(lk, std::chrono::milliseconds(15), [&]() {
                return m_stop.load() || m_seekWanted.load();
            });
        }
    }

    // NEVER call Mix_HookMusic() from decoder thread — simply halt consumption; main thread unhooks in close()!
    m_audioReady.store(false, std::memory_order_seq_cst);
    clearVideoQueue();
    sws_freeContext(sws);
    swr_free(&swr);
    av_frame_free(&vFrame);
    av_frame_free(&aFrame);
    av_packet_free(&readPkt);
    avcodec_free_context(&vc);
    avcodec_free_context(&ac);
    cleanupDemux();
}

} // namespace chrysalis
