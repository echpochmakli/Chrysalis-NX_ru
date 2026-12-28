#pragma once
#ifdef __SWITCH__
#include <switch.h>
#endif
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace chrysalis {

class VideoPlayer {
public:
    ~VideoPlayer() { close(); }

    bool open(const std::string& path);
#ifdef __SWITCH__
    bool openCapsa(const CapsAlbumFileId& fileId);
#endif
    void close();

    bool isOpen() const { return m_open.load(); }
    bool isPaused() const { return m_paused.load(); }
    bool hasEnded() const { return m_ended.load(); }
    bool hasFailed() const { return m_failed.load(); }
    float positionSec() const { return m_pos.load(); }
    float durationSec() const { return m_dur.load(); }
    std::string lastError() const {
        std::lock_guard<std::mutex> lk(m_errMu);
        return m_lastError;
    }

    void togglePause();
    void setPaused(bool p);
    void skip(float deltaSec);
    void setVolume(float vol);
    float volume() const { return m_volume.load(std::memory_order_relaxed); }

    // Swaps latest decoded RGBA frame into caller buffer without reallocating 3.5 MB/frame
    bool takeFrame(std::vector<uint8_t>& rgba, int& w, int& h);

private:
    struct Source {
        bool useCapsa = false;
        std::string path;
#ifdef __SWITCH__
        CapsAlbumFileId fileId{};
#endif
    };

    // Power-of-two fixed-capacity stereo S16 ring buffer (131,072 stereo frames = ~2.73s @ 48 kHz)
    static constexpr uint32_t kAudioRingSamples = 1u << 18;
    static constexpr uint32_t kAudioRingMask    = kAudioRingSamples - 1u;

    bool startSource(Source src);
    void unhookAudioOnMainThread();
    static void mixHook(void* self, uint8_t* stream, int len);
    void run(Source src);
    void setError(const std::string& msg);
    double clockSec() const;
    uint32_t queuedAudioFrames() const;
    void pushAudioSamples(const int16_t* samples, uint32_t sampleCount);
    void resetAudioRingSafe();

#ifdef __SWITCH__
    Thread m_nxThread{};
    bool m_nxThreadActive = false;
#else
    std::thread m_thread;
#endif
    std::atomic<bool> m_open{false};
    std::atomic<bool> m_stop{false};
    std::atomic<bool> m_paused{false};
    std::atomic<bool> m_ended{false};
    std::atomic<bool> m_failed{false};
    std::atomic<float> m_pos{0.f};
    std::atomic<float> m_dur{0.f};
    std::atomic<bool> m_seekWanted{false};
    std::atomic<float> m_seekBy{0.f};
    std::atomic<float> m_volume{1.0f};

    mutable std::mutex m_errMu;
    std::string m_lastError;

    std::mutex m_frameMu;
    std::vector<uint8_t> m_frame;
    int m_w = 0;
    int m_h = 0;
    bool m_fresh = false;

    // Lock-free SPSC audio ring buffer (allocated before Mix_HookMusic, freed after unhooking)
    std::vector<int16_t> m_ringBuf;
    std::atomic<uint32_t> m_ringRead{0};
    std::atomic<uint32_t> m_ringWrite{0};
    std::atomic<int> m_rate{0};
    std::atomic<bool> m_hooked{false};       // Touched ONLY via Mix_HookMusic on main/UI thread!
    std::atomic<bool> m_audioReady{false};   // True while decoder allows mixHook to consume ring
    std::atomic<bool> m_inMixHook{false};    // Dekker handshake for race-free seek flush

    mutable std::mutex m_stateMu;
    std::condition_variable m_stateCv;

    std::atomic<double> m_base{0.0};
    std::atomic<uint64_t> m_heard{0};
    std::atomic<uint64_t> m_wallStart{0};
    std::atomic<uint64_t> m_pausedAtNs{0};
};

} // namespace chrysalis
