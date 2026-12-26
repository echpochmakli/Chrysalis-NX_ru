#pragma once
#include <SDL2/SDL_mixer.h>
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace cocoon {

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
    Count,
};

class AudioService {
public:
    ~AudioService() { shutdown(); }
    bool initialize();
    void shutdown();
    void update(); // Auto-advances BGM playlist when a track finishes

    void reloadThemeAudio(const std::string& sfxDir, const std::string& bgmPath);
    void setVolumes(bool sfxOn, float sfxVol, bool bgmOn, float bgmVol);
    void setExternalMusicActive(bool active); // Pauses built-in HOME BGM while YouTube Music streams
    void pauseForSleep();
    void resumeFromSleep();
    void play(SoundId id);

    std::string nextTrack();
    std::string currentTrackName() const;

private:
    void loadSfxSet(const std::string& overrideDir);
    void buildPlaylist(const std::string& themeBgmPath);
    void playCurrentTrack(bool fadeIn);

    bool m_ready = false;
    bool m_sfxEnabled = true;
    bool m_bgmEnabled = true;
    bool m_externalMusic = false;
    std::atomic<bool> m_sleeping{false};
    float m_sfxVol = 0.88f;
    float m_bgmVol = 0.45f;
    uint64_t m_retryAfterMs = 0;

    Mix_Chunk* m_sfx[static_cast<int>(SoundId::Count)]{};
    Mix_Music* m_bgm = nullptr;
    std::vector<uint8_t> m_bgmBuf; // Keeps active track in RAM so audio thread never contends with SD!
    std::vector<std::string> m_playlist;
    int m_trackIdx = 0;
    std::string m_loadedTrackPath;

    // Async BGM file reader so 6-12 MiB MP3 reads NEVER stall the 60 FPS UI thread!
    std::thread m_bgmLoader;
    std::mutex m_bgmLoadMutex;
    std::atomic<bool> m_bgmLoading{false};
    std::atomic<bool> m_bgmLoadCancel{false};
    bool m_bgmReadyPending = false;
    bool m_bgmPendingFadeIn = true;
    std::string m_bgmPendingPath;
    std::vector<uint8_t> m_bgmPendingBytes;
};

} // namespace cocoon
