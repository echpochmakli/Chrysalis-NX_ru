// Adapted by HomeNX from Switube by dl3g0, GPL-3.0-or-later.
#include "media_transfer.hpp"
#include "yt_audio_player.hpp"

#include "../../core/DisplayFit.hpp"
#include "pcm_output.hpp"
#include <nxui/core/ThreadPool.hpp>
#include <condition_variable>
#include <thread>
#include <cstdio>
#include <chrono>
#include <cstring>
#include <algorithm>
#include <array>
#include <utility>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavformat/avio.h>
#include <libswresample/swresample.h>
#include <libavutil/channel_layout.h>
}

#include "NXConsoleLog.h"

namespace switube {

namespace {

constexpr size_t AVIO_BUFFER_SIZE = 32 * 1024;

Result startWorker(Thread& thread, std::function<void()> work, std::size_t stackSize) {
  auto context = std::make_unique<std::function<void()>>(std::move(work));
  Result rc = threadCreate(&thread, [](void* opaque) {
    std::unique_ptr<std::function<void()>> task(static_cast<std::function<void()>*>(opaque));
    nxui::moveToWorkerCores();
    (*task)();
  }, context.get(), nullptr, stackSize, 49, -2);
  if (R_FAILED(rc)) {
    thread = {};
    return rc;
  }
  // Hand off ownership before the new thread can execute.
  auto* task = context.release();
  rc = threadStart(&thread);
  if (R_FAILED(rc)) {
    delete task;
    threadClose(&thread);
    thread = {};
  }
  return rc;
}

void joinWorker(Thread& thread) {
  if (!thread.handle) return;
  threadWaitForExit(&thread);
  threadClose(&thread);
  thread = {};
}

struct BufferReader {
  std::vector<uint8_t> buffer;
  size_t readPos = 0;
  bool isDownloading = true;
  std::shared_ptr<std::atomic<bool>> stopToken;
  std::mutex mutex;
  std::condition_variable cv;
  std::string error;
};

int AvioRead(void* opaque, uint8_t* buf, int buf_size) {
  auto* reader = static_cast<BufferReader*>(opaque);
  std::unique_lock<std::mutex> lock(reader->mutex);
  while (true) {
    if (reader->stopToken->load(std::memory_order_acquire)) return AVERROR_EXIT;
    if (reader->readPos < reader->buffer.size()) {
      int avail = static_cast<int>(reader->buffer.size() - reader->readPos);
      int toRead = std::min(buf_size, avail);
      std::memcpy(buf, reader->buffer.data() + reader->readPos, toRead);
      reader->readPos += toRead;
      if (reader->readPos == reader->buffer.size()) {
        reader->buffer.clear();
        reader->readPos = 0;
      } else if (reader->readPos >= 128 * 1024) {
        reader->buffer.erase(reader->buffer.begin(),
                             reader->buffer.begin() + static_cast<std::ptrdiff_t>(reader->readPos));
        reader->readPos = 0;
      }
      lock.unlock();
      reader->cv.notify_all();
      return toRead;
    }
    if (!reader->isDownloading)
      return reader->error.empty() ? AVERROR_EOF : AVERROR(EIO);
    // L-07: Condition-variable wait instead of 50 Hz 20 ms spin-sleep.
    reader->cv.wait(lock, [&]() {
      return reader->stopToken->load(std::memory_order_acquire) ||
             reader->readPos < reader->buffer.size() ||
             !reader->isDownloading;
    });
  }
}

} // namespace

YtAudioPlayer& YtAudioPlayer::getInstance() {
  // H-11: Immortal heap singleton so static destructor never blocks/UAFs on exit.
  static YtAudioPlayer* instance = new YtAudioPlayer();
  return *instance;
}

YtAudioPlayer::~YtAudioPlayer() { stop(250); }

void YtAudioPlayer::setShuttingDown(bool shuttingDown) {
  std::lock_guard<std::mutex> lifeLock(lifecycleMutex_);
  shuttingDown_.store(shuttingDown, std::memory_order_release);
}

void YtAudioPlayer::play(const std::string& url, uint32_t durationMs, uint64_t contentLength) {
  std::lock_guard<std::mutex> lifeLock(lifecycleMutex_);
  // C-02: Guard against abandoned workers invoking play() after shutdown!
  if (shuttingDown_.load(std::memory_order_acquire)) return;
  stopLocked(250);
  auto token = std::make_shared<std::atomic<bool>>(false);
  auto done = std::make_shared<std::atomic<bool>>(false);
  {
    std::lock_guard lock(controlMutex_);
    lastError_.clear();
    currentToken_ = token;
    currentDone_ = done;
    currentWakeReader_ = nullptr;
    durationMs_ = durationMs;
    seekBaseMs_ = 0;
    seekTargetMs_ = -1;
    isPaused_ = false;
    isPlaying_ = true;
  }
  native::pcm::setPaused(false);
  const Result rc = startWorker(decoder_, [this, url, durationMs, contentLength, token, done] {
    try {
      audioWorker(url, durationMs, contentLength, token, done);
    } catch (const std::exception& ex) {
      std::lock_guard lock(controlMutex_);
      if (currentToken_ == token) {
        lastError_ = ex.what();
        isPlaying_ = isPaused_ = false;
        native::pcm::reset();
      }
      done->store(true, std::memory_order_release);
    } catch (...) {
      std::lock_guard lock(controlMutex_);
      if (currentToken_ == token) {
        isPlaying_ = isPaused_ = false;
        native::pcm::reset();
      }
      done->store(true, std::memory_order_release);
    }
  }, 512 * 1024);
  if (R_FAILED(rc)) {
    std::lock_guard lock(controlMutex_);
    isPlaying_ = false;
    currentToken_.reset();
    currentDone_.reset();
    done->store(true, std::memory_order_release);
    lastError_ = "Could not start the stream decoder.";
    nxlog::pushf("Stream decoder thread creation: 0x%08X", rc);
  }
}

uint32_t YtAudioPlayer::getPositionMs() const {
  return seekBaseMs_.load() + native::pcm::positionMs(native::pcm::outputRate());
}

void YtAudioPlayer::seekTo(uint32_t positionMs) {
  if (!seekable_.load()) return; // Non-seekable online stream: never wipe PCM buffer!
  const auto duration = durationMs_.load();
  if (duration) positionMs = std::min(positionMs, duration);
  seekTargetMs_.store(static_cast<int64_t>(positionMs));
  // M-14: Wake audioWorker immediately if blocked inside pcm::enqueue() while paused!
  native::pcm::wake();
}

std::string YtAudioPlayer::takeError() {
  std::lock_guard<std::mutex> lock(controlMutex_);
  return std::exchange(lastError_, {});
}

void YtAudioPlayer::pause() {
  // H-13: Acquire controlMutex_ to prevent racing audioWorker()'s finish guard.
  std::lock_guard<std::mutex> lock(controlMutex_);
  if (!isPlaying_.load()) return;
  native::pcm::setPaused(true);
  isPaused_ = true;
}

void YtAudioPlayer::resume() {
  // H-13: Acquire controlMutex_ and clear isPaused_ even when !isPlaying_ (prevents ghost pause).
  std::lock_guard<std::mutex> lock(controlMutex_);
  native::pcm::setPaused(false);
  isPaused_ = false;
}

void YtAudioPlayer::stopLocked(int maxWaitMs) {
  std::shared_ptr<std::atomic<bool>> tok;
  std::shared_ptr<std::atomic<bool>> done;
  std::function<void()> wakeReader;
  {
    std::lock_guard<std::mutex> lock(controlMutex_);
    tok = currentToken_;
    done = currentDone_;
    wakeReader = currentWakeReader_;
  }
  if (tok) tok->store(true, std::memory_order_release);
  if (wakeReader) wakeReader();
  native::pcm::setPaused(false);
  native::pcm::wake();

  if (decoder_.handle) {
    if (maxWaitMs < 0) {
      joinWorker(decoder_);
    } else {
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(maxWaitMs);
      while (done && !done->load(std::memory_order_acquire) &&
             std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
      if (!done || done->load(std::memory_order_acquire)) {
        joinWorker(decoder_);
      } else {
        // H-11: Bounded stop timeout (transfer stuck in synchronous DNS) — abandon safely.
        decoder_ = {};
        chrysalis::display::setLingeringNetworkThreads(true);
      }
    }
  }

  {
    std::lock_guard<std::mutex> lock(controlMutex_);
    currentToken_.reset();
    currentDone_.reset();
    currentWakeReader_ = nullptr;
    isPlaying_ = false;
    isPaused_ = false;
    seekable_.store(false);
  }
  native::pcm::reset();
}

void YtAudioPlayer::stop() {
  stop(-1);
}

void YtAudioPlayer::stop(int maxWaitMs) {
  std::lock_guard<std::mutex> lifeLock(lifecycleMutex_);
  stopLocked(maxWaitMs);
}

void YtAudioPlayer::requestStopNonBlocking() {
  std::shared_ptr<std::atomic<bool>> tok;
  std::function<void()> wakeReader;
  {
    std::lock_guard<std::mutex> lock(controlMutex_);
    tok = currentToken_;
    wakeReader = currentWakeReader_;
    isPlaying_ = false;
    isPaused_ = false;
    seekable_.store(false);
  }
  if (tok) tok->store(true, std::memory_order_release);
  if (wakeReader) wakeReader();
  native::pcm::setPaused(false);
  native::pcm::wake();
  native::pcm::reset();
}

void YtAudioPlayer::setVolume(float volume) { native::pcm::setVolume(volume); }

void YtAudioPlayer::audioWorker(std::string url, uint32_t durMs, uint64_t contentLength,
                                std::shared_ptr<std::atomic<bool>> stopToken,
                                std::shared_ptr<std::atomic<bool>> doneFlag) {
  auto reader = std::make_shared<BufferReader>();
  reader->stopToken = stopToken;
  {
    std::lock_guard<std::mutex> lock(controlMutex_);
    if (currentToken_ == stopToken) {
      currentWakeReader_ = [reader]() {
        {
          std::lock_guard<std::mutex> rlk(reader->mutex);
        }
        reader->cv.notify_all();
      };
    }
  }
  auto transferDone = std::make_shared<std::atomic<bool>>(true);
  Thread transfer{};
  std::string playbackError;
  bool queuedAudio = false;
  const auto finish = [&](void*) {
    const bool cancelled = stopToken->exchange(true, std::memory_order_acq_rel);
    {
      std::lock_guard<std::mutex> rlk(reader->mutex);
    }
    reader->cv.notify_all();
    if (transfer.handle) {
      // Bound wait on transfer if cancelled while stuck in libcurl synchronous DNS (H-11).
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
      while (!transferDone->load(std::memory_order_acquire) &&
             std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
      if (transferDone->load(std::memory_order_acquire)) {
        joinWorker(transfer);
      } else {
        transfer = {};
        chrysalis::display::setLingeringNetworkThreads(true);
      }
    }
    {
      std::lock_guard lock(controlMutex_);
      if (currentToken_ == stopToken) {
        if (!cancelled) {
          if (!reader->error.empty()) lastError_ = std::move(reader->error);
          else if (!playbackError.empty()) lastError_ = std::move(playbackError);
          else if (!queuedAudio) lastError_ = "Could not decode the audio stream.";
        }
        isPlaying_ = isPaused_ = false;
        seekable_.store(false);
        currentWakeReader_ = nullptr;
        native::pcm::reset();
      }
    }
    doneFlag->store(true, std::memory_order_release);
  };
  std::unique_ptr<void, decltype(finish)> status(this, finish);

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (!native::pcm::outputRate() && !stopToken->load() &&
         std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  const int outputRate = native::pcm::outputRate();
  if (stopToken->load()) return;
  if (!outputRate) {
    playbackError = "HOME audio output is unavailable.";
    return;
  }

  std::unique_ptr<FILE, decltype(&std::fclose)> local(nullptr, std::fclose);
#ifdef HOMENX_STREAMING_MODULE
  if (url.starts_with("sdmc:/")) {
    local.reset(std::fopen(url.c_str(), "rb"));
    if (!local) { playbackError = "Could not read download"; return; }
  }
#endif
  if (!local) transferDone->store(false, std::memory_order_release);
  const Result rc = local ? 0 : startWorker(transfer, [reader, url, stopToken, contentLength, transferDone] {
    std::string failure;
    try {
      failure = native::transferAudio(url, contentLength, *stopToken,
          [reader, stopToken](std::span<const std::uint8_t> bytes) {
            std::unique_lock lock(reader->mutex);
            constexpr size_t kMaxAheadBytes = 512 * 1024;
            // L-07: Condition-variable backpressure wait instead of 50 Hz spin-sleep.
            reader->cv.wait(lock, [&]() {
              return stopToken->load(std::memory_order_acquire) ||
                     (reader->buffer.size() - reader->readPos) < kMaxAheadBytes;
            });
            if (stopToken->load(std::memory_order_acquire)) return false;
            reader->buffer.insert(reader->buffer.end(), bytes.begin(), bytes.end());
            lock.unlock();
            reader->cv.notify_all();
            return true;
          });
    } catch (const std::exception& ex) {
      failure = ex.what();
    } catch (...) {
      failure = "Transfer error.";
    }
    {
      std::lock_guard lock(reader->mutex);
      if (!stopToken->load(std::memory_order_acquire)) reader->error = std::move(failure);
      reader->isDownloading = false;
    }
    reader->cv.notify_all();
    transferDone->store(true, std::memory_order_release);
  }, 512 * 1024);
  if (R_FAILED(rc)) {
    transferDone->store(true, std::memory_order_release);
    playbackError = "Could not start the stream connection.";
    nxlog::pushf("Audio transfer thread creation: 0x%08X", rc);
    return;
  }

  AVFormatContext* fmtCtx = nullptr;
  AVIOContext* avioCtx = nullptr;
  if (stopToken->load()) return;

  uint8_t* avioBuffer = static_cast<uint8_t*>(av_malloc(AVIO_BUFFER_SIZE));
  if (!avioBuffer) {
    nxlog::push("YtAudioPlayer error: av_malloc(AVIO_BUFFER_SIZE) failed");
    return;
  }
  seekable_.store(local != nullptr);
  if (local) {
    auto readFile = +[](void* arg, uint8_t* out, int size) -> int {
        FILE* file = static_cast<FILE*>(arg);
        int n = std::fread(out, 1, size, file);
        return n ? n : std::ferror(file) ? AVERROR(EIO) : AVERROR_EOF;
    };
    auto seekFile = +[](void* arg, int64_t off, int whence) -> int64_t {
        FILE* file = static_cast<FILE*>(arg);
        if (whence == AVSEEK_SIZE) {
            long pos = std::ftell(file);
            if (pos < 0 || std::fseek(file, 0, SEEK_END)) return AVERROR(EIO);
            long size = std::ftell(file);
            return std::fseek(file, pos, SEEK_SET) == 0 ? size : AVERROR(EIO);
        }
        return std::fseek(file, off, whence & ~AVSEEK_FORCE) == 0 ? std::ftell(file) : AVERROR(EIO);
    };
    avioCtx = avio_alloc_context(avioBuffer, AVIO_BUFFER_SIZE, 0, local.get(), readFile, nullptr, seekFile);
  } else {
    avioCtx = avio_alloc_context(avioBuffer, AVIO_BUFFER_SIZE, 0, reader.get(), AvioRead, nullptr, nullptr);
  }
  if (!avioCtx) {
    av_free(avioBuffer);
    nxlog::push("YtAudioPlayer error: avio_alloc_context failed");
    return;
  }

  fmtCtx = avformat_alloc_context();
  if (!fmtCtx) {
    if (avioCtx->buffer) av_freep(&avioCtx->buffer);
    avio_context_free(&avioCtx);
    nxlog::push("YtAudioPlayer error: avformat_alloc_context failed");
    return;
  }
  fmtCtx->pb = avioCtx;
  // Omit AVFMT_FLAG_IGNIDX on local offline files so seeking uses the container index accurately!
  fmtCtx->flags |= AVFMT_FLAG_CUSTOM_IO;
  if (!local) fmtCtx->flags |= AVFMT_FLAG_IGNIDX;

  if (avformat_open_input(&fmtCtx, nullptr, nullptr, nullptr) < 0) {
    nxlog::push("YtAudioPlayer error: avformat_open_input failed");
    if (fmtCtx) {
      fmtCtx->pb = nullptr;
      avformat_close_input(&fmtCtx);
    }
    if (avioCtx) {
      if (avioCtx->buffer) av_freep(&avioCtx->buffer);
      avio_context_free(&avioCtx);
    }
    return;
  }

  if (stopToken->load()) {
    if (fmtCtx) {
      fmtCtx->pb = nullptr;
      avformat_close_input(&fmtCtx);
    }
    if (avioCtx) {
      if (avioCtx->buffer) av_freep(&avioCtx->buffer);
      avio_context_free(&avioCtx);
    }
    return;
  }

  if (avformat_find_stream_info(fmtCtx, nullptr) < 0) {
    nxlog::push("YtAudioPlayer error: avformat_find_stream_info failed");
    if (fmtCtx) {
      fmtCtx->pb = nullptr;
      avformat_close_input(&fmtCtx);
    }
    if (avioCtx) {
      if (avioCtx->buffer) av_freep(&avioCtx->buffer);
      avio_context_free(&avioCtx);
    }
    return;
  }

  const AVCodec* codec = nullptr;
  int streamIdx = av_find_best_stream(fmtCtx, AVMEDIA_TYPE_AUDIO, -1, -1, &codec, 0);
  if (streamIdx < 0 || !codec) {
    nxlog::push("YtAudioPlayer error: no audio stream or codec found");
    if (fmtCtx) {
      fmtCtx->pb = nullptr;
      avformat_close_input(&fmtCtx);
    }
    if (avioCtx) {
      if (avioCtx->buffer) av_freep(&avioCtx->buffer);
      avio_context_free(&avioCtx);
    }
    return;
  }

  AVCodecContext* codecCtx = avcodec_alloc_context3(codec);
  if (!codecCtx) {
    nxlog::push("YtAudioPlayer error: avcodec_alloc_context3 failed (OOM)");
    if (fmtCtx) {
      fmtCtx->pb = nullptr;
      avformat_close_input(&fmtCtx);
    }
    if (avioCtx) {
      if (avioCtx->buffer) av_freep(&avioCtx->buffer);
      avio_context_free(&avioCtx);
    }
    return;
  }
  if (avcodec_parameters_to_context(codecCtx, fmtCtx->streams[streamIdx]->codecpar) < 0 ||
      avcodec_open2(codecCtx, codec, nullptr) < 0) {
    nxlog::push("YtAudioPlayer error: avcodec_open2 failed");
    avcodec_free_context(&codecCtx);
    if (fmtCtx) {
      fmtCtx->pb = nullptr;
      avformat_close_input(&fmtCtx);
    }
    if (avioCtx) {
      if (avioCtx->buffer) av_freep(&avioCtx->buffer);
      avio_context_free(&avioCtx);
    }
    return;
  }

  // Match the actual HOME mixer rate and its signed stereo format.
  SwrContext* swrCtx = nullptr;
  AVChannelLayout outChLayout = AV_CHANNEL_LAYOUT_STEREO;
  AVChannelLayout inChLayout = {};
  if (codecCtx->ch_layout.order != AV_CHANNEL_ORDER_UNSPEC && codecCtx->ch_layout.nb_channels > 0) {
    av_channel_layout_copy(&inChLayout, &codecCtx->ch_layout);
  } else {
    int channels = codecCtx->ch_layout.nb_channels > 0 ? codecCtx->ch_layout.nb_channels : 2;
    av_channel_layout_default(&inChLayout, channels);
  }
  int swrAllocRet = swr_alloc_set_opts2(&swrCtx,
                                        &outChLayout,
                                        AV_SAMPLE_FMT_S16,
                                        outputRate,
                                        &inChLayout,
                                        codecCtx->sample_fmt,
                                        codecCtx->sample_rate,
                                        0, nullptr);
  av_channel_layout_uninit(&inChLayout);
  if (swrAllocRet < 0 || !swrCtx || swr_init(swrCtx) < 0) {
    nxlog::push("YtAudioPlayer error: swr_init failed");
    if (swrCtx) swr_free(&swrCtx);
    avcodec_free_context(&codecCtx);
    if (fmtCtx) {
      fmtCtx->pb = nullptr;
      avformat_close_input(&fmtCtx);
    }
    if (avioCtx) {
      if (avioCtx->buffer) av_freep(&avioCtx->buffer);
      avio_context_free(&avioCtx);
    }
    return;
  }

  AVPacket* pkt = av_packet_alloc();
  AVFrame* frame = av_frame_alloc();
  if (!pkt || !frame) {
    nxlog::push("YtAudioPlayer error: av_packet_alloc/av_frame_alloc failed");
    if (frame) av_frame_free(&frame);
    if (pkt) av_packet_free(&pkt);
    swr_free(&swrCtx);
    avcodec_free_context(&codecCtx);
    if (fmtCtx) {
      fmtCtx->pb = nullptr;
      avformat_close_input(&fmtCtx);
    }
    if (avioCtx) {
      if (avioCtx->buffer) av_freep(&avioCtx->buffer);
      avio_context_free(&avioCtx);
    }
    return;
  }

  constexpr int MAX_OUT_SAMPLES = 8192;
  std::array<int16_t, MAX_OUT_SAMPLES * 2> pcmOut;

  nxlog::pushf("Audio decoding started (%d Hz -> %d Hz, codec: %s)",
               codecCtx->sample_rate, outputRate, codec->name);

  if (durMs == 0 && fmtCtx->duration > 0) {
    const uint32_t probedMs = static_cast<uint32_t>(fmtCtx->duration / (AV_TIME_BASE / 1000));
    if (probedMs > 0) {
      durMs = probedMs;
      durationMs_.store(probedMs);
    }
  }

  auto seekPending = [this]() { return seekTargetMs_.load() >= 0; };
  bool completed = false;
  while (!stopToken->load() && playbackError.empty()) {
    const int64_t seekMs = seekTargetMs_.exchange(-1);
    if (seekMs >= 0 && seekable_.load()) {
      const auto* stream = fmtCtx->streams[streamIdx];
      const int64_t target = (stream->time_base.num > 0 && stream->time_base.den > 0)
          ? av_rescale_q(seekMs, AVRational{1, 1000}, stream->time_base)
          : 0;
      if (av_seek_frame(fmtCtx, streamIdx, target, AVSEEK_FLAG_BACKWARD) >= 0) {
        avcodec_flush_buffers(codecCtx);
        swr_close(swrCtx);
        swr_init(swrCtx);
        seekBaseMs_ = static_cast<uint32_t>(seekMs);
        native::pcm::reset();
        native::pcm::setPaused(isPaused_.load());
      } else {
        nxlog::pushf("YtAudioPlayer: seek failed for %lld ms", seekMs);
      }
    }
    int ret = av_read_frame(fmtCtx, pkt);
    if (ret < 0) {
      if (ret == AVERROR_EOF) {
        // Flush buffered samples from codec & resampler cleanly before marking EOF
        if (avcodec_send_packet(codecCtx, nullptr) == 0) {
          while (avcodec_receive_frame(codecCtx, frame) == 0 && !stopToken->load()) {
            auto* outPtr = reinterpret_cast<uint8_t*>(pcmOut.data());
            const uint8_t** inData = frame->extended_data
                                         ? const_cast<const uint8_t**>(frame->extended_data)
                                         : const_cast<const uint8_t**>(frame->data);
            int outSamples = swr_convert(swrCtx, &outPtr, MAX_OUT_SAMPLES, inData, frame->nb_samples);
            if (outSamples > 0) {
              if (!native::pcm::enqueue(pcmOut.data(), outSamples, *stopToken, seekPending)) break;
              queuedAudio = true;
            }
          }
        }
        auto* outPtr = reinterpret_cast<uint8_t*>(pcmOut.data());
        int tailSamples = swr_convert(swrCtx, &outPtr, MAX_OUT_SAMPLES, nullptr, 0);
        if (tailSamples > 0 && !stopToken->load() && !seekPending()) {
          native::pcm::enqueue(pcmOut.data(), tailSamples, *stopToken, seekPending);
          queuedAudio = true;
        }
        if (seekPending()) continue;
        completed = true;
      } else if (!stopToken->load()) {
        playbackError = "The audio stream was interrupted.";
      }
      break;
    }

    if (pkt->stream_index == streamIdx) {
      if (avcodec_send_packet(codecCtx, pkt) == 0) {
        while (avcodec_receive_frame(codecCtx, frame) == 0) {
          if (stopToken->load() || seekPending()) break;

          auto* outPtr = reinterpret_cast<uint8_t*>(pcmOut.data());
          const uint8_t** inData = frame->extended_data
                                       ? const_cast<const uint8_t**>(frame->extended_data)
                                       : const_cast<const uint8_t**>(frame->data);
          int outSamples = swr_convert(swrCtx,
                                       &outPtr,
                                       MAX_OUT_SAMPLES,
                                       inData,
                                       frame->nb_samples);
          if (outSamples > 0) {
            if (!native::pcm::enqueue(pcmOut.data(), outSamples, *stopToken, seekPending)) {
              // M-14: Check pending seek BEFORE treating enqueue() abort as closed audio output!
              if (seekPending()) break;
              if (!stopToken->load()) playbackError = "HOME audio output closed.";
              break;
            }
            queuedAudio = true;
          }
        }
      }
    }
    av_packet_unref(pkt);
  }

  if (frame) av_frame_free(&frame);
  if (pkt) av_packet_free(&pkt);
  if (swrCtx) swr_free(&swrCtx);
  if (codecCtx) avcodec_free_context(&codecCtx);
  if (fmtCtx) {
    fmtCtx->pb = nullptr;
    avformat_close_input(&fmtCtx);
  }
  if (avioCtx) {
    if (avioCtx->buffer) av_freep(&avioCtx->buffer);
    avio_context_free(&avioCtx);
  }

  nxlog::pushf("YtAudioPlayer: playback loop ended (completed: %s, stopped: %s)",
               completed ? "YES" : "NO", stopToken->load() ? "YES" : "NO");

  if (completed && queuedAudio && native::pcm::drain(*stopToken)) {
    const auto position = getPositionMs();
    if (durMs && position < durMs * 0.8f) {
      playbackError = "The audio stream ended early.";
      return;
    }
    std::function<void()> callback;
    {
      std::lock_guard lock(controlMutex_);
      callback = onComplete_;
    }
    if (callback && !stopToken->load()) callback();
  }
}

} // namespace switube
