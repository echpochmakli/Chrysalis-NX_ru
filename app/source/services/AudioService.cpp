#include "services/AudioService.hpp"
#include "core/AssetPath.hpp"
#include "core/ClockWrap.hpp"
#include "core/Config.hpp"
#include "core/WorkerAffinity.hpp"
#include "services/ProceduralSfx.hpp"
#include "pcm_output.hpp"
#include <SDL2/SDL.h>
#include <switch.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace chrysalis {

static_assert(static_cast<int>(SoundId::Count) == static_cast<int>(ProceduralSound::Count),
              "SoundId and ProceduralSound enums must stay 1-to-1 aligned");

namespace {
constexpr float kPi = 3.14159265358979323846f;
constexpr const char* kAmbientDayKey   = "__ambient__:day";
constexpr const char* kAmbientNightKey = "__ambient__:night";
constexpr const char* kSetupThemeKey   = "__ambient__:setup";

inline bool isAmbientKey(const std::string& p) {
    return p == kAmbientDayKey || p == kAmbientNightKey;
}

inline bool isNightHourNow() {
    std::tm tmBuf{};
    if (chrysalis::clock::toLocalTm(chrysalis::clock::nowUtcSec(), tmBuf)) {
        return (tmBuf.tm_hour >= 19 || tmBuf.tm_hour < 7);
    }
    return false;
}

inline uint64_t audioNowMs() {
    return armTicksToNs(armGetSystemTick()) / 1000000ULL;
}

struct FftTables {
    static constexpr int N = 1024;
    static constexpr int HalfN = N / 2;
    float hann[N]{};
    uint16_t bitRev[N]{};
    float twRe[HalfN]{};
    float twIm[HalfN]{};

    FftTables() {
        for (int i = 0; i < N; ++i) {
            hann[i] = 0.5f * (1.0f - std::cos((2.0f * kPi * static_cast<float>(i)) / static_cast<float>(N - 1)));
            uint16_t rev = 0;
            int x = i;
            for (int b = 0; b < 10; ++b) {
                rev = static_cast<uint16_t>((rev << 1) | (x & 1));
                x >>= 1;
            }
            bitRev[i] = rev;
        }
        for (int k = 0; k < HalfN; ++k) {
            const float ang = -2.0f * kPi * static_cast<float>(k) / static_cast<float>(N);
            twRe[k] = std::cos(ang);
            twIm[k] = std::sin(ang);
        }
    }
};

const FftTables& fftTables() {
    static const FftTables tables;
    return tables;
}
struct SfxEntry { const char* primary; const char* altOverride; };
constexpr SfxEntry kSfxMap[static_cast<int>(SoundId::Count)] = {
    {"navigation.wav",     "move.wav"},          // Move
    {"confirm.wav",        "select.wav"},        // Select
    {"hide_modal.wav",     "back.wav"},          // Back
    {"tab_transition.wav", "tab.wav"},           // Tab
    {"activation.wav",     "folder.wav"},        // Folder
    {"show_modal.wav",     "select.wav"},        // OpenModal
    {"launch_game.wav",    "select.wav"},        // Launch
    {"toggle_on.wav",      "select.wav"},        // ToggleOn
    {"toggle_off.wav",     "back.wav"},          // ToggleOff
    {"slider_up.wav",      "move.wav"},          // SliderUp
    {"slider_down.wav",    "move.wav"},          // SliderDown
    {"gift.wav",           "gift_unwrap.wav"},   // GiftUnwrap
    {"page_skip.wav",      "tab_transition.wav"},// PageSkip
    {"boot_chime.wav",     "show_modal.wav"},    // BootChime
};

bool isAudioFile(const fs::path& p) {
    std::string ext = p.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext == ".mp3" || ext == ".ogg" || ext == ".wav" || ext == ".flac" || ext == ".opus";
}

void scanMusicDir(const char* dir, std::vector<std::string>& out,
                  const std::atomic<bool>* cancel = nullptr) {
    if (cancel && cancel->load(std::memory_order_relaxed)) return;
    std::error_code ec;
    if (!fs::is_directory(dir, ec) || ec) return;
    std::vector<std::string> found;
    auto it = fs::directory_iterator(dir, fs::directory_options::skip_permission_denied, ec);
    const auto end = fs::directory_iterator();
    while (!ec && it != end) {
        if (cancel && cancel->load(std::memory_order_relaxed)) return;
        std::error_code fec;
        if (it->is_regular_file(fec) && !fec) {
            std::string fn = it->path().filename().string();
            if (!fn.empty() && fn[0] != '.' && isAudioFile(it->path())) {
                found.push_back(it->path().string());
            }
        }
        ec.clear();
        it.increment(ec);
    }
    std::sort(found.begin(), found.end());
    for (auto& s : found) {
        if (std::find(out.begin(), out.end(), s) == out.end()) {
            out.push_back(std::move(s));
        }
    }
}

template <typename CancelPred>
bool readFilePosixCancellablePred(const std::string& path, size_t maxBytes,
                                  const CancelPred& shouldCancel,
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
        if (shouldCancel()) {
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

bool readFilePosixCancellable(const std::string& path, size_t maxBytes,
                              const std::atomic<bool>& cancel,
                              std::vector<uint8_t>& out) {
    return readFilePosixCancellablePred(path, maxBytes, [&cancel]() { return cancel.load(); }, out);
}

bool openSdlMixerDevice() {
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) < 0)
        return false;
    Mix_Init(MIX_INIT_MP3 | MIX_INIT_OGG | MIX_INIT_FLAC | MIX_INIT_OPUS);
    // 48000 Hz + 2048 samples (~42.7 ms/buf) halves audout double-buffer exit drain safely (H-03).
    if (Mix_OpenAudio(48000, AUDIO_S16SYS, 2, 2048) < 0) {
        Mix_Quit();
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        return false;
    }
    return true;
}

template <typename CancelPred>
void readSfxBytesList(const std::string& overrideDir,
                      int sfxPack,
                      const CancelPred& shouldCancel,
                      std::array<std::vector<uint8_t>, static_cast<int>(SoundId::Count)>& out) {
    const int pack = std::clamp(sfxPack, 0, AudioService::kSfxPackCustomSd);
    const bool isProcedural = (pack >= 0 && pack <= static_cast<int>(SfxPack::WiiMinimal));
    const bool isCustomSd   = (pack == AudioService::kSfxPackCustomSd);
    std::array<std::string, 4> customSfxDirs{};
    if (isCustomSd) {
        customSfxDirs = {
            overrideDir,
            Config::kSoundsDir,
            "sdmc:/switch/SwitchU/sounds",
            "sdmc:/config/SwitchU/sounds",
        };
    }
    std::error_code ec;
    for (int i = 0; i < static_cast<int>(SoundId::Count); ++i) {
        if (shouldCancel()) return;
        out[i].clear();
        bool loaded = false;

        if (isProcedural) {
            // 0=ChrysalisGlass, 1=PlazaWarm, 2=PocketCrisp, 3=WiiMinimal:
            // Synthesize directly without SD/theme overrides so every procedural pack sounds distinct!
            out[i] = synthesizeSfxWav(static_cast<SfxPack>(pack), static_cast<ProceduralSound>(i), 48000);
            if (!out[i].empty()) loaded = true;
        } else if (isCustomSd) {
            // 5=Custom / SD Sounds: load theme & SD card WAV overrides in priority order
            for (const std::string& dir : customSfxDirs) {
                if (dir.empty()) continue;
                fs::path c1 = fs::path(dir) / kSfxMap[i].primary;
                fs::path c2 = fs::path(dir) / kSfxMap[i].altOverride;
                ec.clear();
                if (fs::is_regular_file(c1, ec) &&
                    readFilePosixCancellablePred(c1.string(), 4u * 1024u * 1024u, shouldCancel, out[i])) {
                    loaded = true;
                    break;
                }
                ec.clear();
                if (fs::is_regular_file(c2, ec) &&
                    readFilePosixCancellablePred(c2.string(), 4u * 1024u * 1024u, shouldCancel, out[i])) {
                    loaded = true;
                    break;
                }
            }
        }
        // pack == 4 (ClassicRomfs) skips both procedural synth and SD overrides to load RomFS directly.

        // Classic RomFS sounds/*.wav (primary for pack 4, fallback for missing SD sounds in pack 5 or empty synth)
        if (!loaded && !shouldCancel()) {
            const std::string def1 = assetPath(std::string("sounds/") + kSfxMap[i].primary);
            if (!readFilePosixCancellablePred(def1, 4u * 1024u * 1024u, shouldCancel, out[i])) {
                const std::string def2 = assetPath(std::string("sounds/") + kSfxMap[i].altOverride);
                readFilePosixCancellablePred(def2, 4u * 1024u * 1024u, shouldCancel, out[i]);
            }
        }
    }
}

void collectPlaylist(const std::string& themeBgmPath, std::vector<std::string>& out,
                     const std::atomic<bool>* cancel = nullptr) {
    out.clear();
    if (!themeBgmPath.empty()) {
        out.push_back(themeBgmPath);
    }
    scanMusicDir(Config::kMusicDir, out, cancel);
    scanMusicDir("sdmc:/switch/SwitchU/music", out, cancel);
    scanMusicDir("sdmc:/config/SwitchU/music", out, cancel);
}

std::string normalizeConsoleSlugToken(std::string_view raw) {
    std::string s;
    s.reserve(raw.size());
    for (char ch : raw) {
        const unsigned char u = static_cast<unsigned char>(ch);
        if (u >= 'A' && u <= 'Z') s.push_back(static_cast<char>(u - 'A' + 'a'));
        else if ((u >= 'a' && u <= 'z') || (u >= '0' && u <= '9')) s.push_back(static_cast<char>(u));
    }
    if (s == "switch" || s == "ns" || s == "nintendoswitch" || s == "nx") return "switch";
    if (s == "hb" || s == "homebrew" || s == "nro")                        return "hb";
    if (s == "nes" || s == "fc" || s == "famicom")                         return "nes";
    if (s == "snes" || s == "sfc" || s == "supernintendo")                 return "snes";
    if (s == "n64" || s == "nintendo64")                                   return "n64";
    if (s == "gc" || s == "gcn" || s == "gamecube" || s == "ngc")          return "gc";
    if (s == "wii" || s == "nintendowii")                                  return "wii";
    if (s == "gb" || s == "gameboy")                                       return "gb";
    if (s == "gbc" || s == "gameboycolor")                                 return "gbc";
    if (s == "gba" || s == "gameboyadvance")                               return "gba";
    if (s == "nds" || s == "ds" || s == "dsi" || s == "nintendods")        return "nds";
    if (s == "3ds" || s == "n3ds" || s == "nintendo3ds")                   return "3ds";
    if (s == "psx" || s == "ps1" || s == "playstation")                    return "psx";
    if (s == "ps2" || s == "playstation2")                                 return "ps2";
    if (s == "psp" || s == "playstationportable")                          return "psp";
    if (s == "dc" || s == "dreamcast" || s == "segadreamcast")             return "dreamcast";
    if (s == "gen" || s == "genesis" || s == "md" || s == "megadrive")     return "genesis";
    if (s == "sat" || s == "saturn" || s == "segasaturn")                  return "saturn";
    return s;
}

bool isMainConsoleSlug(const std::string& slug) {
    return slug == "switch" || slug == "hb" ||
           slug == "nes" || slug == "snes" || slug == "n64" || slug == "gc" || slug == "wii" ||
           slug == "gb" || slug == "gbc" || slug == "gba" || slug == "nds" || slug == "3ds" ||
           slug == "psx" || slug == "ps2" || slug == "psp" ||
           slug == "dreamcast" || slug == "genesis" || slug == "saturn";
}

int audioExtPriority(const fs::path& p) {
    std::string ext = p.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (ext == ".ogg")  return 4;
    if (ext == ".wav")  return 3;
    if (ext == ".mp3")  return 2;
    if (ext == ".flac") return 1;
    if (ext == ".opus") return 1;
    return 0;
}

void scanConsoleDirMap(const std::string& dir,
                       std::unordered_map<std::string, std::string>& out,
                       bool onlyIfAbsent,
                       const std::atomic<bool>* cancel = nullptr) {
    if (cancel && cancel->load(std::memory_order_relaxed)) return;
    std::error_code ec;
    if (!fs::is_directory(dir, ec) || ec) return;
    auto it = fs::directory_iterator(dir, fs::directory_options::skip_permission_denied, ec);
    const auto end = fs::directory_iterator();
    while (!ec && it != end) {
        if (cancel && cancel->load(std::memory_order_relaxed)) return;
        std::error_code fec;
        if (it->is_regular_file(fec) && !fec) {
            const fs::path p = it->path();
            const std::string fn = p.filename().string();
            if (!fn.empty() && fn[0] != '.' && isAudioFile(p)) {
                const std::string slug = normalizeConsoleSlugToken(p.stem().string());
                if (!slug.empty()) {
                    auto cur = out.find(slug);
                    if (cur == out.end()) {
                        out[slug] = p.string();
                    } else if (!onlyIfAbsent && audioExtPriority(p) > audioExtPriority(cur->second)) {
                        cur->second = p.string();
                    }
                }
            }
        }
        ec.clear();
        it.increment(ec);
    }
}
} // namespace

std::string AudioService::canonicalMainConsoleSlug(const std::string& folderId) {
    if (folderId == "switch") return "switch";
    if (folderId == "hb")     return "hb";
    if (folderId.rfind("tico:", 0) == 0) {
        const std::string slug = normalizeConsoleSlugToken(folderId.substr(5));
        if (isMainConsoleSlug(slug)) return slug;
    }
    return {};
}

std::string AudioService::resolveConsoleSlugForFolder(const std::string& folderId) const {
    const std::string mainSlug = canonicalMainConsoleSlug(folderId);
    if (!mainSlug.empty()) return mainSlug;
    if (folderId.rfind("tico:", 0) == 0) {
        const std::string slug = normalizeConsoleSlugToken(folderId.substr(5));
        if (!slug.empty() &&
            (m_consoleAudio.hoverMap.count(slug) ||
             m_consoleAudio.enterMap.count(slug) ||
             m_consoleAudio.bgmMap.count(slug))) {
            return slug;
        }
    }
    return {};
}

void AudioService::startAsync() {
    if (m_ready || m_openStarted) return;
    m_openStarted = true;
    m_openDone.store(false);
    m_openCancel.store(false);
    m_openDeviceOk = false;

    std::string sfxDir = m_pendingSfxDir;
    std::string bgmPath = m_pendingBgmPath;
    int sfxPack = m_sfxPack;
    m_themeDirtyWhileOpening = false;
    m_previewPendingWhileOpening = false;

    m_openThread = std::thread([this, sfxDir, bgmPath, sfxPack]() {
        moveToWorkerCores();
        if (m_openCancel.load()) {
            m_openDone.store(true);
            return;
        }
        const bool ok = openSdlMixerDevice();
        std::array<std::vector<uint8_t>, static_cast<int>(SoundId::Count)> sfxBytes;
        std::vector<std::string> playlist;
        ConsoleAudioIndex consoleIdx;
        if (ok && !m_openCancel.load()) {
            readSfxBytesList(sfxDir, sfxPack, [this]() { return m_openCancel.load(); }, sfxBytes);
            if (!m_openCancel.load()) {
                collectPlaylist(bgmPath, playlist, &m_openCancel);
                const std::string cSfxBase = std::string(Config::kSoundsDir) + "/consoles";
                scanConsoleDirMap(cSfxBase + "/hover", consoleIdx.hoverMap, false, &m_openCancel);
                scanConsoleDirMap(cSfxBase + "/enter", consoleIdx.enterMap, false, &m_openCancel);
                scanConsoleDirMap(cSfxBase,            consoleIdx.enterMap, true,  &m_openCancel);
                scanConsoleDirMap(std::string(Config::kMusicDir) + "/consoles", consoleIdx.bgmMap, false, &m_openCancel);
            }
        }
        {
            std::lock_guard<std::mutex> lk(m_openMutex);
            m_openDeviceOk = ok;
            m_preloadedSfx = std::move(sfxBytes);
            m_preloadedPlaylist = std::move(playlist);
            m_preloadedConsoleAudio = std::move(consoleIdx);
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
    ConsoleAudioIndex consoleIdx;
    {
        std::lock_guard<std::mutex> lk(m_openMutex);
        ok = m_openDeviceOk;
        sfxBytes = std::move(m_preloadedSfx);
        playlist = std::move(m_preloadedPlaylist);
        consoleIdx = std::move(m_preloadedConsoleAudio);
    }

    if (!ok) {
        m_openStarted = false;
        return false;
    }

    Mix_AllocateChannels(12);
    Mix_ReserveChannels(1); // Channel 0 (kConsoleSfxChannel) dedicated to console folder chimes
    m_consoleAudio = std::move(consoleIdx);
    int freq = 48000, chans = 2;
    Uint16 fmt = 0;
    Mix_QuerySpec(&freq, &fmt, &chans);
    if (freq > 0) m_outputSampleRate.store(freq, std::memory_order_relaxed);
    m_cbPos = 0;
    m_fftSeq.store(0, std::memory_order_relaxed);
    m_lastAudioActiveMs.store(0, std::memory_order_relaxed);
    if (fmt == AUDIO_S16SYS && chans == 2) {
        switube::native::pcm::setOutputRate(freq);
        Mix_SetPostMix([](void* ud, Uint8* stream, int len) {
            auto* self = static_cast<AudioService*>(ud);
            if (!self || self->m_sleeping.load(std::memory_order_relaxed) || len <= 0) return;
            auto* pcm = reinterpret_cast<std::int16_t*>(stream);
            const std::size_t frames = static_cast<std::size_t>(len) / (sizeof(std::int16_t) * 2);
            switube::native::pcm::mix(pcm, frames);
            self->tapPostMixPcm(pcm, frames);
        }, this);
    }

    m_ready = true;
    m_ambientIsNight = isNightHourNow();
    m_ambientManualOverride = false;
    m_lastAmbientTimeCheckMs = audioNowMs();

    // Always install preloaded SFX immediately so UI has instant sound on Frame 0
    applyLoadedSfxChunks(sfxBytes);

    m_consecutiveBgmFailures = 0;
    m_playlistFailedAll = false;
    m_retryAfterMs = 0;

    bool startedScan = false;
    if (m_themeDirtyWhileOpening) {
        const bool preview = m_previewPendingWhileOpening;
        m_themeDirtyWhileOpening = false;
        m_previewPendingWhileOpening = false;
        m_loadedSfxPack = -1;
        requestSfxReloadAsync(m_pendingSfxDir, m_sfxPack, preview);
        m_playlist = std::move(playlist);
        m_trackIdx = 0;
        requestPlaylistScanAsync(m_pendingBgmPath);
        startedScan = true;
    } else {
        m_loadedSfxDir = m_pendingSfxDir;
        m_loadedSfxPack = m_sfxPack;
        m_playlist = std::move(playlist);
        m_trackIdx = 0;
    }

    Mix_Volume(-1, static_cast<int>(m_sfxVol * MIX_MAX_VOLUME));
    Mix_VolumeMusic(static_cast<int>(m_bgmVol * MIX_MAX_VOLUME));
    switube::native::pcm::setVolume(m_mediaVol.load(std::memory_order_relaxed));

    if (m_sleeping.load()) {
        Mix_Pause(-1);
        SDL_PauseAudio(1);
    } else {
        bool scanPending = startedScan;
        if (!scanPending) {
            std::lock_guard<std::mutex> lk(m_bgmLoadMutex);
            scanPending = m_bgmScanPending;
        }
        if (!scanPending) {
            playCurrentTrack(true);
        }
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

void AudioService::requestStop() {
    m_openCancel.store(true);
    // Lock each CV's mutex around stop/cancel flag mutations to prevent lost wakeups (C-05).
    {
        std::lock_guard<std::mutex> lk(m_sfxMutex);
        m_sfxStop.store(true);
        m_sfxGen.fetch_add(1, std::memory_order_acq_rel);
        m_consoleGen.fetch_add(1, std::memory_order_acq_rel);
    }
    m_sfxCv.notify_all();
    {
        std::lock_guard<std::mutex> lk(m_bgmLoadMutex);
        m_bgmWorkerStop.store(true);
        m_bgmLoadCancel.store(true);
        m_bgmGen.fetch_add(1, std::memory_order_acq_rel);
    }
    m_bgmLoadCv.notify_all();
}

void AudioService::shutdown() {
    requestStop();
    if (m_openThread.joinable()) m_openThread.join();

    if (m_sfxWorker.joinable()) m_sfxWorker.join();
    {
        std::lock_guard<std::mutex> lk(m_sfxMutex);
        m_sfxJobPending = false;
        m_sfxReadyPending = false;
        m_sfxReadyPreview = false;
        for (auto& v : m_sfxPendingBytes) { v.clear(); v.shrink_to_fit(); }
        m_consoleJobPending = false;
        m_consoleReadyPending = false;
        m_consolePending.store(false, std::memory_order_release);
        m_consoleReadyBytes.clear();
        m_consoleReadyBytes.shrink_to_fit();
        m_sfxStop.store(false);
    }

    if (m_bgmLoader.joinable()) m_bgmLoader.join();
    {
        std::lock_guard<std::mutex> lk(m_bgmLoadMutex);
        m_bgmJobPending = false;
        m_bgmScanPending = false;
        m_bgmScanReady = false;
        m_bgmScannedPlaylist.clear();
        m_bgmScannedConsoleAudio = {};
        m_bgmReadyPending = false;
        m_bgmPendingBytes.clear();
        m_bgmPendingBytes.shrink_to_fit();
        m_bgmPendingPath.clear();
        m_bgmLoading.store(false);
        m_bgmLoadCancel.store(false);
        m_bgmWorkerStop.store(false);
    }

    if (!m_ready) {
        // Handle edge case where async thread opened SDL audio right before shutdown()
        bool openedByWorker = false;
        {
            std::lock_guard<std::mutex> lk(m_openMutex);
            openedByWorker = m_openDeviceOk;
            m_openDeviceOk = false;
            for (auto& v : m_preloadedSfx) { v.clear(); v.shrink_to_fit(); }
            m_preloadedPlaylist.clear();
            m_preloadedConsoleAudio = {};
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

    Mix_SetPostMix(nullptr, nullptr);
    switube::native::pcm::setOutputRate(0);
    Mix_HaltMusic();
    Mix_HaltChannel(-1);
    freeConsoleSfxCache();
    m_consoleAudio = {};
    m_activeConsoleBgmPath.clear();
    m_activeConsoleBgmSlug.clear();
    m_setupMusicActive = false;
    for (auto*& c : m_sfx) {
        if (c) { Mix_FreeChunk(c); c = nullptr; }
    }
    if (m_bgm) { Mix_FreeMusic(m_bgm); m_bgm = nullptr; }
    m_bgmBuf.clear();
    m_bgmBuf.shrink_to_fit();
    Mix_CloseAudio();
    Mix_Quit();
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
    m_ready = false;
    m_openStarted = false;
    m_openDone.store(false);
    m_openDeviceOk = false;
    m_loadedSfxDir.clear();
    m_loadedSfxPack = -1;
    m_loadedTrackPath.clear();
    m_consecutiveBgmFailures = 0;
    m_playlistFailedAll = false;
    m_retryAfterMs = 0;
    m_lastAudioActiveMs.store(0, std::memory_order_relaxed);
    m_fftSeq.store(0, std::memory_order_relaxed);
    m_fftReadSeq = 0;
    m_targetBands.fill(0.0f);
    m_smoothedBands.fill(0.0f);
}

void AudioService::applyLoadedSfxChunks(
    std::array<std::vector<uint8_t>, static_cast<int>(SoundId::Count)>& sfxBytes) {
    if (!m_ready) return;
    // Halt all mixer channels BEFORE freeing any Mix_Chunk to avoid audio-thread UAF!
    Mix_HaltChannel(-1);
    for (int i = 0; i < static_cast<int>(SoundId::Count); ++i) {
        if (m_sfx[i]) { Mix_FreeChunk(m_sfx[i]); m_sfx[i] = nullptr; }
        if (!sfxBytes[i].empty()) {
            SDL_RWops* rw = SDL_RWFromConstMem(sfxBytes[i].data(), static_cast<int>(sfxBytes[i].size()));
            if (rw) m_sfx[i] = Mix_LoadWAV_RW(rw, 1);
        }
    }
    Mix_Volume(-1, static_cast<int>(m_sfxVol * MIX_MAX_VOLUME));
}

void AudioService::freeConsoleSfxCache() {
    if (m_ready) {
        Mix_HaltChannel(kConsoleSfxChannel);
    }
    for (auto& entry : m_consoleSfxCache) {
        if (entry.chunk) {
            Mix_FreeChunk(entry.chunk);
            entry.chunk = nullptr;
        }
    }
    m_consoleSfxCache.clear();
}

void AudioService::playConsoleChunkOnChannel(Mix_Chunk* chunk) {
    if (!m_ready || !m_sfxEnabled || m_sleeping.load() || !chunk) return;
    Mix_HaltChannel(kConsoleSfxChannel);
    Mix_VolumeChunk(chunk, static_cast<int>(m_sfxVol * MIX_MAX_VOLUME));
    const int ch = Mix_PlayChannel(kConsoleSfxChannel, chunk, 0);
    if (ch >= 0) {
        Mix_SetPanning(ch, 255, 255);
    }
}

void AudioService::ensureSfxWorkerStartedLocked() {
    if (!m_sfxWorker.joinable()) {
        m_sfxStop.store(false);
        m_sfxWorker = std::thread([this]() {
            while (!m_sfxStop.load()) {
                try {
                    sfxWorkerLoop();
                    break;
                } catch (...) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                }
            }
        });
    }
}

void AudioService::sfxWorkerLoop() {
    moveToWorkerCores();
    while (!m_sfxStop.load()) {
        bool doPack = false;
        std::string dir;
        int pack = 1;
        bool preview = false;
        uint64_t gen = 0;

        bool doConsole = false;
        std::string cSlug;
        std::string cKey;
        std::string cSdPath;
        bool cIsEnter = false;
        uint64_t cGen = 0;

        {
            std::unique_lock<std::mutex> lk(m_sfxMutex);
            m_sfxCv.wait(lk, [this]() {
                return m_sfxStop.load() || m_sfxJobPending || m_consoleJobPending;
            });
            if (m_sfxStop.load()) break;

            if (m_sfxJobPending) {
                doPack = true;
                m_sfxJobPending = false;
                dir = m_sfxJobDir;
                pack = m_sfxJobPack;
                preview = m_sfxJobPreview;
                gen = m_sfxJobGen;
            } else if (m_consoleJobPending) {
                doConsole = true;
                m_consoleJobPending = false;
                cSlug = m_consoleJobSlug;
                cKey = m_consoleJobKey;
                cSdPath = m_consoleJobSdPath;
                cIsEnter = m_consoleJobIsEnter;
                cGen = m_consoleJobGen;
            }
        }

        if (doPack) {
            std::array<std::vector<uint8_t>, static_cast<int>(SoundId::Count)> sfxBytes;
            readSfxBytesList(dir, pack, [this, gen]() {
                return m_sfxStop.load() || m_sfxGen.load(std::memory_order_relaxed) != gen;
            }, sfxBytes);

            if (!m_sfxStop.load() && m_sfxGen.load(std::memory_order_relaxed) == gen) {
                std::lock_guard<std::mutex> lk(m_sfxMutex);
                if (m_sfxGen.load(std::memory_order_relaxed) == gen) {
                    m_sfxPendingBytes = std::move(sfxBytes);
                    m_sfxReadyPack = pack;
                    m_sfxReadyDir = std::move(dir);
                    m_sfxReadyPreview = preview;
                    m_sfxReadyPending = true;
                }
            }
        }

        if (doConsole) {
            auto cancelled = [this, cGen]() {
                return m_sfxStop.load() || m_consoleGen.load(std::memory_order_relaxed) != cGen;
            };
            std::vector<uint8_t> bytes;
            if (!cSdPath.empty() && !cancelled()) {
                readFilePosixCancellablePred(cSdPath, 4u * 1024u * 1024u, cancelled, bytes);
            }
            if (bytes.empty() && !cancelled()) {
                bytes = synthesizeConsoleChimeWav(cSlug, cIsEnter, 48000);
            }
            if (!bytes.empty() && !cancelled()) {
                std::lock_guard<std::mutex> lk(m_sfxMutex);
                if (m_consoleGen.load(std::memory_order_relaxed) == cGen) {
                    m_consoleReadyKey = std::move(cKey);
                    m_consoleReadyGen = cGen;
                    m_consoleReadyBytes = std::move(bytes);
                    m_consoleReadyPending = true;
                }
            } else {
                std::lock_guard<std::mutex> lk(m_sfxMutex);
                if (!m_consoleJobPending && !m_consoleReadyPending) {
                    m_consolePending.store(false, std::memory_order_release);
                }
            }
        }
    }
}

void AudioService::requestSfxReloadAsync(const std::string& overrideDir, int pack, bool playPreview) {
    if (!m_ready) return;
    const uint64_t gen = m_sfxGen.fetch_add(1, std::memory_order_acq_rel) + 1u;
    {
        std::lock_guard<std::mutex> lk(m_sfxMutex);
        m_sfxJobDir = overrideDir;
        m_sfxJobPack = pack;
        m_sfxJobPreview = playPreview;
        m_sfxJobGen = gen;
        m_sfxJobPending = true;
        m_sfxReadyPending = false;
        ensureSfxWorkerStartedLocked();
    }
    m_sfxCv.notify_one();
}

void AudioService::ensureBgmWorkerStartedLocked() {
    if (!m_bgmLoader.joinable()) {
        m_bgmWorkerStop.store(false);
        m_bgmLoader = std::thread([this]() {
            while (!m_bgmWorkerStop.load()) {
                try {
                    bgmWorkerLoop();
                    break;
                } catch (...) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                }
            }
        });
    }
}

void AudioService::bgmWorkerLoop() {
    moveToWorkerCores();
    while (true) {
        bool doScan = false;
        std::string scanThemePath;
        uint64_t scanGen = 0;
        bool doLoad = false;
        std::string loadPath;
        bool loadFadeIn = true;
        uint64_t loadGen = 0;

        {
            std::unique_lock<std::mutex> lk(m_bgmLoadMutex);
            m_bgmLoadCv.wait(lk, [this]() {
                return m_bgmWorkerStop.load() || m_bgmScanPending || m_bgmJobPending;
            });
            if (m_bgmWorkerStop.load()) break;

            if (m_bgmScanPending) {
                doScan = true;
                m_bgmScanPending = false;
                scanThemePath = m_bgmScanThemePath;
                scanGen = m_bgmScanGen;
            } else if (m_bgmJobPending) {
                doLoad = true;
                m_bgmJobPending = false;
                loadPath = m_bgmJobPath;
                loadFadeIn = m_bgmJobFadeIn;
                loadGen = m_bgmJobGen;
                if (m_bgmGen.load(std::memory_order_acquire) == loadGen) {
                    m_bgmLoadCancel.store(false, std::memory_order_release);
                    m_bgmLoading.store(true, std::memory_order_release);
                } else {
                    doLoad = false;
                }
            }
        }

        if (doScan) {
            std::vector<std::string> scanned;
            collectPlaylist(scanThemePath, scanned, &m_bgmWorkerStop);
            ConsoleAudioIndex consoleIdx;
            if (!m_bgmWorkerStop.load()) {
                const std::string cSfxBase = std::string(Config::kSoundsDir) + "/consoles";
                scanConsoleDirMap(cSfxBase + "/hover", consoleIdx.hoverMap, false, &m_bgmWorkerStop);
                scanConsoleDirMap(cSfxBase + "/enter", consoleIdx.enterMap, false, &m_bgmWorkerStop);
                scanConsoleDirMap(cSfxBase,            consoleIdx.enterMap, true,  &m_bgmWorkerStop);
                scanConsoleDirMap(std::string(Config::kMusicDir) + "/consoles", consoleIdx.bgmMap, false, &m_bgmWorkerStop);
            }
            if (!m_bgmWorkerStop.load()) {
                std::lock_guard<std::mutex> lk(m_bgmLoadMutex);
                if (m_bgmScanGen == scanGen && !m_bgmWorkerStop.load()) {
                    m_bgmScannedPlaylist = std::move(scanned);
                    m_bgmScannedConsoleAudio = std::move(consoleIdx);
                    m_bgmScanReady = true;
                }
            }
        }

        if (doLoad) {
            constexpr size_t kMaxRamTrackBytes = 12u * 1024u * 1024u;
            std::vector<uint8_t> bytes;
            if (loadPath == kAmbientDayKey) {
                if (!m_bgmLoadCancel.load(std::memory_order_relaxed)) {
                    bytes = synthesizeCozyAmbientBgmWav(false, 24000, m_bgmLoadCancel);
                }
            } else if (loadPath == kAmbientNightKey) {
                if (!m_bgmLoadCancel.load(std::memory_order_relaxed)) {
                    bytes = synthesizeCozyAmbientBgmWav(true, 24000, m_bgmLoadCancel);
                }
            } else if (loadPath == kSetupThemeKey) {
                if (!m_bgmLoadCancel.load(std::memory_order_relaxed)) {
                    bytes = synthesizeSetupBgmWav(24000, m_bgmLoadCancel);
                }
            } else {
                readFilePosixCancellable(loadPath, kMaxRamTrackBytes, m_bgmLoadCancel, bytes);
            }
            {
                std::lock_guard<std::mutex> lk(m_bgmLoadMutex);
                if (!m_bgmWorkerStop.load() && !m_bgmLoadCancel.load(std::memory_order_acquire) &&
                    m_bgmGen.load(std::memory_order_acquire) == loadGen) {
                    m_bgmPendingPath = std::move(loadPath);
                    m_bgmPendingFadeIn = loadFadeIn;
                    m_bgmPendingBytes = std::move(bytes);
                    m_bgmReadyPending = true;
                }
                if (!m_bgmJobPending) {
                    m_bgmLoading.store(false, std::memory_order_release);
                }
            }
        }
    }
    m_bgmLoading.store(false, std::memory_order_release);
}

void AudioService::requestPlaylistScanAsync(const std::string& themeBgmPath) {
    if (!m_ready) return;
    {
        std::lock_guard<std::mutex> lk(m_bgmLoadMutex);
        ++m_bgmScanGen;
        m_bgmScanThemePath = themeBgmPath;
        m_bgmScanPending = true;
        m_bgmScanReady = false;
        ensureBgmWorkerStartedLocked();
    }
    m_bgmLoadCv.notify_one();
}

bool AudioService::shouldUseAmbientBgm() const {
    if (m_ambientBgmMode == 2) return true;
    if (m_ambientBgmMode == 1) return m_playlist.empty();
    return false;
}

void AudioService::playCurrentTrack(bool fadeIn) {
    if (!m_ready) return;
    const bool useSetup = m_setupMusicActive;
    const bool hasConsoleBgm = !useSetup && !m_activeConsoleBgmPath.empty();
    if (!useSetup && !hasConsoleBgm && m_playlistFailedAll) return;
    const bool useAmbient = !useSetup && !hasConsoleBgm && shouldUseAmbientBgm();
    if (!useSetup && !hasConsoleBgm && !useAmbient && m_playlist.empty()) return;
    const bool canStart = m_bgmEnabled && !m_externalMusic && !m_sleeping.load();
    if (!canStart) return; // Never burn SD I/O or RAM when BGM is disabled or paused!

    std::string path;
    if (useSetup) {
        path = kSetupThemeKey;
    } else if (hasConsoleBgm) {
        path = m_activeConsoleBgmPath;
    } else if (useAmbient) {
        if (!m_ambientManualOverride) {
            m_ambientIsNight = isNightHourNow();
        }
        path = m_ambientIsNight ? kAmbientNightKey : kAmbientDayKey;
    } else {
        m_trackIdx = ((m_trackIdx % static_cast<int>(m_playlist.size())) +
                      static_cast<int>(m_playlist.size())) % static_cast<int>(m_playlist.size());
        path = m_playlist[m_trackIdx];
    }

    if (path == m_loadedTrackPath && m_bgm) {
        if (!Mix_PlayingMusic()) {
            Mix_VolumeMusic(static_cast<int>(m_bgmVol * MIX_MAX_VOLUME));
            const int loops = (useSetup || hasConsoleBgm || useAmbient || m_playlist.size() == 1) ? -1 : 1;
            Mix_FadeInMusic(m_bgm, loops, fadeIn ? 600 : 150);
        }
        return;
    }

    // Queue onto persistent CV-driven BGM worker — zero UI-thread join! (H-03, M-15)
    {
        std::lock_guard<std::mutex> lk(m_bgmLoadMutex);
        if (m_bgmLoading.load(std::memory_order_acquire) &&
            (m_bgmJobPending ? m_bgmJobPath : m_bgmPendingPath) == path &&
            !m_bgmLoadCancel.load(std::memory_order_acquire)) {
            return;
        }
        const uint64_t gen = m_bgmGen.fetch_add(1, std::memory_order_acq_rel) + 1u;
        m_bgmLoadCancel.store(true, std::memory_order_release);
        m_bgmReadyPending = false;
        m_bgmPendingBytes.clear();
        m_bgmPendingPath = path;
        m_bgmJobPath = path;
        m_bgmJobFadeIn = fadeIn;
        m_bgmJobGen = gen;
        m_bgmJobPending = true;
        m_bgmLoading.store(true, std::memory_order_release);
        ensureBgmWorkerStartedLocked();
    }
    m_bgmLoadCv.notify_one();
}

void AudioService::reloadThemeAudio(const std::string& sfxDir, const std::string& bgmPath) {
    m_pendingSfxDir = sfxDir;
    m_pendingBgmPath = bgmPath;
    m_consecutiveBgmFailures = 0;
    m_playlistFailedAll = false;
    m_retryAfterMs = 0;
    if (!m_ready) {
        if (m_openStarted) m_themeDirtyWhileOpening = true;
        return;
    }
    if (sfxDir != m_loadedSfxDir || m_sfxPack != m_loadedSfxPack) {
        requestSfxReloadAsync(sfxDir, m_sfxPack, false);
    }
    // Scan music directories asynchronously on the BGM worker (M-15).
    requestPlaylistScanAsync(bgmPath);
}

void AudioService::setSfxPack(int pack) {
    const int clamped = std::clamp(pack, 0, kSfxPackCustomSd);
    if (clamped == m_sfxPack) return;
    m_sfxPack = clamped;
    if (!m_ready) {
        if (m_openStarted) m_themeDirtyWhileOpening = true;
        return;
    }
    requestSfxReloadAsync(m_pendingSfxDir, m_sfxPack, false);
}

void AudioService::previewSfxPack(int pack) {
    const int clamped = std::clamp(pack, 0, kSfxPackCustomSd);
    const bool changed = (clamped != m_sfxPack) || (clamped != m_loadedSfxPack);
    m_sfxPack = clamped;
    if (!m_ready) {
        if (m_openStarted) {
            m_themeDirtyWhileOpening = true;
            m_previewPendingWhileOpening = true;
        }
        return;
    }
    if (changed) {
        requestSfxReloadAsync(m_pendingSfxDir, m_sfxPack, true);
    } else {
        play(SoundId::Select);
    }
}

void AudioService::setAmbientBgmMode(int mode) {
    const int clamped = std::clamp(mode, 0, 2);
    if (clamped == m_ambientBgmMode) return;
    m_ambientBgmMode = clamped;
    m_ambientManualOverride = false;
    m_ambientIsNight = isNightHourNow();
    m_consecutiveBgmFailures = 0;
    m_playlistFailedAll = false;
    m_retryAfterMs = 0;
    if (!m_ready || m_setupMusicActive || !m_activeConsoleBgmPath.empty()) return;

    if (shouldUseAmbientBgm()) {
        if (!isAmbientKey(m_loadedTrackPath) || !Mix_PlayingMusic()) {
            playCurrentTrack(true);
        }
    } else {
        // Cancel any pending ambient synthesis job so it can't start after user turned ambient Off
        {
            std::lock_guard<std::mutex> lk(m_bgmLoadMutex);
            if (isAmbientKey(m_bgmPendingPath) || isAmbientKey(m_bgmJobPath)) {
                m_bgmGen.fetch_add(1, std::memory_order_acq_rel);
                m_bgmLoadCancel.store(true, std::memory_order_release);
                m_bgmJobPending = false;
                m_bgmReadyPending = false;
            }
        }
        if (isAmbientKey(m_loadedTrackPath)) {
            m_loadedTrackPath.clear();
            if (!m_playlist.empty() && m_bgmEnabled && !m_externalMusic && !m_sleeping.load()) {
                playCurrentTrack(true);
            } else if (Mix_PlayingMusic()) {
                Mix_FadeOutMusic(250);
            }
        }
    }
}

void AudioService::update() {
    if (!m_ready) {
        if (m_openStarted && m_openDone.load()) {
            finishOpenOnMainThread();
        }
        return;
    }

    // 1. Pick up completed async SFX pack synthesis/load on UI thread (zero blocking!)
    bool sfxReady = false;
    bool sfxPreview = false;
    int sfxPackLoaded = m_sfxPack;
    std::string sfxDirLoaded;
    std::array<std::vector<uint8_t>, static_cast<int>(SoundId::Count)> sfxBytes;
    {
        std::lock_guard<std::mutex> lk(m_sfxMutex);
        if (m_sfxReadyPending) {
            sfxReady = true;
            m_sfxReadyPending = false;
            sfxPreview = m_sfxReadyPreview;
            m_sfxReadyPreview = false;
            sfxPackLoaded = m_sfxReadyPack;
            sfxDirLoaded = m_sfxReadyDir;
            sfxBytes = std::move(m_sfxPendingBytes);
        }
    }
    if (sfxReady) {
        applyLoadedSfxChunks(sfxBytes);
        m_loadedSfxPack = sfxPackLoaded;
        m_loadedSfxDir = std::move(sfxDirLoaded);
        if (sfxPreview) {
            play(SoundId::Select);
        }
    }

    // 1a. Pick up completed async console folder chime on UI thread (zero blocking!)
    bool consoleReady = false;
    std::string consoleKey;
    uint64_t consoleGen = 0;
    std::vector<uint8_t> consoleBytes;
    {
        std::lock_guard<std::mutex> lk(m_sfxMutex);
        if (m_consoleReadyPending) {
            consoleReady = true;
            m_consoleReadyPending = false;
            if (!m_consoleJobPending) {
                m_consolePending.store(false, std::memory_order_release);
            }
            consoleKey = std::move(m_consoleReadyKey);
            consoleGen = m_consoleReadyGen;
            consoleBytes = std::move(m_consoleReadyBytes);
        }
    }
    if (consoleReady && !consoleBytes.empty()) {
        SDL_RWops* rw = SDL_RWFromConstMem(consoleBytes.data(), static_cast<int>(consoleBytes.size()));
        Mix_Chunk* chunk = rw ? Mix_LoadWAV_RW(rw, 1) : nullptr;
        if (chunk) {
            // Insert into bounded 6-slot LRU cache (halt console channel BEFORE evicting!)
            for (auto it = m_consoleSfxCache.begin(); it != m_consoleSfxCache.end(); ++it) {
                if (it->key == consoleKey) {
                    Mix_HaltChannel(kConsoleSfxChannel);
                    if (it->chunk) Mix_FreeChunk(it->chunk);
                    m_consoleSfxCache.erase(it);
                    break;
                }
            }
            while (m_consoleSfxCache.size() >= kConsoleSfxCacheMax) {
                Mix_HaltChannel(kConsoleSfxChannel);
                if (m_consoleSfxCache.front().chunk) Mix_FreeChunk(m_consoleSfxCache.front().chunk);
                m_consoleSfxCache.pop_front();
            }
            m_consoleSfxCache.push_back({consoleKey, chunk});
            if (consoleGen == m_consoleGen.load(std::memory_order_acquire) &&
                m_sfxEnabled && !m_sleeping.load()) {
                playConsoleChunkOnChannel(chunk);
            }
        }
    }

    // 1b. Pick up completed async music & console-audio directory scan (M-15).
    bool scanReady = false;
    std::vector<std::string> scannedPlaylist;
    ConsoleAudioIndex scannedConsoleAudio;
    {
        std::lock_guard<std::mutex> lk(m_bgmLoadMutex);
        if (m_bgmScanReady) {
            scanReady = true;
            m_bgmScanReady = false;
            scannedPlaylist = std::move(m_bgmScannedPlaylist);
            scannedConsoleAudio = std::move(m_bgmScannedConsoleAudio);
        }
    }
    if (scanReady) {
        m_playlist = std::move(scannedPlaylist);
        m_consoleAudio = std::move(scannedConsoleAudio);
        freeConsoleSfxCache(); // Pick up any updated custom SD console sounds cleanly
        if (!m_activeConsoleBgmSlug.empty()) {
            auto it = m_consoleAudio.bgmMap.find(m_activeConsoleBgmSlug);
            m_activeConsoleBgmPath = (it != m_consoleAudio.bgmMap.end()) ? it->second : std::string{};
        }
        m_trackIdx = 0;
        m_consecutiveBgmFailures = 0;
        m_playlistFailedAll = false;
        m_retryAfterMs = 0;
        if (!m_setupMusicActive && m_activeConsoleBgmPath.empty() && !shouldUseAmbientBgm() && m_playlist.empty()) {
            if (Mix_PlayingMusic()) Mix_FadeOutMusic(250);
            m_loadedTrackPath.clear();
        } else {
            playCurrentTrack(true);
        }
    }

    // 2. Pick up completed background BGM file read / Cozy Ambient synthesis on UI thread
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
        const bool isSetupBgm = (path == kSetupThemeKey);
        const bool isConsoleBgm = (!m_setupMusicActive && !m_activeConsoleBgmPath.empty() && path == m_activeConsoleBgmPath);
        const bool isAmb = isAmbientKey(path);
        // Discard stale background load if setup mode, folder BGM, ambient mode, or playlist changed while worker was busy
        if (isSetupBgm) {
            if (!m_setupMusicActive) return;
        } else if (!isConsoleBgm) {
            if (m_setupMusicActive || !m_activeConsoleBgmPath.empty() || isAmb != shouldUseAmbientBgm()) {
                return;
            }
            if (!isAmb) {
                if (m_playlist.empty()) return;
                const int curIdx = ((m_trackIdx % static_cast<int>(m_playlist.size())) +
                                    static_cast<int>(m_playlist.size())) % static_cast<int>(m_playlist.size());
                if (path != m_playlist[curIdx]) return;
            }
        }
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
        // Never fall back to synchronous UI-thread Mix_LoadMUS(path) (SD I/O on audout thread, M-15).
        if (!m_bgm) {
            m_loadedTrackPath.clear();
            if (isSetupBgm) {
                m_setupMusicActive = false;
            } else if (isConsoleBgm) {
                // Corrupt/unsupported custom console BGM: fall back cleanly to normal HOME BGM!
                m_activeConsoleBgmPath.clear();
                playCurrentTrack(true);
            } else {
                ++m_consecutiveBgmFailures;
                if (isAmb || m_playlist.empty() ||
                    m_consecutiveBgmFailures >= static_cast<int>(m_playlist.size())) {
                    // Stop retrying after 1 full failed pass (no infinite 2 s retry loop, M-15).
                    m_playlistFailedAll = true;
                    m_retryAfterMs = 0;
                } else {
                    m_trackIdx = (m_trackIdx + 1) % static_cast<int>(m_playlist.size());
                    m_retryAfterMs = audioNowMs() + 150ULL;
                }
            }
        } else {
            m_consecutiveBgmFailures = 0;
            m_playlistFailedAll = false;
            m_retryAfterMs = 0;
            if (m_bgmEnabled && !m_externalMusic && !m_sleeping.load()) {
                Mix_VolumeMusic(static_cast<int>(m_bgmVol * MIX_MAX_VOLUME));
                const int loops = (isSetupBgm || isConsoleBgm || isAmb || m_playlist.size() == 1) ? -1 : 1;
                Mix_FadeInMusic(m_bgm, loops, fadeIn ? 650 : 200);
            }
        }
        return;
    }

    const bool useSetup = m_setupMusicActive;
    const bool hasConsoleBgm = !useSetup && !m_activeConsoleBgmPath.empty();
    const bool useAmbient = !useSetup && !hasConsoleBgm && shouldUseAmbientBgm();
    if (!m_bgmEnabled || m_externalMusic || m_sleeping.load() || m_bgmLoading.load() ||
        (!useSetup && !hasConsoleBgm && m_playlistFailedAll)) return;
    if (!useSetup && !hasConsoleBgm && !useAmbient && m_playlist.empty()) return;

    const uint64_t nowMs = audioNowMs();
    // Auto-transition Daytime <-> Nighttime Cozy Ambient voicing across 07:00 / 19:00
    if (useAmbient && !m_ambientManualOverride && (nowMs - m_lastAmbientTimeCheckMs >= 30000ULL)) {
        m_lastAmbientTimeCheckMs = nowMs;
        const bool nightNow = isNightHourNow();
        if (nightNow != m_ambientIsNight) {
            m_ambientIsNight = nightNow;
            playCurrentTrack(true);
            return;
        }
    }

    if (!Mix_PlayingMusic() && !Mix_PausedMusic()) {
        if (m_retryAfterMs != 0 && nowMs < m_retryAfterMs) return;
        if (!useSetup && !hasConsoleBgm && !useAmbient && m_playlist.size() > 1 && !m_loadedTrackPath.empty()) {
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
    m_lastAudioActiveMs.store(0, std::memory_order_relaxed);
    m_consoleGen.fetch_add(1, std::memory_order_acq_rel);
    if (!m_ready) return;
    freeConsoleSfxCache();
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
    if (!m_ready) return {};
    if (m_setupMusicActive || !m_activeConsoleBgmPath.empty()) {
        return currentTrackName();
    }
    m_consecutiveBgmFailures = 0;
    m_playlistFailedAll = false;
    m_retryAfterMs = 0;
    if (shouldUseAmbientBgm()) {
        m_ambientManualOverride = true;
        m_ambientIsNight = !m_ambientIsNight;
        m_loadedTrackPath.clear();
        playCurrentTrack(true);
        return currentTrackName();
    }
    if (m_playlist.empty()) return {};
    m_trackIdx = (m_trackIdx + 1) % static_cast<int>(m_playlist.size());
    m_loadedTrackPath.clear();
    playCurrentTrack(false);
    return currentTrackName();
}

std::string AudioService::currentTrackName() const {
    if (m_setupMusicActive) {
        return "Chrysalis Setup Theme";
    }
    if (!m_activeConsoleBgmPath.empty()) {
        return fs::path(m_activeConsoleBgmPath).stem().string();
    }
    if (shouldUseAmbientBgm()) {
        const bool night = m_loadedTrackPath.empty() ? (m_ambientManualOverride ? m_ambientIsNight : isNightHourNow())
                                                     : (m_loadedTrackPath == kAmbientNightKey);
        return night ? "Starlight Lounge (Ambient)" : "Sunny Plaza (Ambient)";
    }
    if (m_playlist.empty()) return "None";
    int idx = std::clamp(m_trackIdx, 0, static_cast<int>(m_playlist.size()) - 1);
    return fs::path(m_playlist[idx]).stem().string();
}

void AudioService::setVolumes(bool sfxOn, float sfxVol, bool bgmOn, float bgmVol) {
    const bool bgmReEnabled = (!m_bgmEnabled && bgmOn);
    m_sfxEnabled = sfxOn;
    m_sfxVol = std::clamp(sfxVol, 0.f, 1.f);
    m_bgmEnabled = bgmOn;
    m_bgmVol = std::clamp(bgmVol, 0.f, 1.f);
    if (bgmReEnabled) {
        m_consecutiveBgmFailures = 0;
        m_playlistFailedAll = false;
        m_retryAfterMs = 0;
    }

    if (!m_ready) return;
    Mix_Volume(-1, static_cast<int>(m_sfxVol * MIX_MAX_VOLUME));
    Mix_VolumeMusic(static_cast<int>(m_bgmVol * MIX_MAX_VOLUME));
    // P1 FIX: Do NOT couple YouTube Music / media volume to HOME bgmVolume!
    if (m_bgmEnabled && !m_externalMusic && !m_sleeping.load()) {
        if (Mix_PausedMusic()) Mix_ResumeMusic();
        else if (!Mix_PlayingMusic() && !m_playlistFailedAll) playCurrentTrack(true);
    } else if (!m_bgmEnabled && Mix_PlayingMusic()) {
        Mix_FadeOutMusic(250);
    }
}

void AudioService::setMediaVolume(float vol) {
    const float clamped = std::clamp(vol, 0.0f, 1.0f);
    m_mediaVol.store(clamped, std::memory_order_relaxed);
    if (m_ready) {
        switube::native::pcm::setVolume(clamped);
    }
}

void AudioService::tapPostMixPcm(const int16_t* stereoPcm, size_t frames) {
    if (!stereoPcm || frames == 0) return;

    // Strictly lock-free & allocation-free inside SDL2 audout post-mix callback!
    int peak = 0;
    constexpr float kMonoScale = 0.5f / 32768.0f;
    for (size_t i = 0; i < frames; ++i) {
        const int l = stereoPcm[i * 2];
        const int r = stereoPcm[i * 2 + 1];
        const int al = l < 0 ? -l : l;
        const int ar = r < 0 ? -r : r;
        if (al > peak) peak = al;
        if (ar > peak) peak = ar;

        m_cbAccum[m_cbPos++] = static_cast<float>(l + r) * kMonoScale;
        if (m_cbPos >= kFftSize) {
            const uint32_t seq = m_fftSeq.load(std::memory_order_relaxed);
            std::memcpy(m_fftSlots[seq & (kFftSlots - 1u)], m_cbAccum, sizeof(m_cbAccum));
            m_fftSeq.store(seq + 1u, std::memory_order_release);
            m_cbPos = 0;
        }
    }

    if (peak > 48) {
        m_lastAudioActiveMs.store(audioNowMs(), std::memory_order_relaxed);
    }
}

bool AudioService::isAudioActive() const {
    if (!m_ready || m_sleeping.load(std::memory_order_relaxed)) return false;
    const uint64_t last = m_lastAudioActiveMs.load(std::memory_order_relaxed);
    if (last == 0) return false;
    const uint64_t now = audioNowMs();
    return (now >= last) && ((now - last) <= 450ULL);
}

void AudioService::getSpectrum(float outBands[32]) const {
    if (!outBands) return;

    const uint64_t now = audioNowMs();
    float dt = 0.016f;
    if (m_lastSpecUpdateMs != 0 && now >= m_lastSpecUpdateMs) {
        dt = std::clamp(static_cast<float>(now - m_lastSpecUpdateMs) * 0.001f, 0.001f, 0.1f);
    }
    m_lastSpecUpdateMs = now;

    const bool active = isAudioActive();
    if (!active) {
        m_targetBands.fill(0.0f);
    } else {
        const uint32_t latest = m_fftSeq.load(std::memory_order_acquire);
        if (latest > 0 && latest != m_fftReadSeq &&
            (m_lastFftComputeMs == 0 || now - m_lastFftComputeMs >= 16ULL)) {
            uint32_t readSeq = m_fftReadSeq + 1u;
            if (m_fftReadSeq == 0 || (latest - readSeq) >= (kFftSlots - 1u)) {
                // Keep within guaranteed un-overwritten slots; step smoothly through 4-slice callbacks
                readSeq = (latest >= 2u) ? (latest - 1u) : latest;
            }

            float samples[kFftSize];
            bool copiedClean = false;
            for (int attempt = 0; attempt < 2; ++attempt) {
                const uint32_t slot = (readSeq - 1u) & (kFftSlots - 1u);
                std::memcpy(samples, m_fftSlots[slot], sizeof(samples));
                std::atomic_thread_fence(std::memory_order_acquire);
                const uint32_t after = m_fftSeq.load(std::memory_order_acquire);
                if ((after - readSeq) < (kFftSlots - 1u)) {
                    copiedClean = true;
                    break;
                }
                readSeq = after;
            }

            if (copiedClean) {
                m_fftReadSeq = readSeq;
                m_lastFftComputeMs = now;

                const FftTables& tbl = fftTables();
                float re[kFftSize];
                float im[kFftSize];
                for (uint32_t i = 0; i < kFftSize; ++i) {
                    const uint16_t r = tbl.bitRev[i];
                    re[r] = samples[i] * tbl.hann[i];
                    im[r] = 0.0f;
                }

                // In-place Cooley-Tukey Radix-2 1024-pt FFT
                for (uint32_t len = 2; len <= kFftSize; len <<= 1) {
                    const uint32_t half = len >> 1;
                    const uint32_t step = kFftSize / len;
                    for (uint32_t i = 0; i < kFftSize; i += len) {
                        uint32_t twIdx = 0;
                        for (uint32_t j = 0; j < half; ++j) {
                            const float wr = tbl.twRe[twIdx];
                            const float wi = tbl.twIm[twIdx];
                            twIdx += step;

                            const uint32_t u = i + j;
                            const uint32_t v = u + half;
                            const float tr = wr * re[v] - wi * im[v];
                            const float ti = wr * im[v] + wi * re[v];

                            re[v] = re[u] - tr;
                            im[v] = im[u] - ti;
                            re[u] += tr;
                            im[u] += ti;
                        }
                    }
                }

                constexpr int kHalf = static_cast<int>(kFftSize / 2u);
                float mag[kHalf];
                constexpr float kNorm = 1.0f / 256.0f; // Compensates N/2 & 0.5 Hann coherent gain
                for (int k = 0; k < kHalf; ++k) {
                    mag[k] = std::sqrt(re[k] * re[k] + im[k] * im[k]) * kNorm;
                }

                const float sr = static_cast<float>(std::max(8000, m_outputSampleRate.load(std::memory_order_relaxed)));
                const float binHz = sr / static_cast<float>(kFftSize);
                constexpr float kMinHz = 45.0f;
                constexpr float kMaxHz = 16000.0f;
                const float freqRatio = kMaxHz / kMinHz;

                for (int b = 0; b < kSpectrumBands; ++b) {
                    const float t0 = static_cast<float>(b) / static_cast<float>(kSpectrumBands);
                    const float t1 = static_cast<float>(b + 1) / static_cast<float>(kSpectrumBands);
                    const float f0 = kMinHz * std::pow(freqRatio, t0);
                    const float f1 = kMinHz * std::pow(freqRatio, t1);
                    const float fc = std::sqrt(f0 * f1);

                    const int lo = std::clamp(static_cast<int>(std::floor(f0 / binHz)), 1, kHalf - 1);
                    const int hi = std::clamp(static_cast<int>(std::ceil(f1 / binHz)), lo, kHalf - 1);

                    float energy = 0.0f;
                    if (hi <= lo + 1) {
                        // Smooth linear interpolation in low bass bands where band width < 1 FFT bin
                        const float fb = std::clamp(fc / binHz, 1.0f, static_cast<float>(kHalf - 2));
                        const int bi = static_cast<int>(fb);
                        const float frac = fb - static_cast<float>(bi);
                        energy = mag[bi] * (1.0f - frac) + mag[bi + 1] * frac;
                    } else {
                        float sumSq = 0.0f;
                        float peakBin = 0.0f;
                        for (int k = lo; k <= hi; ++k) {
                            sumSq += mag[k] * mag[k];
                            if (mag[k] > peakBin) peakBin = mag[k];
                        }
                        const float rms = std::sqrt(sumSq / static_cast<float>(hi - lo + 1));
                        energy = 0.55f * peakBin + 0.45f * rms;
                    }

                    // Logarithmic dB mapping (-62 dB .. -6 dB -> 0.0 .. 1.0)
                    const float db = 20.0f * std::log10(energy + 1e-6f);
                    const float norm = std::clamp((db + 62.0f) / 56.0f, 0.0f, 1.0f);
                    m_targetBands[b] = norm;
                }
            }
        }
    }

    const float attackAlpha = 1.0f - std::exp(-dt * 28.0f);
    const float decayAlpha  = 1.0f - std::exp(-dt * 9.5f);
    for (int b = 0; b < kSpectrumBands; ++b) {
        const float target = m_targetBands[b];
        float cur = m_smoothedBands[b];
        const float alpha = (target > cur) ? attackAlpha : decayAlpha;
        cur += (target - cur) * alpha;
        if (cur < 0.002f && target == 0.0f) cur = 0.0f;
        m_smoothedBands[b] = std::clamp(cur, 0.0f, 1.0f);
        outBands[b] = m_smoothedBands[b];
    }
}

void AudioService::play(SoundId id) {
    if (!m_ready || !m_sfxEnabled || m_sleeping.load()) return;
    int idx = static_cast<int>(id);
    if (idx < 0 || idx >= static_cast<int>(SoundId::Count) || !m_sfx[idx]) return;
    Mix_VolumeChunk(m_sfx[idx], static_cast<int>(m_sfxVol * MIX_MAX_VOLUME));
    const int ch = Mix_PlayChannel(-1, m_sfx[idx], 0);
    if (ch >= 0) {
        Mix_SetPanning(ch, 255, 255); // Ensure non-panned sounds always play dead center
    }
}

void AudioService::playMovePan(float normX) {
    if (!m_ready || !m_sfxEnabled || m_sleeping.load()) return;
    constexpr int idx = static_cast<int>(SoundId::Move);
    if (!m_sfx[idx]) return;

    Uint8 left = 255;
    Uint8 right = 255;
    if (std::isfinite(normX)) {
        const float clamped = std::clamp(normX, 0.0f, 1.0f);
        // Subtle +-12% spatial pan across screen width (Wii U / 3DS style!)
        const float pan = (clamped * 2.0f - 1.0f) * 0.12f;
        if (pan > 0.001f) {
            left = static_cast<Uint8>(std::clamp<long>(std::lround(255.0f * (1.0f - pan)), 200L, 255L));
        } else if (pan < -0.001f) {
            right = static_cast<Uint8>(std::clamp<long>(std::lround(255.0f * (1.0f + pan)), 200L, 255L));
        }
    }

    Mix_VolumeChunk(m_sfx[idx], static_cast<int>(m_sfxVol * MIX_MAX_VOLUME));
    const int ch = Mix_PlayChannel(-1, m_sfx[idx], 0);
    if (ch >= 0) {
        Mix_SetPanning(ch, left, right);
    }
}

bool AudioService::playConsoleSound(const std::string& slug, bool isEnter) {
    if (!m_ready || !m_sfxEnabled || m_sleeping.load() || slug.empty()) return false;

    const auto& sdMap = isEnter ? m_consoleAudio.enterMap : m_consoleAudio.hoverMap;
    auto sdIt = sdMap.find(slug);
    const std::string sdPath = (sdIt != sdMap.end()) ? sdIt->second : std::string{};
    if (sdPath.empty() && !isMainConsoleSlug(slug)) {
        return false; // Unimportant console with no custom SD audio -> let caller fall back cleanly
    }

    const std::string key = (isEnter ? "e:" : "h:") + slug;

    // Fast path: 0.01ms LRU cache hit on main thread
    for (auto it = m_consoleSfxCache.begin(); it != m_consoleSfxCache.end(); ++it) {
        if (it->key == key && it->chunk) {
            ConsoleSfxCacheEntry hit = *it;
            m_consoleSfxCache.erase(it);
            m_consoleSfxCache.push_back(hit);
            m_consoleGen.fetch_add(1, std::memory_order_acq_rel); // Cancel any stale async load
            m_consolePending.store(false, std::memory_order_release);
            playConsoleChunkOnChannel(hit.chunk);
            return true;
        }
    }

    // Slow path: stop any currently playing console chime & decode/synth off UI thread on m_sfxWorker
    Mix_HaltChannel(kConsoleSfxChannel);
    const uint64_t gen = m_consoleGen.fetch_add(1, std::memory_order_acq_rel) + 1u;
    {
        std::lock_guard<std::mutex> lk(m_sfxMutex);
        m_consoleJobSlug = slug;
        m_consoleJobKey = key;
        m_consoleJobSdPath = sdPath;
        m_consoleJobIsEnter = isEnter;
        m_consoleJobGen = gen;
        m_consoleJobPending = true;
        m_consoleReadyPending = false;
        m_consolePending.store(true, std::memory_order_release);
        ensureSfxWorkerStartedLocked();
    }
    m_sfxCv.notify_one();
    return true;
}

void AudioService::stopConsoleSfx() {
    m_consoleGen.fetch_add(1, std::memory_order_acq_rel);
    {
        std::lock_guard<std::mutex> lk(m_sfxMutex);
        m_consoleJobPending = false;
        m_consoleReadyPending = false;
        m_consolePending.store(false, std::memory_order_release);
    }
    if (m_ready) {
        Mix_HaltChannel(kConsoleSfxChannel);
    }
}

void AudioService::setConsoleFolderBgm(const std::string& slug) {
    m_activeConsoleBgmSlug = slug;
    std::string desiredPath;
    if (!slug.empty()) {
        auto it = m_consoleAudio.bgmMap.find(slug);
        if (it != m_consoleAudio.bgmMap.end()) {
            desiredPath = it->second;
        }
    }
    if (desiredPath == m_activeConsoleBgmPath) return;

    m_activeConsoleBgmPath = std::move(desiredPath);
    if (!m_ready) return;

    if (!m_activeConsoleBgmPath.empty()) {
        playCurrentTrack(true);
    } else {
        // Returning from a custom console-folder BGM back to normal HOME BGM / Cozy Ambient
        if (!shouldUseAmbientBgm() && m_playlist.empty()) {
            {
                std::lock_guard<std::mutex> lk(m_bgmLoadMutex);
                m_bgmGen.fetch_add(1, std::memory_order_acq_rel);
                m_bgmLoadCancel.store(true, std::memory_order_release);
                m_bgmJobPending = false;
                m_bgmReadyPending = false;
            }
            if (Mix_PlayingMusic()) Mix_FadeOutMusic(300);
            m_loadedTrackPath.clear();
        } else {
            playCurrentTrack(true);
        }
    }
}

void AudioService::setSetupMusicActive(bool active) {
    if (m_setupMusicActive == active) return;
    m_setupMusicActive = active;
    if (!m_ready) return;
    if (m_setupMusicActive) {
        playCurrentTrack(true);
    } else {
        if (m_activeConsoleBgmPath.empty() && !shouldUseAmbientBgm() && m_playlist.empty()) {
            {
                std::lock_guard<std::mutex> lk(m_bgmLoadMutex);
                m_bgmGen.fetch_add(1, std::memory_order_acq_rel);
                m_bgmLoadCancel.store(true, std::memory_order_release);
                m_bgmJobPending = false;
                m_bgmReadyPending = false;
            }
            if (Mix_PlayingMusic()) Mix_FadeOutMusic(300);
            m_loadedTrackPath.clear();
        } else {
            playCurrentTrack(true);
        }
    }
}

void AudioService::rescanConsoleAudioAsync() {
    if (!m_ready) return;
    requestPlaylistScanAsync(m_pendingBgmPath);
}

} // namespace chrysalis
