#pragma once
#include <SDL2/SDL_mixer.h>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace chrysalis {

enum class SoundId : int {
    Move = 0,
    Select,
    Back,
    Tab,
    Folder,
    OpenModal,
    Launch,
    ToggleOn,
    ToggleOff,
    SliderUp,
    SliderDown,
    GiftUnwrap,
    PageSkip,
    BootChime,
    Count,
};

class AudioService {
public:
    ~AudioService() { shutdown(); }

    // Synchronous open (still supported for direct callers / ensureReadyNow)
    bool initialize();
    // CardsNX-style async open on a worker core so startup & wake never stall
    void startAsync();
    // Blocks only if needed so VideoPlayer / YouTube Music always have mixer live
    bool ensureReadyNow();
    bool isReady() const { return m_ready; }

    void requestStop();
    void shutdown();
    void update(); // Completes async open & auto-advances BGM playlist

    void reloadThemeAudio(const std::string& sfxDir, const std::string& bgmPath);
    void setVolumes(bool sfxOn, float sfxVol, bool bgmOn, float bgmVol);
    void setMediaVolume(float vol);
    float mediaVolume() const { return m_mediaVol.load(std::memory_order_relaxed); }
    static constexpr int kSfxPackCustomSd = 5;
    void setSfxPack(int pack);
    int sfxPack() const { return m_sfxPack; }
    void previewSfxPack(int pack);
    void setAmbientBgmMode(int mode);
    int ambientBgmMode() const { return m_ambientBgmMode; }
    void setExternalMusicActive(bool active); // Pauses built-in HOME BGM while YouTube Music streams
    void pauseForSleep();
    void resumeFromSleep();
    void play(SoundId id);
    void playMovePan(float normX);

    // v2.0 Live 32-band logarithmic FFT spectrum tapped lock-free from post-mix audout PCM
    static constexpr int kSpectrumBands = 32;
    void getSpectrum(float outBands[32]) const;
    bool isAudioActive() const;

    std::string nextTrack();
    std::string currentTrackName() const;

private:
    bool finishOpenOnMainThread();
    void requestSfxReloadAsync(const std::string& overrideDir, int pack, bool playPreview);
    void sfxWorkerLoop();
    void applyLoadedSfxChunks(std::array<std::vector<uint8_t>, static_cast<int>(SoundId::Count)>& sfxBytes);
    void requestPlaylistScanAsync(const std::string& themeBgmPath);
    void ensureBgmWorkerStartedLocked();
    void bgmWorkerLoop();
    bool shouldUseAmbientBgm() const;
    void playCurrentTrack(bool fadeIn);
    void tapPostMixPcm(const int16_t* stereoPcm, size_t frames);

    bool m_ready = false;
    bool m_openStarted = false;
    std::atomic<bool> m_openDone{false};
    std::atomic<bool> m_openCancel{false};
    bool m_openDeviceOk = false;
    std::thread m_openThread;
    std::mutex m_openMutex;
    std::array<std::vector<uint8_t>, static_cast<int>(SoundId::Count)> m_preloadedSfx;
    std::vector<std::string> m_preloadedPlaylist;

    std::string m_pendingSfxDir;
    std::string m_pendingBgmPath;
    std::string m_loadedSfxDir;
    int m_sfxPack = 1;           // Default: PlazaWarm (matches Config::sfxPack; 0..5)
    int m_loadedSfxPack = -1;
    int m_ambientBgmMode = 1;    // 0=Off, 1=Auto Fallback, 2=Always Cozy Ambient
    bool m_ambientIsNight = false;
    bool m_ambientManualOverride = false;
    uint64_t m_lastAmbientTimeCheckMs = 0;
    bool m_themeDirtyWhileOpening = false;
    bool m_previewPendingWhileOpening = false;

    bool m_sfxEnabled = true;
    bool m_bgmEnabled = true;
    bool m_externalMusic = false;
    std::atomic<bool> m_sleeping{false};
    float m_sfxVol = 0.88f;
    float m_bgmVol = 0.45f;
    std::atomic<float> m_mediaVol{0.85f};
    uint64_t m_retryAfterMs = 0;

    Mix_Chunk* m_sfx[static_cast<int>(SoundId::Count)]{};
    Mix_Music* m_bgm = nullptr;
    std::vector<uint8_t> m_bgmBuf; // Keeps active track in RAM so audio thread never contends with SD!
    std::vector<std::string> m_playlist;
    int m_trackIdx = 0;
    std::string m_loadedTrackPath;

    // Async non-blocking SFX pack synthesizer/loader (never blocks UI when auditioning packs in Settings!)
    std::thread m_sfxWorker;
    std::mutex m_sfxMutex;
    std::condition_variable m_sfxCv;
    std::atomic<bool> m_sfxStop{false};
    std::atomic<uint64_t> m_sfxGen{0};
    bool m_sfxJobPending = false;
    std::string m_sfxJobDir;
    int m_sfxJobPack = 1;
    bool m_sfxJobPreview = false;
    uint64_t m_sfxJobGen = 0;
    bool m_sfxReadyPending = false;
    bool m_sfxReadyPreview = false;
    int m_sfxReadyPack = 1;
    std::string m_sfxReadyDir;
    std::array<std::vector<uint8_t>, static_cast<int>(SoundId::Count)> m_sfxPendingBytes;

    // Persistent CV-driven BGM file reader / ambient synthesizer / playlist scanner (H-03, M-15)
    std::thread m_bgmLoader;
    std::mutex m_bgmLoadMutex;
    std::condition_variable m_bgmLoadCv;
    std::atomic<bool> m_bgmWorkerStop{false};
    std::atomic<bool> m_bgmLoading{false};
    std::atomic<bool> m_bgmLoadCancel{false};
    std::atomic<uint64_t> m_bgmGen{0};
    bool m_bgmJobPending = false;
    bool m_bgmJobFadeIn = true;
    std::string m_bgmJobPath;
    uint64_t m_bgmJobGen = 0;
    bool m_bgmScanPending = false;
    std::string m_bgmScanThemePath;
    uint64_t m_bgmScanGen = 0;
    bool m_bgmScanReady = false;
    std::vector<std::string> m_bgmScannedPlaylist;
    bool m_bgmReadyPending = false;
    bool m_bgmPendingFadeIn = true;
    std::string m_bgmPendingPath;
    std::vector<uint8_t> m_bgmPendingBytes;
    int m_consecutiveBgmFailures = 0;
    bool m_playlistFailedAll = false;

    // Lock-free 8-slot 1024-sample mono ring tapped from Mix_SetPostMix (audout thread: 0 allocs, 0 locks)
    static constexpr uint32_t kFftSize = 1024;
    static constexpr uint32_t kFftSlots = 8;
    float m_cbAccum[kFftSize]{};
    uint32_t m_cbPos = 0;
    float m_fftSlots[kFftSlots][kFftSize]{};
    std::atomic<uint32_t> m_fftSeq{0};
    std::atomic<int> m_outputSampleRate{48000};
    std::atomic<uint64_t> m_lastAudioActiveMs{0};

    // UI-thread smoothed spectrum state (updated on demand in getSpectrum)
    mutable uint32_t m_fftReadSeq = 0;
    mutable uint64_t m_lastSpecUpdateMs = 0;
    mutable uint64_t m_lastFftComputeMs = 0;
    mutable std::array<float, kSpectrumBands> m_targetBands{};
    mutable std::array<float, kSpectrumBands> m_smoothedBands{};
};

} // namespace chrysalis
