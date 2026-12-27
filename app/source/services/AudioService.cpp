#include "services/AudioService.hpp"
#include "core/AssetPath.hpp"
#include "core/Config.hpp"
#include "core/WorkerAffinity.hpp"
#include "pcm_output.hpp"
#include <SDL2/SDL.h>
#include <switch.h>
#include <algorithm>
#include <cctype>
#include <fcntl.h>
#include <filesystem>
#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace cocoon {

namespace {
struct SfxEntry { const char* primary; const char* altOverride; };
constexpr SfxEntry kSfxMap[static_cast<int>(SoundId::Count)] = {
    {"navigation.wav",     "move.wav"},      // Move
    {"confirm.wav",        "select.wav"},    // Select
    {"hide_modal.wav",     "back.wav"},      // Back
    {"tab_transition.wav", "tab.wav"},       // Tab
    {"activation.wav",     "folder.wav"},    // Folder
    {"show_modal.wav",     "select.wav"},    // OpenModal
    {"launch_game.wav",    "select.wav"},    // Launch
    {"toggle_on.wav",      "select.wav"},    // ToggleOn
    {"toggle_off.wav",     "back.wav"},      // ToggleOff
    {"slider_up.wav",      "move.wav"},      // SliderUp
    {"slider_down.wav",    "move.wav"},      // SliderDown
};

bool isAudioFile(const fs::path& p) {
    std::string ext = p.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext == ".mp3" || ext == ".ogg" || ext == ".wav" || ext == ".flac" || ext == ".opus";
}

void scanMusicDir(const char* dir, std::vector<std::string>& out) {
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return;
    std::vector<std::string> found;
    auto it = fs::directory_iterator(dir, ec);
    auto end = fs::directory_iterator();
    for (; !ec && it != end; it.increment(ec)) {
        std::error_code fec;
        if (!it->is_regular_file(fec) || fec) continue;
        std::string fn = it->path().filename().string();
        if (fn.empty() || fn[0] == '.') continue;
        if (isAudioFile(it->path())) found.push_back(it->path().string());
    }
    std::sort(found.begin(), found.end());
    for (auto& s : found) {
        if (std::find(out.begin(), out.end(), s) == out.end()) {
            out.push_back(std::move(s));
        }
    }
}

bool readFilePosixCancellable(const std::string& path, size_t maxBytes,
                              const std::atomic<bool>& cancel,
                              std::vector<uint8_t>& out) {
    out.clear();
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) return false;
    struct stat st{};
    if (::fstat(fd, &st) != 0 || st.st_size <= 16 || static_cast<size_t>(st.st_size) > maxBytes) {
        ::close(fd);
        return false;
    }
    out.resize(static_cast<size_t>(st.st_size));
    size_t got = 0;
    while (got < out.size()) {
        if (cancel.load()) {
            ::close(fd);
            out.clear();
            return false;
        }
        const size_t chunk = std::min<size_t>(262144u, out.size() - got);
        const ssize_t r = ::read(fd, out.data() + got, chunk);
        if (r <= 0) {
            ::close(fd);
            out.clear();
            return false;
        }
        got += static_cast<size_t>(r);
    }
    ::close(fd);
    return true;
}

bool openSdlMixerDevice() {
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) < 0)
        return false;
    Mix_Init(MIX_INIT_MP3 | MIX_INIT_OGG | MIX_INIT_FLAC | MIX_INIT_OPUS);
    // 48000 Hz + 4096 samples matches Switch audout native rate & CardsNX buffer size!
    if (Mix_OpenAudio(48000, AUDIO_S16SYS, 2, 4096) < 0) {
        Mix_Quit();
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        return false;
    }
    return true;
}

void readSfxBytesList(const std::string& overrideDir,
                      const std::atomic<bool>& cancel,
                      std::array<std::vector<uint8_t>, static_cast<int>(SoundId::Count)>& out) {
    const std::string customSfxDirs[4] = {
        overrideDir,
        Config::kSoundsDir,
        "sdmc:/switch/CocoonNX/sounds",
        "sdmc:/switch/SwitchU/sounds",
    };
    std::error_code ec;
    for (int i = 0; i < static_cast<int>(SoundId::Count); ++i) {
        if (cancel.load()) return;
        out[i].clear();
        bool loaded = false;
        for (const std::string& dir : customSfxDirs) {
            if (dir.empty()) continue;
            fs::path c1 = fs::path(dir) / kSfxMap[i].primary;
            fs::path c2 = fs::path(dir) / kSfxMap[i].altOverride;
            ec.clear();
            if (fs::is_regular_file(c1, ec) &&
                readFilePosixCancellable(c1.string(), 4u * 1024u * 1024u, cancel, out[i])) {
                loaded = true;
                break;
            }
            ec.clear();
            if (fs::is_regular_file(c2, ec) &&
                readFilePosixCancellable(c2.string(), 4u * 1024u * 1024u, cancel, out[i])) {
                loaded = true;
                break;
            }
        }
        if (!loaded && !cancel.load()) {
            const std::string defPath = assetPath(std::string("sounds/") + kSfxMap[i].primary);
            readFilePosixCancellable(defPath, 4u * 1024u * 1024u, cancel, out[i]);
        }
    }
}

void collectPlaylist(const std::string& themeBgmPath, std::vector<std::string>& out) {
    out.clear();
    if (!themeBgmPath.empty()) {
        out.push_back(themeBgmPath);
    }
    scanMusicDir(Config::kMusicDir, out);
    scanMusicDir("sdmc:/switch/CocoonNX/music", out);
    scanMusicDir("sdmc:/switch/SwitchU/music", out);
    scanMusicDir("sdmc:/config/SwitchU/music", out);
}
} // namespace

void AudioService::startAsync() {
    if (m_ready || m_openStarted) return;
    m_openStarted = true;
    m_openDone.store(false);
    m_openCancel.store(false);
    m_openDeviceOk = false;

    std::string sfxDir = m_pendingSfxDir;
    std::string bgmPath = m_pendingBgmPath;
    m_themeDirtyWhileOpening = false;

    m_openThread = std::thread([this, sfxDir, bgmPath]() {
        moveToWorkerCores();
        if (m_openCancel.load()) {
            m_openDone.store(true);
            return;
        }
        const bool ok = openSdlMixerDevice();
        std::array<std::vector<uint8_t>, static_cast<int>(SoundId::Count)> sfxBytes;
        std::vector<std::string> playlist;
        if (ok && !m_openCancel.load()) {
            readSfxBytesList(sfxDir, m_openCancel, sfxBytes);
            if (!m_openCancel.load()) {
                collectPlaylist(bgmPath, playlist);
            }
        }
        {
            std::lock_guard<std::mutex> lk(m_openMutex);
            m_openDeviceOk = ok;
            m_preloadedSfx = std::move(sfxBytes);
            m_preloadedPlaylist = std::move(playlist);
        }
        m_openDone.store(true);
    });
}

bool AudioService::finishOpenOnMainThread() {
    if (m_ready) return true;
    if (!m_openStarted || !m_openDone.load()) return false;
    if (m_openThread.joinable()) m_openThread.join();

    bool ok = false;
    std::array<std::vector<uint8_t>, static_cast<int>(SoundId::Count)> sfxBytes;
    std::vector<std::string> playlist;
    {
        std::lock_guard<std::mutex> lk(m_openMutex);
        ok = m_openDeviceOk;
        sfxBytes = std::move(m_preloadedSfx);
        playlist = std::move(m_preloadedPlaylist);
    }

    if (!ok) {
        m_openStarted = false;
        return false;
    }

    Mix_AllocateChannels(12);
    int freq = 48000, chans = 2;
    Uint16 fmt = 0;
    Mix_QuerySpec(&freq, &fmt, &chans);
    if (fmt == AUDIO_S16SYS && chans == 2) {
        switube::native::pcm::setOutputRate(freq);
        Mix_SetPostMix([](void* ud, Uint8* stream, int len) {
            auto* self = static_cast<AudioService*>(ud);
            if (!self || self->m_sleeping.load() || len <= 0) return;
            switube::native::pcm::mix(reinterpret_cast<std::int16_t*>(stream),
                                      static_cast<std::size_t>(len) / (sizeof(std::int16_t) * 2));
        }, this);
    }

    m_ready = true;

    if (m_themeDirtyWhileOpening) {
        m_themeDirtyWhileOpening = false;
        loadSfxSet(m_pendingSfxDir);
        buildPlaylist(m_pendingBgmPath);
    } else {
        for (int i = 0; i < static_cast<int>(SoundId::Count); ++i) {
            if (!sfxBytes[i].empty()) {
                SDL_RWops* rw = SDL_RWFromConstMem(sfxBytes[i].data(), static_cast<int>(sfxBytes[i].size()));
                if (rw) m_sfx[i] = Mix_LoadWAV_RW(rw, 1);
            }
        }
        m_playlist = std::move(playlist);
        m_trackIdx = 0;
    }

    Mix_Volume(-1, static_cast<int>(m_sfxVol * MIX_MAX_VOLUME));
    Mix_VolumeMusic(static_cast<int>(m_bgmVol * MIX_MAX_VOLUME));
    switube::native::pcm::setVolume(m_bgmVol <= 0.001f ? 0.0f : std::clamp(m_bgmVol * 1.45f, 0.05f, 1.0f));

    if (m_sleeping.load()) {
        Mix_Pause(-1);
        SDL_PauseAudio(1);
    } else {
        playCurrentTrack(true);
    }
    return true;
}

bool AudioService::ensureReadyNow() {
    if (m_ready) return true;
    if (!m_openStarted) {
        startAsync();
    }
    if (m_openThread.joinable()) {
        m_openThread.join();
    }
    return finishOpenOnMainThread();
}

bool AudioService::initialize() {
    return ensureReadyNow();
}

void AudioService::shutdown() {
    m_openCancel.store(true);
    if (m_openThread.joinable()) m_openThread.join();

    if (!m_ready) {
        // Handle edge case where async thread opened SDL audio right before shutdown()
        bool openedByWorker = false;
        {
            std::lock_guard<std::mutex> lk(m_openMutex);
            openedByWorker = m_openDeviceOk;
            m_openDeviceOk = false;
            for (auto& v : m_preloadedSfx) { v.clear(); v.shrink_to_fit(); }
            m_preloadedPlaylist.clear();
        }
        if (openedByWorker) {
            Mix_CloseAudio();
            Mix_Quit();
            SDL_QuitSubSystem(SDL_INIT_AUDIO);
        }
        m_openStarted = false;
        m_openDone.store(false);
        return;
    }

    m_bgmLoadCancel.store(true);
    if (m_bgmLoader.joinable()) m_bgmLoader.join();
    Mix_SetPostMix(nullptr, nullptr);
    switube::native::pcm::setOutputRate(0);
    Mix_HaltMusic();
    Mix_HaltChannel(-1);
    for (auto*& c : m_sfx) {
        if (c) { Mix_FreeChunk(c); c = nullptr; }
    }
    if (m_bgm) { Mix_FreeMusic(m_bgm); m_bgm = nullptr; }
    m_bgmBuf.clear();
    m_bgmBuf.shrink_to_fit();
    {
        std::lock_guard<std::mutex> lk(m_bgmLoadMutex);
        m_bgmReadyPending = false;
        m_bgmPendingBytes.clear();
        m_bgmPendingBytes.shrink_to_fit();
    }
    Mix_CloseAudio();
    Mix_Quit();
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
    m_ready = false;
    m_openStarted = false;
    m_openDone.store(false);
    m_openDeviceOk = false;
}

void AudioService::loadSfxSet(const std::string& overrideDir) {
    if (!m_ready) return;
    // Halt all mixer channels BEFORE freeing any Mix_Chunk to avoid audio-thread UAF!
    Mix_HaltChannel(-1);

    const std::string customSfxDirs[4] = {
        overrideDir,
        Config::kSoundsDir,
        "sdmc:/switch/CocoonNX/sounds",
        "sdmc:/switch/SwitchU/sounds",
    };

    std::error_code ec;
    for (int i = 0; i < static_cast<int>(SoundId::Count); ++i) {
        if (m_sfx[i]) { Mix_FreeChunk(m_sfx[i]); m_sfx[i] = nullptr; }
        for (const std::string& dir : customSfxDirs) {
            if (dir.empty()) continue;
            fs::path c1 = fs::path(dir) / kSfxMap[i].primary;
            fs::path c2 = fs::path(dir) / kSfxMap[i].altOverride;
            ec.clear();
            if (fs::is_regular_file(c1, ec)) {
                m_sfx[i] = Mix_LoadWAV(c1.string().c_str());
                if (m_sfx[i]) break;
            }
            ec.clear();
            if (fs::is_regular_file(c2, ec)) {
                m_sfx[i] = Mix_LoadWAV(c2.string().c_str());
                if (m_sfx[i]) break;
            }
        }
        if (!m_sfx[i]) {
            const std::string defPath = assetPath(std::string("sounds/") + kSfxMap[i].primary);
            m_sfx[i] = Mix_LoadWAV(defPath.c_str());
        }
    }
}

void AudioService::buildPlaylist(const std::string& themeBgmPath) {
    collectPlaylist(themeBgmPath, m_playlist);
    m_trackIdx = 0;
}

void AudioService::playCurrentTrack(bool fadeIn) {
    if (!m_ready || m_playlist.empty()) return;
    const bool canStart = m_bgmEnabled && !m_externalMusic && !m_sleeping.load();
    if (!canStart) return; // Never burn SD I/O or 6-12 MiB RAM when BGM is disabled or paused!

    m_trackIdx = ((m_trackIdx % static_cast<int>(m_playlist.size())) +
                  static_cast<int>(m_playlist.size())) % static_cast<int>(m_playlist.size());
    const std::string& path = m_playlist[m_trackIdx];

    if (path == m_loadedTrackPath && m_bgm) {
        if (!Mix_PlayingMusic()) {
            Mix_VolumeMusic(static_cast<int>(m_bgmVol * MIX_MAX_VOLUME));
            Mix_FadeInMusic(m_bgm, m_playlist.size() == 1 ? -1 : 1, fadeIn ? 600 : 150);
        }
        return;
    }

    // Don't double-spawn if already loading this exact path
    if (m_bgmLoading.load() && m_bgmPendingPath == path) return;

    m_bgmLoadCancel.store(true);
    if (m_bgmLoader.joinable()) m_bgmLoader.join();

    m_bgmLoadCancel.store(false);
    m_bgmLoading.store(true);
    {
        std::lock_guard<std::mutex> lk(m_bgmLoadMutex);
        m_bgmReadyPending = false;
        m_bgmPendingPath = path;
        m_bgmPendingFadeIn = fadeIn;
        m_bgmPendingBytes.clear();
    }

    // Load up to 12 MiB asynchronously on a worker core so UI stays locked at 60 FPS!
    std::string loadPath = path;
    m_bgmLoader = std::thread([this, loadPath]() {
        moveToWorkerCores();
        constexpr size_t kMaxRamTrackBytes = 12u * 1024u * 1024u;
        std::vector<uint8_t> bytes;
        readFilePosixCancellable(loadPath, kMaxRamTrackBytes, m_bgmLoadCancel, bytes);
        if (!m_bgmLoadCancel.load()) {
            std::lock_guard<std::mutex> lk(m_bgmLoadMutex);
            m_bgmPendingBytes = std::move(bytes);
            m_bgmReadyPending = true;
        }
        m_bgmLoading.store(false);
    });
}

void AudioService::reloadThemeAudio(const std::string& sfxDir, const std::string& bgmPath) {
    m_pendingSfxDir = sfxDir;
    m_pendingBgmPath = bgmPath;
    if (!m_ready) {
        if (m_openStarted) m_themeDirtyWhileOpening = true;
        return;
    }
    loadSfxSet(sfxDir);
    buildPlaylist(bgmPath);
    playCurrentTrack(true);
}

void AudioService::update() {
    if (!m_ready) {
        if (m_openStarted && m_openDone.load()) {
            finishOpenOnMainThread();
        }
        return;
    }

    // Pick up completed background BGM file read on UI thread
    bool ready = false;
    bool fadeIn = true;
    std::string path;
    std::vector<uint8_t> bytes;
    {
        std::lock_guard<std::mutex> lk(m_bgmLoadMutex);
        if (m_bgmReadyPending) {
            ready = true;
            m_bgmReadyPending = false;
            fadeIn = m_bgmPendingFadeIn;
            path = m_bgmPendingPath;
            bytes = std::move(m_bgmPendingBytes);
        }
    }
    if (ready) {
        Mix_HaltMusic();
        if (m_bgm) { Mix_FreeMusic(m_bgm); m_bgm = nullptr; }
        m_bgmBuf = std::move(bytes);
        m_loadedTrackPath = path;
        if (!m_bgmBuf.empty()) {
            SDL_RWops* rw = SDL_RWFromConstMem(m_bgmBuf.data(), static_cast<int>(m_bgmBuf.size()));
            if (rw) {
                m_bgm = Mix_LoadMUS_RW(rw, 1);
            }
            if (!m_bgm) {
                m_bgmBuf.clear();
                m_bgmBuf.shrink_to_fit();
            }
        }
        if (!m_bgm) {
            m_bgm = Mix_LoadMUS(path.c_str());
        }
        if (!m_bgm) {
            m_retryAfterMs = (armTicksToNs(armGetSystemTick()) / 1000000ULL) + 2000ULL;
        } else {
            m_retryAfterMs = 0;
            if (m_bgmEnabled && !m_externalMusic && !m_sleeping.load()) {
                Mix_VolumeMusic(static_cast<int>(m_bgmVol * MIX_MAX_VOLUME));
                Mix_FadeInMusic(m_bgm, m_playlist.size() == 1 ? -1 : 1, fadeIn ? 650 : 200);
            }
        }
        return;
    }

    if (!m_bgmEnabled || m_externalMusic || m_sleeping.load() || m_playlist.empty() || m_bgmLoading.load()) return;
    if (!Mix_PlayingMusic() && !Mix_PausedMusic()) {
        const uint64_t nowMs = armTicksToNs(armGetSystemTick()) / 1000000ULL;
        if (m_retryAfterMs != 0 && nowMs < m_retryAfterMs) return;
        if (m_playlist.size() > 1 && !m_loadedTrackPath.empty()) {
            m_trackIdx = (m_trackIdx + 1) % static_cast<int>(m_playlist.size());
        }
        playCurrentTrack(true);
    }
}

void AudioService::setExternalMusicActive(bool active) {
    if (m_externalMusic == active) return;
    m_externalMusic = active;
    if (!m_ready) return;
    if (m_externalMusic) {
        if (Mix_PlayingMusic() && !Mix_PausedMusic()) Mix_PauseMusic();
    } else if (m_bgmEnabled && !m_sleeping.load()) {
        if (Mix_PausedMusic()) Mix_ResumeMusic();
        else if (!Mix_PlayingMusic()) playCurrentTrack(true);
    }
}

void AudioService::pauseForSleep() {
    if (m_sleeping.exchange(true)) return;
    if (!m_ready) return;
    if (Mix_PlayingMusic() && !Mix_PausedMusic()) Mix_PauseMusic();
    Mix_Pause(-1);
    SDL_PauseAudio(1);
}

void AudioService::resumeFromSleep() {
    if (!m_sleeping.exchange(false)) return;
    if (!m_ready) return;
    SDL_PauseAudio(0);
    Mix_Resume(-1);
    if (m_bgmEnabled && !m_externalMusic) {
        if (Mix_PausedMusic()) Mix_ResumeMusic();
        else if (!Mix_PlayingMusic()) playCurrentTrack(true);
    }
}

std::string AudioService::nextTrack() {
    if (!m_ready || m_playlist.empty()) return {};
    m_trackIdx = (m_trackIdx + 1) % static_cast<int>(m_playlist.size());
    m_loadedTrackPath.clear();
    playCurrentTrack(false);
    return currentTrackName();
}

std::string AudioService::currentTrackName() const {
    if (m_playlist.empty()) return "None";
    int idx = std::clamp(m_trackIdx, 0, static_cast<int>(m_playlist.size()) - 1);
    return fs::path(m_playlist[idx]).stem().string();
}

void AudioService::setVolumes(bool sfxOn, float sfxVol, bool bgmOn, float bgmVol) {
    m_sfxEnabled = sfxOn;
    m_sfxVol = std::clamp(sfxVol, 0.f, 1.f);
    m_bgmEnabled = bgmOn;
    m_bgmVol = std::clamp(bgmVol, 0.f, 1.f);

    if (!m_ready) return;
    Mix_Volume(-1, static_cast<int>(m_sfxVol * MIX_MAX_VOLUME));
    Mix_VolumeMusic(static_cast<int>(m_bgmVol * MIX_MAX_VOLUME));
    switube::native::pcm::setVolume(m_bgmVol <= 0.001f ? 0.0f : std::clamp(m_bgmVol * 1.45f, 0.05f, 1.0f));
    if (m_bgmEnabled && !m_externalMusic && !m_sleeping.load()) {
        if (Mix_PausedMusic()) Mix_ResumeMusic();
        else if (!Mix_PlayingMusic()) playCurrentTrack(true);
    } else if (!m_bgmEnabled && Mix_PlayingMusic()) {
        Mix_FadeOutMusic(250);
    }
}

void AudioService::play(SoundId id) {
    if (!m_ready || !m_sfxEnabled || m_sleeping.load()) return;
    int idx = static_cast<int>(id);
    if (idx < 0 || idx >= static_cast<int>(SoundId::Count) || !m_sfx[idx]) return;
    Mix_VolumeChunk(m_sfx[idx], static_cast<int>(m_sfxVol * MIX_MAX_VOLUME));
    Mix_PlayChannel(-1, m_sfx[idx], 0);
}

} // namespace cocoon
