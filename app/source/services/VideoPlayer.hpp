#pragma once
#ifdef __SWITCH__
#include <switch.h>
#endif
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace cocoon {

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

    void togglePause() { m_paused.store(!m_paused.load()); }
    void setPaused(bool p) { m_paused.store(p); }
    void skip(float deltaSec);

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

    bool startSource(Source src);
    static void mixHook(void* self, uint8_t* stream, int len);
    void run(Source src);
    void setError(const std::string& msg);
    double clockSec() const;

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

    mutable std::mutex m_errMu;
    std::string m_lastError;

    std::mutex m_frameMu;
    std::vector<uint8_t> m_frame;
    int m_w = 0;
    int m_h = 0;
    bool m_fresh = false;

    std::mutex m_soundMu;
    std::vector<int16_t> m_sound;
    size_t m_soundAt = 0;
    int m_rate = 0;
    bool m_hooked = false;

    std::atomic<double> m_base{0.0};
    std::atomic<uint64_t> m_heard{0};
    std::atomic<uint64_t> m_wallStart{0};
};

} // namespace cocoon
