#include "services/VideoPlayer.hpp"
#include "core/WorkerAffinity.hpp"
#include <SDL2/SDL.h>
#include <SDL2/SDL_mixer.h>
#include <switch.h>
#include <algorithm>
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

namespace cocoon {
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
            r->cachedBlock = static_cast<int64_t>(blk);
        }

        const size_t offInBlk = static_cast<size_t>(r->pos - blk);
        const uint64_t remFile = r->size - r->pos;
        const size_t remBlk = static_cast<size_t>(kCapsaBlockSize) - offInBlk;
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

void VideoPlayer::close() {
    m_stop.store(true);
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
    if (m_hooked) {
        Mix_HookMusic(nullptr, nullptr);
        m_hooked = false;
    }
    m_open.store(false);
    {
        std::lock_guard<std::mutex> lk(m_soundMu);
        m_sound.clear();
        m_sound.shrink_to_fit();
        m_soundAt = 0;
    }
    {
        std::lock_guard<std::mutex> lk(m_frameMu);
        m_frame.clear();
        m_frame.shrink_to_fit();
        m_fresh = false;
        m_w = m_h = 0;
    }
}

bool VideoPlayer::takeFrame(std::vector<uint8_t>& rgba, int& w, int& h) {
    std::lock_guard<std::mutex> lk(m_frameMu);
    if (!m_fresh) return false;
    rgba.swap(m_frame);
    w = m_w;
    h = m_h;
    m_fresh = false;
    return true;
}

void VideoPlayer::skip(float deltaSec) {
    m_seekBy.store(m_seekBy.load() + deltaSec);
    m_seekWanted.store(true);
}

// CardsNX SDL_mixer music hook: smoothly hands video audio to mixer in place of HOME BGM
void VideoPlayer::mixHook(void* self, uint8_t* stream, int len) {
    auto* p = static_cast<VideoPlayer*>(self);
    std::memset(stream, 0, static_cast<size_t>(len));
    if (p->m_paused.load()) return;
    std::lock_guard<std::mutex> lk(p->m_soundMu);
    const size_t want = static_cast<size_t>(len) / sizeof(int16_t);
    const size_t have = p->m_sound.size() - p->m_soundAt;
    const size_t n = std::min(want, have);
    if (n > 0) {
        std::memcpy(stream, p->m_sound.data() + p->m_soundAt, n * sizeof(int16_t));
        p->m_soundAt += n;
        if (p->m_soundAt > (1u << 16)) {
            p->m_sound.erase(p->m_sound.begin(),
                             p->m_sound.begin() + static_cast<std::ptrdiff_t>(p->m_soundAt));
            p->m_soundAt = 0;
        }
        p->m_heard.fetch_add(n / 2);
    }
}

double VideoPlayer::clockSec() const {
    if (m_rate > 0) return m_base.load() + static_cast<double>(m_heard.load()) / m_rate;
    return m_base.load() + static_cast<double>(nowNs() - m_wallStart.load()) / 1e9;
}

bool VideoPlayer::startSource(Source src) {
    close();
    m_stop.store(false);
    m_paused.store(false);
    m_ended.store(false);
    m_failed.store(false);
    m_seekWanted.store(false);
    m_seekBy.store(0.f);
    m_pos.store(0.f);
    m_dur.store(0.f);
    m_rate = 0;
    m_fresh = false;
    setError("");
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
        m_open.store(false);
        setError("Could not start video decoder thread");
        return false;
    }
    LaunchCtx* raw = ctx.release();
    rc = threadStart(&m_nxThread);
    if (R_FAILED(rc)) {
        delete raw;
        threadClose(&m_nxThread);
        m_nxThread = {};
        m_open.store(false);
        setError("Could not launch video decoder thread");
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
        setError("Out of memory opening video clip");
        m_failed.store(true);
        m_ended.store(true);
        return;
    }

    if (src.useCapsa) {
        capsaReader = std::make_unique<CapsaStreamReader>();
        Result rc = capsaOpenAlbumMovieStream(&capsaReader->stream, &src.fileId);
        if (R_FAILED(rc) || capsaReader->stream == 0) {
            av_free(avioBuf);
            char buf[64]{};
            std::snprintf(buf, sizeof(buf), "Could not open Album movie stream (0x%X)", rc);
            setError(buf);
            m_failed.store(true);
            m_ended.store(true);
            return;
        }
        u64 streamSz = 0;
        rc = capsaGetAlbumMovieStreamSize(capsaReader->stream, &streamSz);
        if (R_FAILED(rc) || streamSz < 128) {
            av_free(avioBuf);
            setError("Album video clip is empty or unreadable");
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
            setError("Could not open video file on microSD");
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
        setError("Could not allocate video I/O context");
        m_failed.store(true);
        m_ended.store(true);
        return;
    }

    fmt = avformat_alloc_context();
    if (!fmt) {
        cleanupDemux();
        setError("Could not allocate video demuxer");
        m_failed.store(true);
        m_ended.store(true);
        return;
    }
    fmt->pb = avioCtx;
    fmt->flags |= AVFMT_FLAG_CUSTOM_IO;

    if (avformat_open_input(&fmt, nullptr, nullptr, nullptr) < 0) {
        cleanupDemux();
        setError("Could not demux MP4 video clip");
        m_failed.store(true);
        m_ended.store(true);
        return;
    }
    if (avformat_find_stream_info(fmt, nullptr) < 0) {
        cleanupDemux();
        setError("Could not read MP4 stream info");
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
        c->thread_count = 1; // Keep decode pinned on worker cores 1/2 (matches CardsNX!)
        if (avcodec_open2(c, codec, nullptr) < 0) avcodec_free_context(&c);
        return c;
    };

    AVCodecContext* vc = openCodec(vi);
    AVCodecContext* ac = openCodec(ai);
    if (!vc) {
        avcodec_free_context(&ac);
        cleanupDemux();
        setError("Unsupported video codec in clip");
        m_failed.store(true);
        m_ended.store(true);
        return;
    }

    SwrContext* swr = nullptr;
    int freq = 0, channels = 0;
    Uint16 format = 0;
    if (ac && Mix_QuerySpec(&freq, &format, &channels) && channels == 2) {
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
            m_rate = freq;
        } else {
            swr_free(&swr);
        }
        av_channel_layout_uninit(&inLayout);
    }

    SwsContext* sws = nullptr;
    std::vector<uint8_t> rgba;
    AVPacket* readPkt = av_packet_alloc();
    AVFrame* vFrame = av_frame_alloc();
    AVFrame* aFrame = av_frame_alloc();
    std::deque<AVPacket*> videoQueue;
    const AVRational vtb = fmt->streams[vi]->time_base;
    uint64_t pausedAt = 0;
    bool demuxEof = false;
    bool videoFlushed = false;
    bool audioFlushed = false;

    auto clearVideoQueue = [&]() {
        for (AVPacket* p : videoQueue) av_packet_free(&p);
        videoQueue.clear();
    };

    auto queuedAudioFrames = [&]() -> size_t {
        std::lock_guard<std::mutex> lk(m_soundMu);
        return (m_sound.size() - m_soundAt) / 2;
    };

    auto decodeAudioPacket = [&](const AVPacket* pkt) {
        if (!ac || !swr) return;
        if (avcodec_send_packet(ac, pkt) < 0) return;
        while (!m_stop.load() && avcodec_receive_frame(ac, aFrame) == 0) {
            const int cap = swr_get_out_samples(swr, aFrame->nb_samples);
            if (cap > 0) {
                std::vector<int16_t> out(static_cast<size_t>(cap) * 2u);
                uint8_t* dst = reinterpret_cast<uint8_t*>(out.data());
                const int n = swr_convert(swr, &dst, cap,
                                          const_cast<const uint8_t**>(aFrame->extended_data), aFrame->nb_samples);
                if (n > 0) {
                    std::lock_guard<std::mutex> lk(m_soundMu);
                    m_sound.insert(m_sound.end(), out.begin(), out.begin() + n * 2);
                }
            }
            av_frame_unref(aFrame);
        }
    };

    // Pre-read helper: pulls packets from the MP4 container so Switch's 1-second chunked GOPs
    // NEVER starve audio while waiting to present a video frame!
    auto pumpAudioAhead = [&]() {
        if (demuxEof || !ac || !swr || m_rate <= 0) return;
        const size_t targetSamples = static_cast<size_t>(m_rate / 2); // Keep ~0.5s of PCM buffered ahead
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

    // Pre-buffer initial audio chunk BEFORE engaging Mix_HookMusic so audio clock starts at 0.000s cleanly!
    pumpAudioAhead();
    m_base.store(0.0);
    m_heard.store(0);
    m_wallStart.store(nowNs());
    if (m_rate > 0) {
        Mix_HookMusic(&VideoPlayer::mixHook, this);
        m_hooked = true;
    }

    auto presentFrame = [&](AVFrame* f) {
        const double pts = (f->best_effort_timestamp == AV_NOPTS_VALUE)
            ? clockSec() : (f->best_effort_timestamp * av_q2d(vtb));
        while (!m_stop.load() && !m_seekWanted.load() && (m_paused.load() || clockSec() + 0.005 < pts)) {
            if (m_paused.load() && !pausedAt) pausedAt = nowNs();
            pumpAudioAhead();
            // If audio stream has completely drained at EOF, don't stall on final video frames
            if (m_rate > 0 && demuxEof && queuedAudioFrames() == 0) break;
            napMs(4);
        }
        if (pausedAt && !m_paused.load()) {
            m_wallStart.store(m_wallStart.load() + (nowNs() - pausedAt));
            pausedAt = 0;
        }
        if (m_stop.load() || m_seekWanted.load()) return;
        if (clockSec() > pts + 0.12) return; // Late frame: drop to stay locked to audio (CardsNX!)

        int outW = f->width, outH = f->height;
        if (outW <= 0 || outH <= 0) return;
        if (outW > kMaxW || outH > kMaxH) {
            const double k = std::min(static_cast<double>(kMaxW) / outW, static_cast<double>(kMaxH) / outH);
            outW = static_cast<int>(outW * k) & ~1;
            outH = static_cast<int>(outH * k) & ~1;
        }
        const bool same = (outW == f->width && outH == f->height);
        sws = sws_getCachedContext(sws, f->width, f->height, static_cast<AVPixelFormat>(f->format),
                                   outW, outH, AV_PIX_FMT_RGBA,
                                   same ? SWS_POINT : SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (!sws) return;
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
        m_pos.store(static_cast<float>(pts));
    };

    auto drainVideo = [&]() {
        while (!m_stop.load() && !m_seekWanted.load() && avcodec_receive_frame(vc, vFrame) == 0) {
            presentFrame(vFrame);
            av_frame_unref(vFrame);
        }
    };

    while (!m_stop.load()) {
        if (m_seekWanted.exchange(false)) {
            const float by = m_seekBy.exchange(0.f);
            const double target = std::clamp(clockSec() + by, 0.0,
                                             std::max(0.0, static_cast<double>(m_dur.load()) - 0.5));
            av_seek_frame(fmt, -1, static_cast<int64_t>(target * AV_TIME_BASE), AVSEEK_FLAG_BACKWARD);
            clearVideoQueue();
            avcodec_flush_buffers(vc);
            if (ac) avcodec_flush_buffers(ac);
            {
                std::lock_guard<std::mutex> lk(m_soundMu);
                m_sound.clear();
                m_soundAt = 0;
            }
            demuxEof = false;
            videoFlushed = false;
            audioFlushed = false;
            m_ended.store(false);
            m_base.store(target);
            m_pos.store(static_cast<float>(target));
            m_heard.store(0);
            m_wallStart.store(nowNs());
            pausedAt = m_paused.load() ? nowNs() : 0;
            pumpAudioAhead();
            continue;
        }
        if (m_paused.load()) {
            if (!pausedAt) pausedAt = nowNs();
            napMs(20);
            continue;
        }
        if (pausedAt) {
            m_wallStart.store(m_wallStart.load() + (nowNs() - pausedAt));
            pausedAt = 0;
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
        if (m_rate == 0 || queuedAudioFrames() == 0) {
            m_ended.store(true);
            napMs(25);
        } else {
            napMs(15);
        }
    }

    if (m_hooked) {
        Mix_HookMusic(nullptr, nullptr);
        m_hooked = false;
    }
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

} // namespace cocoon
