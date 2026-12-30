#pragma once

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace chrysalis {

enum class SfxPack : int {
    ChrysalisGlass = 0,
    PlazaWarm      = 1,
    PocketCrisp    = 2,
    WiiMinimal     = 3,
    ClassicRomfs   = 4,
};

enum class ProceduralSound : int {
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

namespace detail::sfx {

constexpr double kPi    = 3.14159265358979323846;
constexpr double kTwoPi = 6.28318530717958647692;

inline float clampf(float v, float lo, float hi) noexcept {
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

inline int clampi(int v, int lo, int hi) noexcept {
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

// Deterministic xorshift32 PRNG (thread-safe, zero global rand() state)
struct Rng {
    uint32_t state;
    explicit Rng(uint32_t seed) noexcept : state(seed ? seed : 0xA3C59AC3u) {}
    inline float nextSigned() noexcept {
        uint32_t x = state;
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        state = x;
        return (static_cast<float>(x & 0x00FFFFFFu) * (1.0f / 8388608.0f)) - 1.0f;
    }
};

// Click-free normalized exponential attack-decay envelope:
//   f(t) = (1 - exp(-t/a)) * exp(-t/d), normalized so peak == 1.0
struct AdEnv {
    double invA;
    double invD;
    double norm;

    AdEnv(double attackSec, double decaySec) noexcept {
        const double a = (attackSec > 1e-5) ? attackSec : 1e-5;
        const double d = (decaySec  > 1e-4) ? decaySec  : 1e-4;
        invA = 1.0 / a;
        invD = 1.0 / d;
        const double tPeak = a * std::log(1.0 + d / a);
        const double pk = (1.0 - std::exp(-tPeak * invA)) * std::exp(-tPeak * invD);
        norm = (pk > 1e-9) ? (1.0 / pk) : 1.0;
    }

    inline double eval(double t) const noexcept {
        if (t <= 0.0) return 0.0;
        return (1.0 - std::exp(-t * invA)) * std::exp(-t * invD) * norm;
    }
};

// Closed-form exact phase integral for exponential frequency glide:
//   f(t) = fEnd + (fStart - fEnd) * exp(-t / tauP)
//   phi(t) = 2*pi * integral_0^t f(u) du
inline double glidePhase(double t, double fStart, double fEnd, double tauP) noexcept {
    if (tauP > 1e-6 && std::fabs(fStart - fEnd) > 1e-4) {
        return kTwoPi * (fEnd * t + (fStart - fEnd) * tauP * (1.0 - std::exp(-t / tauP)));
    }
    return kTwoPi * fEnd * t;
}

inline void writeLe16(uint8_t* dst, uint16_t v) noexcept {
    dst[0] = static_cast<uint8_t>(v & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

inline void writeLe32(uint8_t* dst, uint32_t v) noexcept {
    dst[0] = static_cast<uint8_t>(v & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    dst[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    dst[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

inline std::vector<uint8_t> allocateWavBuffer(int sampleRate, size_t numFrames) {
    const uint32_t dataBytes = static_cast<uint32_t>(numFrames * 4u);
    std::vector<uint8_t> wav(44u + dataBytes, 0u);
    std::memcpy(wav.data() + 0, "RIFF", 4);
    writeLe32(wav.data() + 4, 36u + dataBytes);
    std::memcpy(wav.data() + 8, "WAVE", 4);
    std::memcpy(wav.data() + 12, "fmt ", 4);
    writeLe32(wav.data() + 16, 16u);                                    // PCM fmt chunk size
    writeLe16(wav.data() + 20, 1u);                                     // Linear PCM
    writeLe16(wav.data() + 22, 2u);                                     // Stereo
    writeLe32(wav.data() + 24, static_cast<uint32_t>(sampleRate));      // Sample rate
    writeLe32(wav.data() + 28, static_cast<uint32_t>(sampleRate) * 4u); // Byte rate
    writeLe16(wav.data() + 32, 4u);                                     // Block align
    writeLe16(wav.data() + 34, 16u);                                    // Bits per sample
    std::memcpy(wav.data() + 36, "data", 4);
    writeLe32(wav.data() + 40, dataBytes);
    return wav;
}

struct StereoBuffer {
    int sr = 48000;
    size_t frames = 0;
    std::vector<float> left;
    std::vector<float> right;

    StereoBuffer(int sampleRate, double durationSec)
        : sr(sampleRate),
          frames(static_cast<size_t>(std::ceil(durationSec * static_cast<double>(sampleRate)))),
          left(frames, 0.0f),
          right(frames, 0.0f) {}

    inline void add(size_t idx, float l, float r) noexcept {
        if (idx < frames) {
            left[idx]  += l;
            right[idx] += r;
        }
    }

    inline void addWrap(size_t idx, float l, float r) noexcept {
        if (frames == 0) return;
        const size_t w = idx % frames;
        left[w]  += l;
        right[w] += r;
    }
};

struct PartialSpec {
    double ratio[4] = {1.0, 0.0, 0.0, 0.0};
    double amp[4]   = {1.0, 0.0, 0.0, 0.0};
    double decayExp = 1.35; // Higher partials decay faster: tau_k = decay / ratio_k^decayExp
};

struct NoteParams {
    double startSec   = 0.0;
    double fStart     = 440.0;
    double fEnd       = 440.0;
    double tauPitch   = 0.0;
    double amp        = 0.45;
    double attackSec  = 0.002;
    double decaySec   = 0.060;
    double pan        = 0.0;   // -1 = left, 0 = center, +1 = right
    double haasMs     = 0.0;   // Subtle right-channel micro-delay for living-room width
    double detuneR    = 0.0;   // Subtle right-channel shimmer ratio (e.g. 0.003 = +0.3%)
    PartialSpec spec  = {};
};

inline void addNote(StereoBuffer& buf, const NoteParams& p, bool wrap = false) {
    const double sr = static_cast<double>(buf.sr);
    const double invSr = 1.0 / sr;
    const size_t startIdx = static_cast<size_t>(std::llround(p.startSec * sr));
    const double maxDur = p.attackSec * 3.0 + p.decaySec * 6.5;
    const size_t len = static_cast<size_t>(std::ceil(maxDur * sr));

    // Constant-power stereo pan
    const double panAngle = (static_cast<double>(clampf(static_cast<float>(p.pan), -1.0f, 1.0f)) + 1.0) * (kPi * 0.25);
    const double gainL = std::cos(panAngle) * p.amp;
    const double gainR = std::sin(panAngle) * p.amp;
    const double haasSec = p.haasMs * 0.001;
    const double rMul = 1.0 + p.detuneR;

    // Precompute per-partial multiplicative exponential envelopes (eliminates 8x std::exp per sample!)
    double eA[4]{}, stepA[4]{}, eD[4]{}, stepD[4]{}, norm[4]{};
    double eAR[4]{}, eDR[4]{};
    int activePartials = 0;
    double ampSum = 0.0;
    const double atk = (p.attackSec > 1e-5) ? p.attackSec : 1e-5;
    const double sA = std::exp(-invSr / atk);
    for (int k = 0; k < 4; ++k) {
        if (p.spec.ratio[k] > 0.0 && p.spec.amp[k] > 0.0) {
            const double decRaw = p.decaySec / std::pow(p.spec.ratio[k], p.spec.decayExp);
            const double dec = (decRaw > 0.0015) ? decRaw : 0.0015;
            const AdEnv tmp(atk, dec);
            eA[k] = 1.0; stepA[k] = sA;
            eD[k] = 1.0; stepD[k] = std::exp(-invSr / dec);
            norm[k] = tmp.norm;
            eAR[k] = 1.0; eDR[k] = 1.0;
            ampSum += p.spec.amp[k];
            activePartials = k + 1;
        }
    }
    const double invAmpSum = (ampSum > 1e-6) ? (1.0 / ampSum) : 1.0;

    const double nyquistLimit = sr * 0.46;
    const size_t haasSamples = (haasSec > 0.0) ? static_cast<size_t>(std::llround(haasSec * sr)) : 0u;
    const bool hasGlide = (p.tauPitch > 1e-6 && std::fabs(p.fStart - p.fEnd) > 1e-4);
    const double glideStep = hasGlide ? std::exp(-invSr / p.tauPitch) : 0.0;
    double glideDecayL = 1.0;
    double glideDecayR = 1.0;

    for (size_t i = 0; i < len; ++i) {
        const double tL = static_cast<double>(i) * invSr;
        const bool activeR = (i >= haasSamples);
        const double tR = activeR ? (static_cast<double>(i - haasSamples) * invSr) : 0.0;

        double sL = 0.0;
        double sR = 0.0;
        const double basePhiL = hasGlide
            ? (kTwoPi * (p.fEnd * tL + (p.fStart - p.fEnd) * p.tauPitch * (1.0 - glideDecayL)))
            : (kTwoPi * p.fEnd * tL);
        const double basePhiR = activeR
            ? (hasGlide
                ? (kTwoPi * (p.fEnd * rMul * tR + (p.fStart - p.fEnd) * rMul * p.tauPitch * (1.0 - glideDecayR)))
                : (kTwoPi * p.fEnd * rMul * tR))
            : 0.0;

        for (int k = 0; k < activePartials; ++k) {
            const double ratio = p.spec.ratio[k];
            const double a = p.spec.amp[k];
            if (ratio <= 0.0 || a <= 0.0) continue;
            if (p.fEnd * ratio >= nyquistLimit || p.fStart * ratio >= nyquistLimit) continue;

            const double w = a * invAmpSum;
            const double envL = (1.0 - eA[k]) * eD[k] * norm[k];
            sL += w * envL * std::sin(basePhiL * ratio);
            eA[k] *= stepA[k];
            eD[k] *= stepD[k];

            if (activeR) {
                const double envR = (1.0 - eAR[k]) * eDR[k] * norm[k];
                sR += w * envR * std::sin(basePhiR * ratio);
                eAR[k] *= stepA[k];
                eDR[k] *= stepD[k];
            }
        }

        if (hasGlide) {
            glideDecayL *= glideStep;
            if (activeR) glideDecayR *= glideStep;
        }

        const float outL = static_cast<float>(sL * gainL);
        const float outR = static_cast<float>(sR * gainR);
        if (wrap) {
            buf.addWrap(startIdx + i, outL, outR);
        } else {
            if (startIdx + i >= buf.frames) break;
            buf.add(startIdx + i, outL, outR);
        }
    }
}

struct NoiseParams {
    double startSec   = 0.0;
    double amp        = 0.14;
    double attackSec  = 0.0005;
    double decaySec   = 0.004;
    double lpStartHz  = 2000.0;
    double lpEndHz    = 2000.0;
    double hpHz       = 0.0;
    double pan        = 0.0;
    uint32_t seed     = 0x517CC1B7u;
};

// Filtered mallet-strike / crisp click / swept air-whoosh noise transient
inline void addNoise(StereoBuffer& buf, const NoiseParams& p) {
    const double sr = static_cast<double>(buf.sr);
    const double invSr = 1.0 / sr;
    const size_t startIdx = static_cast<size_t>(std::llround(p.startSec * sr));
    const double maxDur = p.attackSec * 3.0 + p.decaySec * 6.0;
    const size_t len = static_cast<size_t>(std::ceil(maxDur * sr));

    AdEnv env(p.attackSec, p.decaySec);
    Rng rngL(p.seed);
    Rng rngR(p.seed ^ 0x9E3779B9u);

    const double panAngle = (static_cast<double>(clampf(static_cast<float>(p.pan), -1.0f, 1.0f)) + 1.0) * (kPi * 0.25);
    const double gainL = std::cos(panAngle) * p.amp;
    const double gainR = std::sin(panAngle) * p.amp;

    double lpL = 0.0, lpR = 0.0;
    double hpPrevInL = 0.0, hpOutL = 0.0;
    double hpPrevInR = 0.0, hpOutR = 0.0;
    const double hpRc = (p.hpHz > 1.0) ? (1.0 / (kTwoPi * p.hpHz)) : 0.0;
    const double hpAlpha = (p.hpHz > 1.0) ? (hpRc / (hpRc + invSr)) : 0.0;

    for (size_t i = 0; i < len; ++i) {
        if (startIdx + i >= buf.frames) break;
        const double t = static_cast<double>(i) * invSr;
        const double frac = clampf(static_cast<float>(t / (p.decaySec * 3.5 + 1e-6)), 0.0f, 1.0f);
        const double fc = p.lpStartHz + (p.lpEndHz - p.lpStartHz) * frac;
        const double lpAlpha = (fc > 10.0)
            ? (1.0 - std::exp(-kTwoPi * fc * invSr))
            : 1.0;

        double xL = static_cast<double>(rngL.nextSigned());
        double xR = static_cast<double>(rngR.nextSigned());

        if (p.hpHz > 1.0) {
            hpOutL = hpAlpha * (hpOutL + xL - hpPrevInL);
            hpPrevInL = xL;
            xL = hpOutL;

            hpOutR = hpAlpha * (hpOutR + xR - hpPrevInR);
            hpPrevInR = xR;
            xR = hpOutR;
        }

        lpL += lpAlpha * (xL - lpL);
        lpR += lpAlpha * (xR - lpR);

        const double e = env.eval(t);
        buf.add(startIdx + i,
                static_cast<float>(lpL * e * gainL),
                static_cast<float>(lpR * e * gainR));
    }
}

// Finalize short SFX: 1-pole warmth LPF, DC blocker, soft tanh saturation, tail fade-out, 16-bit WAV
inline std::vector<uint8_t> finalizeSfxWav(const StereoBuffer& buf, double lpfCutoffHz, float drive = 1.15f) {
    std::vector<uint8_t> wav = allocateWavBuffer(buf.sr, buf.frames);
    if (buf.frames == 0) return wav;

    const double invSr = 1.0 / static_cast<double>(buf.sr);
    const double lpAlpha = (lpfCutoffHz > 100.0)
        ? (1.0 - std::exp(-kTwoPi * lpfCutoffHz * invSr))
        : 1.0;
    const float invTanhDrive = 1.0f / std::tanh(drive);

    const size_t maxFade = static_cast<size_t>(std::llround(0.006 * static_cast<double>(buf.sr)));
    const size_t twelvePct = buf.frames / 8u;
    const size_t fadeLen = (maxFade < twelvePct) ? maxFade : ((twelvePct > 16u) ? twelvePct : 16u);
    const size_t fadeStart = (buf.frames > fadeLen) ? (buf.frames - fadeLen) : 0u;

    double lpL = 0.0, lpR = 0.0;
    double dcInL = 0.0, dcOutL = 0.0;
    double dcInR = 0.0, dcOutR = 0.0;

    uint8_t* pcm = wav.data() + 44u;
    for (size_t i = 0; i < buf.frames; ++i) {
        const double inL = static_cast<double>(buf.left[i]);
        const double inR = static_cast<double>(buf.right[i]);

        // 1-pole warmth LPF
        lpL += lpAlpha * (inL - lpL);
        lpR += lpAlpha * (inR - lpR);

        // Gentle DC blocker (pole at ~0.995)
        dcOutL = lpL - dcInL + 0.995 * dcOutL;
        dcInL = lpL;
        dcOutR = lpR - dcInR + 0.995 * dcOutR;
        dcInR = lpR;

        // Smooth analog soft-clip
        float sL = std::tanh(static_cast<float>(dcOutL) * drive) * invTanhDrive;
        float sR = std::tanh(static_cast<float>(dcOutR) * drive) * invTanhDrive;

        // Click-free raised-cosine fade-out on final tail
        if (i >= fadeStart && fadeLen > 1u) {
            const double u = static_cast<double>(i - fadeStart) / static_cast<double>(fadeLen - 1u);
            const float fade = static_cast<float>(0.5 * (1.0 + std::cos(kPi * u)));
            sL *= fade;
            sR *= fade;
        }

        const int16_t qL = static_cast<int16_t>(std::lround(clampf(sL, -0.98f, 0.98f) * 32767.0f));
        const int16_t qR = static_cast<int16_t>(std::lround(clampf(sR, -0.98f, 0.98f) * 32767.0f));
        writeLe16(pcm + i * 4u + 0u, static_cast<uint16_t>(qL));
        writeLe16(pcm + i * 4u + 2u, static_cast<uint16_t>(qR));
    }
    return wav;
}

// ── Pack-Specific Partial Profiles ──────────────────────────────────────────

inline PartialSpec glassPartials() noexcept {
    PartialSpec s;
    s.ratio[0] = 1.0;  s.amp[0] = 1.0;
    s.ratio[1] = 2.0;  s.amp[1] = 0.24;
    s.ratio[2] = 3.01; s.amp[2] = 0.11;
    s.ratio[3] = 4.03; s.amp[3] = 0.04;
    s.decayExp = 1.45;
    return s;
}

inline PartialSpec marimbaPartials() noexcept {
    // Authentic rosewood marimba bar tuning: fundamental + ~3.98x (2 octaves) + ~9.2x wood ring
    PartialSpec s;
    s.ratio[0] = 1.0;  s.amp[0] = 1.0;
    s.ratio[1] = 3.98; s.amp[1] = 0.26;
    s.ratio[2] = 9.20; s.amp[2] = 0.06;
    s.ratio[3] = 0.0;  s.amp[3] = 0.0;
    s.decayExp = 1.12;
    return s;
}

inline PartialSpec kalimbaPartials() noexcept {
    // Snappy handheld xylophone / kalimba bar tuning: fundamental + ~2.96x (12th) + ~5.4x sparkle
    PartialSpec s;
    s.ratio[0] = 1.0;  s.amp[0] = 1.0;
    s.ratio[1] = 2.96; s.amp[1] = 0.28;
    s.ratio[2] = 5.40; s.amp[2] = 0.09;
    s.ratio[3] = 0.0;  s.amp[3] = 0.0;
    s.decayExp = 1.35;
    return s;
}

inline PartialSpec wiiBellPartials() noexcept {
    // Serene living-room tubular bell / soft sine harmonic series
    PartialSpec s;
    s.ratio[0] = 1.0;  s.amp[0] = 1.0;
    s.ratio[1] = 2.0;  s.amp[1] = 0.15;
    s.ratio[2] = 3.0;  s.amp[2] = 0.06;
    s.ratio[3] = 0.0;  s.amp[3] = 0.0;
    s.decayExp = 1.55;
    return s;
}

// ── Pack 0: Chrysalis Glass (Modern Chrysalis Crystal Droplet) ─────────────────

inline std::vector<uint8_t> synthChrysalisGlass(ProceduralSound sound, int sr) {
    const PartialSpec gl = glassPartials();
    const double lpf = 3600.0;

    switch (sound) {
        case ProceduralSound::Move: {
            StereoBuffer b(sr, 0.056);
            NoteParams n;
            n.fStart = 640.0; n.fEnd = 820.0; n.tauPitch = 0.014;
            n.amp = 0.42; n.attackSec = 0.0015; n.decaySec = 0.016;
            n.spec = gl;
            addNote(b, n);
            return finalizeSfxWav(b, lpf);
        }
        case ProceduralSound::Select: {
            StereoBuffer b(sr, 0.165);
            NoteParams n1;
            n1.startSec = 0.0; n1.fStart = 1020.0; n1.fEnd = 1046.5; n1.tauPitch = 0.008;
            n1.amp = 0.42; n1.attackSec = 0.002; n1.decaySec = 0.042;
            n1.pan = -0.12; n1.detuneR = 0.003; n1.spec = gl;
            addNote(b, n1);

            NoteParams n2 = n1;
            n2.startSec = 0.028; n2.fStart = 1520.0; n2.fEnd = 1568.0;
            n2.amp = 0.48; n2.decaySec = 0.055; n2.pan = 0.14; n2.haasMs = 0.5;
            addNote(b, n2);
            return finalizeSfxWav(b, lpf);
        }
        case ProceduralSound::Back: {
            StereoBuffer b(sr, 0.105);
            NoteParams n1;
            n1.startSec = 0.0; n1.fStart = 800.0; n1.fEnd = 784.0; n1.tauPitch = 0.010;
            n1.amp = 0.36; n1.attackSec = 0.002; n1.decaySec = 0.028;
            n1.pan = 0.08; n1.spec = gl;
            addNote(b, n1);

            NoteParams n2 = n1;
            n2.startSec = 0.022; n2.fStart = 610.0; n2.fEnd = 587.33;
            n2.amp = 0.34; n2.decaySec = 0.032; n2.pan = -0.10;
            addNote(b, n2);
            return finalizeSfxWav(b, 2400.0);
        }
        case ProceduralSound::Tab: {
            StereoBuffer b(sr, 0.095);
            NoiseParams air;
            air.amp = 0.14; air.attackSec = 0.005; air.decaySec = 0.016;
            air.lpStartHz = 1600.0; air.lpEndHz = 2400.0; air.hpHz = 900.0; air.seed = 0x101u;
            addNoise(b, air);

            NoteParams n;
            n.startSec = 0.010; n.fStart = 1260.0; n.fEnd = 1318.5; n.tauPitch = 0.009;
            n.amp = 0.36; n.attackSec = 0.002; n.decaySec = 0.026; n.spec = gl;
            addNote(b, n);
            return finalizeSfxWav(b, lpf);
        }
        case ProceduralSound::Folder: {
            StereoBuffer b(sr, 0.210);
            const double notes[3] = {523.25, 783.99, 1174.66}; // C5 - G5 - D6 (add9)
            const double pans[3]  = {-0.18, 0.0, 0.18};
            for (int i = 0; i < 3; ++i) {
                NoteParams n;
                n.startSec = i * 0.032;
                n.fStart = notes[i] * 0.97; n.fEnd = notes[i]; n.tauPitch = 0.009;
                n.amp = 0.34 + i * 0.04; n.attackSec = 0.0025; n.decaySec = 0.048 + i * 0.012;
                n.pan = pans[i]; n.haasMs = 0.5; n.detuneR = 0.0025; n.spec = gl;
                addNote(b, n);
            }
            return finalizeSfxWav(b, lpf);
        }
        case ProceduralSound::OpenModal: {
            StereoBuffer b(sr, 0.195);
            NoiseParams air;
            air.amp = 0.10; air.attackSec = 0.008; air.decaySec = 0.028;
            air.lpStartHz = 1200.0; air.lpEndHz = 2600.0; air.hpHz = 600.0; air.seed = 0x102u;
            addNoise(b, air);

            NoteParams n1;
            n1.startSec = 0.006; n1.fStart = 659.25; n1.fEnd = 659.25;
            n1.amp = 0.34; n1.attackSec = 0.008; n1.decaySec = 0.058;
            n1.pan = -0.15; n1.spec = gl;
            addNote(b, n1);

            NoteParams n2 = n1;
            n2.startSec = 0.030; n2.fStart = 987.77; n2.fEnd = 987.77;
            n2.amp = 0.40; n2.decaySec = 0.068; n2.pan = 0.15; n2.haasMs = 0.6;
            addNote(b, n2);
            return finalizeSfxWav(b, lpf);
        }
        case ProceduralSound::Launch: {
            StereoBuffer b(sr, 0.460);
            // Warm C4 sub-sine bed
            NoteParams bed;
            bed.startSec = 0.0; bed.fStart = 261.63; bed.fEnd = 261.63;
            bed.amp = 0.32; bed.attackSec = 0.014; bed.decaySec = 0.150;
            bed.spec.ratio[0] = 1.0; bed.spec.amp[0] = 1.0;
            bed.spec.ratio[1] = 2.0; bed.spec.amp[1] = 0.12;
            addNote(b, bed);

            // Lush Cmaj9 glass bloom: C5, E5, G5, B5, D6
            const double chord[5] = {523.25, 659.25, 783.99, 987.77, 1174.66};
            const double pans[5]  = {-0.30, -0.15, 0.0, 0.15, 0.30};
            for (int i = 0; i < 5; ++i) {
                NoteParams n;
                n.startSec = i * 0.036;
                n.fStart = chord[i] * 0.985; n.fEnd = chord[i]; n.tauPitch = 0.010;
                n.amp = 0.27; n.attackSec = 0.004; n.decaySec = 0.105 + i * 0.012;
                n.pan = pans[i]; n.haasMs = 0.8; n.detuneR = 0.003; n.spec = gl;
                addNote(b, n);
            }
            return finalizeSfxWav(b, lpf, 1.25f);
        }
        case ProceduralSound::ToggleOn: {
            StereoBuffer b(sr, 0.082);
            NoteParams n;
            n.fStart = 520.0; n.fEnd = 980.0; n.tauPitch = 0.018;
            n.amp = 0.45; n.attackSec = 0.002; n.decaySec = 0.025; n.spec = gl;
            addNote(b, n);
            return finalizeSfxWav(b, lpf);
        }
        case ProceduralSound::ToggleOff: {
            StereoBuffer b(sr, 0.082);
            NoteParams n;
            n.fStart = 760.0; n.fEnd = 440.0; n.tauPitch = 0.018;
            n.amp = 0.40; n.attackSec = 0.002; n.decaySec = 0.024; n.spec = gl;
            addNote(b, n);
            return finalizeSfxWav(b, 2600.0);
        }
        case ProceduralSound::SliderUp: {
            StereoBuffer b(sr, 0.046);
            NoteParams n;
            n.fStart = 740.0; n.fEnd = 880.0; n.tauPitch = 0.010;
            n.amp = 0.38; n.attackSec = 0.0012; n.decaySec = 0.013; n.spec = gl;
            addNote(b, n);
            return finalizeSfxWav(b, lpf);
        }
        case ProceduralSound::SliderDown: {
            StereoBuffer b(sr, 0.046);
            NoteParams n;
            n.fStart = 680.0; n.fEnd = 560.0; n.tauPitch = 0.010;
            n.amp = 0.36; n.attackSec = 0.0012; n.decaySec = 0.013; n.spec = gl;
            addNote(b, n);
            return finalizeSfxWav(b, 2800.0);
        }
        case ProceduralSound::GiftUnwrap: {
            StereoBuffer b(sr, 0.480);
            const double notes[5] = {783.99, 987.77, 1174.66, 1567.98, 1975.53}; // G5-B5-D6-G6-B6
            const double pans[5]  = {-0.32, -0.16, 0.0, 0.16, 0.32};
            for (int i = 0; i < 5; ++i) {
                NoteParams n;
                n.startSec = i * 0.044;
                n.fStart = notes[i]; n.fEnd = notes[i];
                n.amp = 0.30; n.attackSec = 0.002; n.decaySec = 0.090 + i * 0.014;
                n.pan = pans[i]; n.haasMs = 0.7; n.detuneR = 0.0035; n.spec = gl;
                addNote(b, n);
            }
            return finalizeSfxWav(b, 4200.0);
        }
        case ProceduralSound::PageSkip: {
            StereoBuffer b(sr, 0.095);
            NoiseParams air;
            air.amp = 0.16; air.attackSec = 0.006; air.decaySec = 0.020;
            air.lpStartHz = 1100.0; air.lpEndHz = 2800.0; air.hpHz = 750.0; air.seed = 0x103u;
            addNoise(b, air);

            NoteParams n;
            n.startSec = 0.012; n.fStart = 987.77; n.fEnd = 1318.5; n.tauPitch = 0.015;
            n.amp = 0.34; n.attackSec = 0.002; n.decaySec = 0.025; n.spec = gl;
            addNote(b, n);
            return finalizeSfxWav(b, lpf);
        }
        case ProceduralSound::BootChime: {
            StereoBuffer b(sr, 0.640);
            // Sunrise Fmaj9 glass swell: F4, C5, A5, G6
            const double notes[4] = {349.23, 523.25, 880.00, 1567.98};
            const double pans[4]  = {-0.26, -0.09, 0.10, 0.26};
            for (int i = 0; i < 4; ++i) {
                NoteParams n;
                n.startSec = i * 0.065;
                n.fStart = notes[i]; n.fEnd = notes[i];
                n.amp = 0.28; n.attackSec = 0.018; n.decaySec = 0.175 + i * 0.015;
                n.pan = pans[i]; n.haasMs = 1.1; n.detuneR = 0.003; n.spec = gl;
                addNote(b, n);
            }
            return finalizeSfxWav(b, lpf, 1.2f);
        }
        case ProceduralSound::Count:
        default:
            return {};
    }
}

// ── Pack 1: Plaza Warm (Wii U / Living-Room Rosewood Marimba & Bubble) ──────

inline std::vector<uint8_t> synthPlazaWarm(ProceduralSound sound, int sr) {
    const PartialSpec mar = marimbaPartials();
    const double lpf = 2600.0;

    auto addWoodKnock = [&](StereoBuffer& b, double startSec, double amp, uint32_t seed) {
        NoiseParams k;
        k.startSec = startSec; k.amp = amp; k.attackSec = 0.0004; k.decaySec = 0.0024;
        k.lpStartHz = 1400.0; k.lpEndHz = 950.0; k.hpHz = 280.0; k.seed = seed;
        addNoise(b, k);
    };

    switch (sound) {
        case ProceduralSound::Move: {
            StereoBuffer b(sr, 0.062);
            addWoodKnock(b, 0.0, 0.13, 0x201u);
            NoteParams n;
            n.fStart = 392.0; n.fEnd = 523.25; n.tauPitch = 0.011;
            n.amp = 0.46; n.attackSec = 0.0018; n.decaySec = 0.018;
            n.spec = mar;
            addNote(b, n);
            return finalizeSfxWav(b, lpf);
        }
        case ProceduralSound::Select: {
            StereoBuffer b(sr, 0.185);
            addWoodKnock(b, 0.0, 0.12, 0x202u);
            addWoodKnock(b, 0.038, 0.14, 0x203u);

            NoteParams n1;
            n1.startSec = 0.0; n1.fStart = 783.99 * 0.94; n1.fEnd = 783.99; n1.tauPitch = 0.009;
            n1.amp = 0.42; n1.attackSec = 0.002; n1.decaySec = 0.044;
            n1.pan = -0.14; n1.spec = mar;
            addNote(b, n1);

            NoteParams n2 = n1;
            n2.startSec = 0.038; n2.fStart = 1174.66 * 0.94; n2.fEnd = 1174.66;
            n2.amp = 0.50; n2.decaySec = 0.062; n2.pan = 0.14; n2.haasMs = 0.6;
            addNote(b, n2);
            return finalizeSfxWav(b, lpf);
        }
        case ProceduralSound::Back: {
            StereoBuffer b(sr, 0.118);
            addWoodKnock(b, 0.0, 0.10, 0x204u);
            NoteParams n1;
            n1.startSec = 0.0; n1.fStart = 659.25 * 1.05; n1.fEnd = 659.25; n1.tauPitch = 0.011;
            n1.amp = 0.38; n1.attackSec = 0.002; n1.decaySec = 0.030;
            n1.pan = 0.10; n1.spec = mar;
            addNote(b, n1);

            NoteParams n2 = n1;
            n2.startSec = 0.028; n2.fStart = 493.88 * 1.05; n2.fEnd = 493.88;
            n2.amp = 0.36; n2.decaySec = 0.036; n2.pan = -0.10;
            addNote(b, n2);
            return finalizeSfxWav(b, 2100.0);
        }
        case ProceduralSound::Tab: {
            StereoBuffer b(sr, 0.102);
            NoiseParams puff;
            puff.amp = 0.16; puff.attackSec = 0.006; puff.decaySec = 0.020;
            puff.lpStartHz = 1100.0; puff.lpEndHz = 1400.0; puff.hpHz = 350.0; puff.seed = 0x205u;
            addNoise(b, puff);

            NoteParams n;
            n.startSec = 0.010; n.fStart = 820.0; n.fEnd = 880.0; n.tauPitch = 0.010;
            n.amp = 0.38; n.attackSec = 0.0025; n.decaySec = 0.028; n.spec = mar;
            addNote(b, n);
            return finalizeSfxWav(b, lpf);
        }
        case ProceduralSound::Folder: {
            StereoBuffer b(sr, 0.225);
            const double notes[3] = {587.33, 739.99, 880.00}; // D5 - F#5 - A5
            const double pans[3]  = {-0.20, 0.0, 0.20};
            for (int i = 0; i < 3; ++i) {
                addWoodKnock(b, i * 0.040, 0.11, 0x210u + static_cast<uint32_t>(i));
                NoteParams n;
                n.startSec = i * 0.040;
                n.fStart = (i == 2) ? (notes[i] * 0.90) : (notes[i] * 0.96);
                n.fEnd = notes[i]; n.tauPitch = 0.011;
                n.amp = 0.36 + i * 0.04; n.attackSec = 0.002; n.decaySec = 0.046 + i * 0.014;
                n.pan = pans[i]; n.haasMs = 0.6; n.spec = mar;
                addNote(b, n);
            }
            return finalizeSfxWav(b, lpf);
        }
        case ProceduralSound::OpenModal: {
            StereoBuffer b(sr, 0.205);
            const double chord[3] = {392.00, 587.33, 987.77}; // G4 + D5 + B5
            const double pans[3]  = {-0.20, 0.0, 0.20};
            for (int i = 0; i < 3; ++i) {
                NoteParams n;
                n.startSec = i * 0.018;
                n.fStart = chord[i] * 0.97; n.fEnd = chord[i]; n.tauPitch = 0.012;
                n.amp = 0.30; n.attackSec = 0.010; n.decaySec = 0.068;
                n.pan = pans[i]; n.haasMs = 0.7; n.spec = mar;
                addNote(b, n);
            }
            return finalizeSfxWav(b, lpf);
        }
        case ProceduralSound::Launch: {
            StereoBuffer b(sr, 0.500);
            // Warm G3/G4 sine pad undertone
            NoteParams pad;
            pad.startSec = 0.0; pad.fStart = 196.00; pad.fEnd = 196.00;
            pad.amp = 0.30; pad.attackSec = 0.018; pad.decaySec = 0.175;
            pad.spec.ratio[0] = 1.0; pad.spec.amp[0] = 1.0;
            pad.spec.ratio[1] = 2.0; pad.spec.amp[1] = 0.25;
            addNote(b, pad);

            // Celebratory Plaza Gmaj9 rosewood cascade: G4, B4, D5, F#5, A5
            const double chord[5] = {392.00, 493.88, 587.33, 739.99, 880.00};
            const double pans[5]  = {-0.32, -0.16, 0.0, 0.16, 0.32};
            for (int i = 0; i < 5; ++i) {
                addWoodKnock(b, i * 0.042, 0.09, 0x220u + static_cast<uint32_t>(i));
                NoteParams n;
                n.startSec = i * 0.042;
                n.fStart = chord[i] * 0.95; n.fEnd = chord[i]; n.tauPitch = 0.010;
                n.amp = 0.30; n.attackSec = 0.0025; n.decaySec = 0.115 + i * 0.015;
                n.pan = pans[i]; n.haasMs = 1.0; n.detuneR = 0.002; n.spec = mar;
                addNote(b, n);
            }
            return finalizeSfxWav(b, lpf, 1.25f);
        }
        case ProceduralSound::ToggleOn: {
            StereoBuffer b(sr, 0.090);
            addWoodKnock(b, 0.0, 0.11, 0x206u);
            NoteParams n;
            n.fStart = 440.0; n.fEnd = 783.99; n.tauPitch = 0.016;
            n.amp = 0.46; n.attackSec = 0.002; n.decaySec = 0.028; n.spec = mar;
            addNote(b, n);
            return finalizeSfxWav(b, lpf);
        }
        case ProceduralSound::ToggleOff: {
            StereoBuffer b(sr, 0.090);
            addWoodKnock(b, 0.0, 0.10, 0x207u);
            NoteParams n;
            n.fStart = 620.0; n.fEnd = 370.0; n.tauPitch = 0.016;
            n.amp = 0.42; n.attackSec = 0.002; n.decaySec = 0.026; n.spec = mar;
            addNote(b, n);
            return finalizeSfxWav(b, 2100.0);
        }
        case ProceduralSound::SliderUp: {
            StereoBuffer b(sr, 0.052);
            addWoodKnock(b, 0.0, 0.12, 0x208u);
            NoteParams n;
            n.fStart = 550.0; n.fEnd = 587.33; n.tauPitch = 0.008;
            n.amp = 0.42; n.attackSec = 0.0015; n.decaySec = 0.014; n.spec = mar;
            addNote(b, n);
            return finalizeSfxWav(b, lpf);
        }
        case ProceduralSound::SliderDown: {
            StereoBuffer b(sr, 0.052);
            addWoodKnock(b, 0.0, 0.12, 0x209u);
            NoteParams n;
            n.fStart = 520.0; n.fEnd = 493.88; n.tauPitch = 0.008;
            n.amp = 0.40; n.attackSec = 0.0015; n.decaySec = 0.014; n.spec = mar;
            addNote(b, n);
            return finalizeSfxWav(b, 2200.0);
        }
        case ProceduralSound::GiftUnwrap: {
            StereoBuffer b(sr, 0.500);
            // Warm bubbly plaza surprise: D5-F#5-A5-C#6-E6
            const double notes[5] = {587.33, 739.99, 880.00, 1108.73, 1318.51};
            const double pans[5]  = {-0.30, -0.15, 0.0, 0.15, 0.30};
            for (int i = 0; i < 5; ++i) {
                addWoodKnock(b, i * 0.046, 0.09, 0x230u + static_cast<uint32_t>(i));
                NoteParams n;
                n.startSec = i * 0.046;
                n.fStart = notes[i] * 0.94; n.fEnd = notes[i]; n.tauPitch = 0.010;
                n.amp = 0.32; n.attackSec = 0.002; n.decaySec = 0.095 + i * 0.015;
                n.pan = pans[i]; n.haasMs = 0.8; n.spec = mar;
                addNote(b, n);
            }
            return finalizeSfxWav(b, 3000.0);
        }
        case ProceduralSound::PageSkip: {
            StereoBuffer b(sr, 0.105);
            NoiseParams puff;
            puff.amp = 0.18; puff.attackSec = 0.006; puff.decaySec = 0.022;
            puff.lpStartHz = 900.0; puff.lpEndHz = 1800.0; puff.hpHz = 300.0; puff.seed = 0x20Au;
            addNoise(b, puff);

            NoteParams n;
            n.startSec = 0.012; n.fStart = 659.25; n.fEnd = 880.00; n.tauPitch = 0.014;
            n.amp = 0.38; n.attackSec = 0.002; n.decaySec = 0.028; n.spec = mar;
            addNote(b, n);
            return finalizeSfxWav(b, lpf);
        }
        case ProceduralSound::BootChime: {
            StereoBuffer b(sr, 0.700);
            // Cozy morning plaza: soft D4 sine bed + rosewood D5, A5, E6, F#6
            NoteParams pad;
            pad.startSec = 0.0; pad.fStart = 293.66; pad.fEnd = 293.66;
            pad.amp = 0.28; pad.attackSec = 0.024; pad.decaySec = 0.230;
            pad.spec.ratio[0] = 1.0; pad.spec.amp[0] = 1.0;
            pad.spec.ratio[1] = 2.0; pad.spec.amp[1] = 0.12;
            addNote(b, pad);

            const double notes[4] = {587.33, 880.00, 1318.51, 1479.98};
            const double pans[4]  = {-0.28, -0.09, 0.10, 0.28};
            for (int i = 0; i < 4; ++i) {
                addWoodKnock(b, i * 0.075, 0.08, 0x240u + static_cast<uint32_t>(i));
                NoteParams n;
                n.startSec = i * 0.075;
                n.fStart = notes[i] * 0.96; n.fEnd = notes[i]; n.tauPitch = 0.010;
                n.amp = 0.29; n.attackSec = 0.003; n.decaySec = 0.155 + i * 0.018;
                n.pan = pans[i]; n.haasMs = 1.0; n.spec = mar;
                addNote(b, n);
            }
            return finalizeSfxWav(b, lpf, 1.2f);
        }
        case ProceduralSound::Count:
        default:
            return {};
    }
}

// ── Pack 2: Pocket Crisp (3DS / DSi Snappy Kalimba & Toybox) ────────────────

inline std::vector<uint8_t> synthPocketCrisp(ProceduralSound sound, int sr) {
    const PartialSpec kal = kalimbaPartials();
    const double lpf = 5200.0;

    auto addCrispClick = [&](StereoBuffer& b, double startSec, double amp, uint32_t seed) {
        NoiseParams c;
        c.startSec = startSec; c.amp = amp; c.attackSec = 0.00025; c.decaySec = 0.0014;
        c.lpStartHz = 5600.0; c.lpEndHz = 3800.0; c.hpHz = 2200.0; c.seed = seed;
        addNoise(b, c);
    };

    switch (sound) {
        case ProceduralSound::Move: {
            StereoBuffer b(sr, 0.042);
            addCrispClick(b, 0.0, 0.20, 0x301u);
            NoteParams n;
            n.fStart = 1046.5; n.fEnd = 1244.5; n.tauPitch = 0.008;
            n.amp = 0.40; n.attackSec = 0.0008; n.decaySec = 0.012;
            n.spec = kal;
            addNote(b, n);
            return finalizeSfxWav(b, lpf);
        }
        case ProceduralSound::Select: {
            StereoBuffer b(sr, 0.148);
            addCrispClick(b, 0.0, 0.18, 0x302u);
            addCrispClick(b, 0.026, 0.16, 0x303u);

            NoteParams n1;
            n1.startSec = 0.0; n1.fStart = 1318.5; n1.fEnd = 1318.5;
            n1.amp = 0.40; n1.attackSec = 0.001; n1.decaySec = 0.032;
            n1.pan = -0.10; n1.spec = kal;
            addNote(b, n1);

            NoteParams n2 = n1;
            n2.startSec = 0.026; n2.fStart = 1975.5; n2.fEnd = 1975.5;
            n2.amp = 0.48; n2.decaySec = 0.046; n2.pan = 0.12; n2.haasMs = 0.45;
            addNote(b, n2);
            return finalizeSfxWav(b, lpf);
        }
        case ProceduralSound::Back: {
            StereoBuffer b(sr, 0.086);
            addCrispClick(b, 0.0, 0.16, 0x304u);
            NoteParams n1;
            n1.startSec = 0.0; n1.fStart = 880.0; n1.fEnd = 880.0;
            n1.amp = 0.36; n1.attackSec = 0.001; n1.decaySec = 0.022;
            n1.pan = 0.08; n1.spec = kal;
            addNote(b, n1);

            NoteParams n2 = n1;
            n2.startSec = 0.020; n2.fStart = 659.25; n2.fEnd = 659.25;
            n2.amp = 0.34; n2.decaySec = 0.026; n2.pan = -0.08;
            addNote(b, n2);
            return finalizeSfxWav(b, 3800.0);
        }
        case ProceduralSound::Tab: {
            StereoBuffer b(sr, 0.082);
            NoiseParams whoosh;
            whoosh.amp = 0.22; whoosh.attackSec = 0.004; whoosh.decaySec = 0.016;
            whoosh.lpStartHz = 1100.0; whoosh.lpEndHz = 2800.0; whoosh.hpHz = 900.0; whoosh.seed = 0x305u;
            addNoise(b, whoosh);

            NoteParams n;
            n.startSec = 0.012; n.fStart = 1567.98; n.fEnd = 1567.98;
            n.amp = 0.36; n.attackSec = 0.001; n.decaySec = 0.022; n.spec = kal;
            addNote(b, n);
            return finalizeSfxWav(b, lpf);
        }
        case ProceduralSound::Folder: {
            StereoBuffer b(sr, 0.180);
            // Toybox pop + bouncy C6-E6-G6
            NoteParams pop;
            pop.startSec = 0.0; pop.fStart = 380.0; pop.fEnd = 920.0; pop.tauPitch = 0.008;
            pop.amp = 0.32; pop.attackSec = 0.001; pop.decaySec = 0.014;
            pop.spec.ratio[0] = 1.0; pop.spec.amp[0] = 1.0;
            addNote(b, pop);

            const double notes[3] = {1046.50, 1318.51, 1567.98};
            const double pans[3]  = {-0.18, 0.0, 0.18};
            for (int i = 0; i < 3; ++i) {
                addCrispClick(b, 0.016 + i * 0.028, 0.12, 0x310u + static_cast<uint32_t>(i));
                NoteParams n;
                n.startSec = 0.016 + i * 0.028;
                n.fStart = notes[i]; n.fEnd = notes[i];
                n.amp = 0.34 + i * 0.04; n.attackSec = 0.001; n.decaySec = 0.038 + i * 0.008;
                n.pan = pans[i]; n.haasMs = 0.45; n.spec = kal;
                addNote(b, n);
            }
            return finalizeSfxWav(b, lpf);
        }
        case ProceduralSound::OpenModal: {
            StereoBuffer b(sr, 0.155);
            NoiseParams zip;
            zip.amp = 0.18; zip.attackSec = 0.004; zip.decaySec = 0.020;
            zip.lpStartHz = 1200.0; zip.lpEndHz = 3000.0; zip.hpHz = 1000.0; zip.seed = 0x306u;
            addNoise(b, zip);

            NoteParams n;
            n.startSec = 0.014; n.fStart = 1174.66; n.fEnd = 1174.66;
            n.amp = 0.42; n.attackSec = 0.0015; n.decaySec = 0.048;
            n.haasMs = 0.5; n.spec = kal;
            addNote(b, n);
            return finalizeSfxWav(b, lpf);
        }
        case ProceduralSound::Launch: {
            StereoBuffer b(sr, 0.430);
            // Punchy warm C5 body hit
            NoteParams body;
            body.startSec = 0.0; body.fStart = 523.25; body.fEnd = 523.25;
            body.amp = 0.36; body.attackSec = 0.002; body.decaySec = 0.130;
            body.spec.ratio[0] = 1.0; body.spec.amp[0] = 1.0;
            body.spec.ratio[1] = 2.0; body.spec.amp[1] = 0.18;
            addNote(b, body);

            // Sparkling handheld fanfare: C6 -> G6 -> B6 -> D7
            const double notes[4] = {1046.50, 1567.98, 1975.53, 2349.32};
            const double pans[4]  = {-0.26, -0.08, 0.10, 0.26};
            for (int i = 0; i < 4; ++i) {
                addCrispClick(b, i * 0.032, 0.12, 0x320u + static_cast<uint32_t>(i));
                NoteParams n;
                n.startSec = i * 0.032;
                n.fStart = notes[i]; n.fEnd = notes[i];
                n.amp = 0.30; n.attackSec = 0.0012; n.decaySec = 0.095 + i * 0.014;
                n.pan = pans[i]; n.haasMs = 0.65; n.detuneR = 0.0025; n.spec = kal;
                addNote(b, n);
            }
            return finalizeSfxWav(b, lpf, 1.25f);
        }
        case ProceduralSound::ToggleOn: {
            StereoBuffer b(sr, 0.068);
            addCrispClick(b, 0.0, 0.22, 0x307u);
            NoteParams n;
            n.fStart = 1046.5; n.fEnd = 1567.98; n.tauPitch = 0.012;
            n.amp = 0.42; n.attackSec = 0.001; n.decaySec = 0.020; n.spec = kal;
            addNote(b, n);
            return finalizeSfxWav(b, lpf);
        }
        case ProceduralSound::ToggleOff: {
            StereoBuffer b(sr, 0.068);
            addCrispClick(b, 0.0, 0.20, 0x308u);
            NoteParams n;
            n.fStart = 783.99; n.fEnd = 523.25; n.tauPitch = 0.012;
            n.amp = 0.38; n.attackSec = 0.001; n.decaySec = 0.019; n.spec = kal;
            addNote(b, n);
            return finalizeSfxWav(b, 3800.0);
        }
        case ProceduralSound::SliderUp: {
            StereoBuffer b(sr, 0.038);
            addCrispClick(b, 0.0, 0.20, 0x309u);
            NoteParams n;
            n.fStart = 1174.66; n.fEnd = 1244.51; n.tauPitch = 0.007;
            n.amp = 0.38; n.attackSec = 0.0008; n.decaySec = 0.010; n.spec = kal;
            addNote(b, n);
            return finalizeSfxWav(b, lpf);
        }
        case ProceduralSound::SliderDown: {
            StereoBuffer b(sr, 0.038);
            addCrispClick(b, 0.0, 0.18, 0x30Au);
            NoteParams n;
            n.fStart = 987.77; n.fEnd = 932.33; n.tauPitch = 0.007;
            n.amp = 0.36; n.attackSec = 0.0008; n.decaySec = 0.010; n.spec = kal;
            addNote(b, n);
            return finalizeSfxWav(b, 4200.0);
        }
        case ProceduralSound::GiftUnwrap: {
            StereoBuffer b(sr, 0.470);
            // Twinkling 5-note music-box sparkle: C6-E6-G6-B6-E7
            const double notes[5] = {1046.50, 1318.51, 1567.98, 1975.53, 2637.02};
            const double pans[5]  = {-0.30, -0.15, 0.0, 0.15, 0.30};
            for (int i = 0; i < 5; ++i) {
                addCrispClick(b, i * 0.042, 0.10, 0x330u + static_cast<uint32_t>(i));
                NoteParams n;
                n.startSec = i * 0.042;
                n.fStart = notes[i]; n.fEnd = notes[i];
                n.amp = 0.30; n.attackSec = 0.0012; n.decaySec = 0.088 + i * 0.014;
                n.pan = pans[i]; n.haasMs = 0.6; n.detuneR = 0.003; n.spec = kal;
                addNote(b, n);
            }
            return finalizeSfxWav(b, 6000.0);
        }
        case ProceduralSound::PageSkip: {
            StereoBuffer b(sr, 0.085);
            NoiseParams whoosh;
            whoosh.amp = 0.24; whoosh.attackSec = 0.004; whoosh.decaySec = 0.016;
            whoosh.lpStartHz = 950.0; whoosh.lpEndHz = 3200.0; whoosh.hpHz = 900.0; whoosh.seed = 0x30Bu;
            addNoise(b, whoosh);

            NoteParams n;
            n.startSec = 0.010; n.fStart = 1318.5; n.fEnd = 1760.0; n.tauPitch = 0.012;
            n.amp = 0.36; n.attackSec = 0.001; n.decaySec = 0.020; n.spec = kal;
            addNote(b, n);
            return finalizeSfxWav(b, lpf);
        }
        case ProceduralSound::BootChime: {
            StereoBuffer b(sr, 0.580);
            // Crisp cheerful 3-note handheld welcome: G5 -> D6 -> B6
            const double notes[3] = {783.99, 1174.66, 1975.53};
            const double pans[3]  = {-0.22, 0.0, 0.22};
            for (int i = 0; i < 3; ++i) {
                addCrispClick(b, i * 0.058, 0.10, 0x340u + static_cast<uint32_t>(i));
                NoteParams n;
                n.startSec = i * 0.058;
                n.fStart = notes[i]; n.fEnd = notes[i];
                n.amp = 0.34; n.attackSec = 0.002; n.decaySec = 0.140 + i * 0.025;
                n.pan = pans[i]; n.haasMs = 0.7; n.detuneR = 0.003; n.spec = kal;
                addNote(b, n);
            }
            return finalizeSfxWav(b, lpf, 1.2f);
        }
        case ProceduralSound::Count:
        default:
            return {};
    }
}

// ── Pack 3: Wii Minimal (Serene Living-Room Bell & Gentle Air) ──────────────

inline std::vector<uint8_t> synthWiiMinimal(ProceduralSound sound, int sr) {
    const PartialSpec bell = wiiBellPartials();
    const double lpf = 2200.0;

    switch (sound) {
        case ProceduralSound::Move: {
            StereoBuffer b(sr, 0.068);
            NoiseParams breath;
            breath.amp = 0.08; breath.attackSec = 0.004; breath.decaySec = 0.014;
            breath.lpStartHz = 900.0; breath.lpEndHz = 700.0; breath.hpHz = 200.0; breath.seed = 0x401u;
            addNoise(b, breath);

            NoteParams n;
            n.fStart = 528.0; n.fEnd = 528.0;
            n.amp = 0.36; n.attackSec = 0.005; n.decaySec = 0.020;
            n.spec = bell;
            addNote(b, n);
            return finalizeSfxWav(b, lpf);
        }
        case ProceduralSound::Select: {
            StereoBuffer b(sr, 0.215);
            NoteParams n1;
            n1.startSec = 0.0; n1.fStart = 698.46; n1.fEnd = 698.46; // F5
            n1.amp = 0.36; n1.attackSec = 0.006; n1.decaySec = 0.056;
            n1.pan = -0.14; n1.spec = bell;
            addNote(b, n1);

            NoteParams n2 = n1;
            n2.startSec = 0.045; n2.fStart = 1046.50; n2.fEnd = 1046.50; // C6
            n2.amp = 0.42; n2.decaySec = 0.072; n2.pan = 0.14; n2.haasMs = 0.7;
            addNote(b, n2);
            return finalizeSfxWav(b, lpf);
        }
        case ProceduralSound::Back: {
            StereoBuffer b(sr, 0.140);
            NoteParams n1;
            n1.startSec = 0.0; n1.fStart = 523.25; n1.fEnd = 523.25; // C5
            n1.amp = 0.32; n1.attackSec = 0.006; n1.decaySec = 0.036;
            n1.pan = 0.10; n1.spec = bell;
            addNote(b, n1);

            NoteParams n2 = n1;
            n2.startSec = 0.032; n2.fStart = 392.00; n2.fEnd = 392.00; // G4
            n2.amp = 0.34; n2.decaySec = 0.044; n2.pan = -0.10;
            addNote(b, n2);
            return finalizeSfxWav(b, 1800.0);
        }
        case ProceduralSound::Tab: {
            StereoBuffer b(sr, 0.125);
            NoiseParams breeze;
            breeze.amp = 0.12; breeze.attackSec = 0.010; breeze.decaySec = 0.030;
            breeze.lpStartHz = 1100.0; breeze.lpEndHz = 1500.0; breeze.hpHz = 350.0; breeze.seed = 0x402u;
            addNoise(b, breeze);

            NoteParams n;
            n.startSec = 0.014; n.fStart = 880.0; n.fEnd = 880.0;
            n.amp = 0.32; n.attackSec = 0.007; n.decaySec = 0.036; n.spec = bell;
            addNote(b, n);
            return finalizeSfxWav(b, lpf);
        }
        case ProceduralSound::Folder: {
            StereoBuffer b(sr, 0.245);
            const double notes[3] = {698.46, 783.99, 1046.50}; // F5, G5, C6 (Fadd9)
            const double pans[3]  = {-0.22, 0.0, 0.22};
            for (int i = 0; i < 3; ++i) {
                NoteParams n;
                n.startSec = i * 0.042;
                n.fStart = notes[i]; n.fEnd = notes[i];
                n.amp = 0.30 + i * 0.03; n.attackSec = 0.008; n.decaySec = 0.064 + i * 0.014;
                n.pan = pans[i]; n.haasMs = 0.8; n.spec = bell;
                addNote(b, n);
            }
            return finalizeSfxWav(b, lpf);
        }
        case ProceduralSound::OpenModal: {
            StereoBuffer b(sr, 0.225);
            NoteParams n1;
            n1.startSec = 0.0; n1.fStart = 523.25; n1.fEnd = 523.25;
            n1.amp = 0.32; n1.attackSec = 0.014; n1.decaySec = 0.070;
            n1.pan = -0.16; n1.spec = bell;
            addNote(b, n1);

            NoteParams n2 = n1;
            n2.startSec = 0.030; n2.fStart = 783.99; n2.fEnd = 783.99;
            n2.amp = 0.36; n2.decaySec = 0.078; n2.pan = 0.16; n2.haasMs = 0.8;
            addNote(b, n2);
            return finalizeSfxWav(b, lpf);
        }
        case ProceduralSound::Launch: {
            StereoBuffer b(sr, 0.540);
            // Serene Fmaj7 living-room bloom: F4, C5, A5, E6
            const double notes[4] = {349.23, 523.25, 880.00, 1318.51};
            const double pans[4]  = {-0.30, -0.10, 0.10, 0.30};
            for (int i = 0; i < 4; ++i) {
                NoteParams n;
                n.startSec = i * 0.045;
                n.fStart = notes[i]; n.fEnd = notes[i];
                n.amp = 0.28; n.attackSec = 0.020; n.decaySec = 0.155 + i * 0.018;
                n.pan = pans[i]; n.haasMs = 1.0; n.detuneR = 0.002; n.spec = bell;
                addNote(b, n);
            }
            return finalizeSfxWav(b, lpf, 1.15f);
        }
        case ProceduralSound::ToggleOn: {
            StereoBuffer b(sr, 0.098);
            NoteParams n;
            n.fStart = 587.33; n.fEnd = 783.99; n.tauPitch = 0.018;
            n.amp = 0.38; n.attackSec = 0.006; n.decaySec = 0.032; n.spec = bell;
            addNote(b, n);
            return finalizeSfxWav(b, lpf);
        }
        case ProceduralSound::ToggleOff: {
            StereoBuffer b(sr, 0.098);
            NoteParams n;
            n.fStart = 659.25; n.fEnd = 493.88; n.tauPitch = 0.018;
            n.amp = 0.36; n.attackSec = 0.006; n.decaySec = 0.032; n.spec = bell;
            addNote(b, n);
            return finalizeSfxWav(b, 1900.0);
        }
        case ProceduralSound::SliderUp: {
            StereoBuffer b(sr, 0.056);
            NoteParams n;
            n.fStart = 659.25; n.fEnd = 698.46; n.tauPitch = 0.012;
            n.amp = 0.34; n.attackSec = 0.005; n.decaySec = 0.016; n.spec = bell;
            addNote(b, n);
            return finalizeSfxWav(b, lpf);
        }
        case ProceduralSound::SliderDown: {
            StereoBuffer b(sr, 0.056);
            NoteParams n;
            n.fStart = 587.33; n.fEnd = 523.25; n.tauPitch = 0.012;
            n.amp = 0.32; n.attackSec = 0.005; n.decaySec = 0.016; n.spec = bell;
            addNote(b, n);
            return finalizeSfxWav(b, 1900.0);
        }
        case ProceduralSound::GiftUnwrap: {
            StereoBuffer b(sr, 0.540);
            const double notes[4] = {523.25, 783.99, 987.77, 1318.51}; // C5-G5-B5-E6
            const double pans[4]  = {-0.26, -0.09, 0.09, 0.26};
            for (int i = 0; i < 4; ++i) {
                NoteParams n;
                n.startSec = i * 0.060;
                n.fStart = notes[i]; n.fEnd = notes[i];
                n.amp = 0.29; n.attackSec = 0.012; n.decaySec = 0.125 + i * 0.015;
                n.pan = pans[i]; n.haasMs = 0.9; n.spec = bell;
                addNote(b, n);
            }
            return finalizeSfxWav(b, 2500.0);
        }
        case ProceduralSound::PageSkip: {
            StereoBuffer b(sr, 0.120);
            NoiseParams breeze;
            breeze.amp = 0.14; breeze.attackSec = 0.010; breeze.decaySec = 0.028;
            breeze.lpStartHz = 900.0; breeze.lpEndHz = 1600.0; breeze.hpHz = 300.0; breeze.seed = 0x403u;
            addNoise(b, breeze);

            NoteParams n;
            n.startSec = 0.016; n.fStart = 698.46; n.fEnd = 880.0; n.tauPitch = 0.016;
            n.amp = 0.30; n.attackSec = 0.007; n.decaySec = 0.034; n.spec = bell;
            addNote(b, n);
            return finalizeSfxWav(b, lpf);
        }
        case ProceduralSound::BootChime: {
            StereoBuffer b(sr, 0.760);
            // Zen living-room Cadd9 swell: C4, G4, D5, E5
            const double notes[4] = {261.63, 392.00, 587.33, 659.25};
            const double pans[4]  = {-0.28, -0.10, 0.10, 0.28};
            for (int i = 0; i < 4; ++i) {
                NoteParams n;
                n.startSec = i * 0.080;
                n.fStart = notes[i]; n.fEnd = notes[i];
                n.amp = 0.27; n.attackSec = 0.026; n.decaySec = 0.215 + i * 0.020;
                n.pan = pans[i]; n.haasMs = 1.1; n.detuneR = 0.002; n.spec = bell;
                addNote(b, n);
            }
            return finalizeSfxWav(b, lpf, 1.15f);
        }
        case ProceduralSound::Count:
        default:
            return {};
    }
}

// Fast phasor-recurrence warm Rhodes/bell chord voice with exact circular wrap-around
inline bool addAmbientChordVoice(StereoBuffer& buf, double startSec, double freqHz,
                                 double amp, double attackSec, double sustainSec,
                                 double releaseSec, double pan, double detuneR,
                                 const std::atomic<bool>* cancel = nullptr) {
    const double sr = static_cast<double>(buf.sr);
    const double invSr = 1.0 / sr;
    const size_t startIdx = static_cast<size_t>(std::llround(startSec * sr));
    const double totalDur = attackSec + sustainSec + releaseSec;
    const size_t len = static_cast<size_t>(std::ceil(totalDur * sr));

    const double panAngle = (static_cast<double>(clampf(static_cast<float>(pan), -1.0f, 1.0f)) + 1.0) * (kPi * 0.25);
    const double gL = std::cos(panAngle) * amp;
    const double gR = std::sin(panAngle) * amp;

    // Complex phasor steps for 1st, 2nd, 3rd harmonic (L & slightly detuned R)
    const double w1L = kTwoPi * freqHz * invSr;
    const double w1R = kTwoPi * freqHz * (1.0 + detuneR) * invSr;
    const double c1L = std::cos(w1L), s1L = std::sin(w1L);
    const double c1R = std::cos(w1R), s1R = std::sin(w1R);
    const double c2L = std::cos(2.0 * w1L), s2L = std::sin(2.0 * w1L);
    const double c2R = std::cos(2.0 * w1R), s2R = std::sin(2.0 * w1R);
    const double c3L = std::cos(3.0 * w1L), s3L = std::sin(3.0 * w1L);
    const double c3R = std::cos(3.0 * w1R), s3R = std::sin(3.0 * w1R);

    double r1L = 1.0, i1L = 0.0, r1R = 1.0, i1R = 0.0;
    double r2L = 1.0, i2L = 0.0, r2R = 1.0, i2R = 0.0;
    double r3L = 1.0, i3L = 0.0, r3R = 1.0, i3R = 0.0;

    const double h2Decay = std::exp(-invSr / 1.35);
    const double h3Decay = std::exp(-invSr / 0.55);
    double h2Env = 0.17;
    double h3Env = 0.045;

    const double invAtk = (attackSec > 1e-4) ? (1.0 / attackSec) : 10000.0;
    const double invRel = (releaseSec > 1e-4) ? (1.0 / releaseSec) : 10000.0;
    const double relStart = attackSec + sustainSec;

    for (size_t i = 0; i < len; ++i) {
        const double t = static_cast<double>(i) * invSr;
        double env = 1.0;
        if (t < attackSec) {
            // Smooth raised-cosine fade-in
            env = 0.5 * (1.0 - std::cos(kPi * t * invAtk));
        } else if (t > relStart) {
            const double u = (t - relStart) * invRel;
            env = (u < 1.0) ? (0.5 * (1.0 + std::cos(kPi * u))) : 0.0;
        }

        const double vL = (i1L + h2Env * i2L + h3Env * i3L) * env;
        const double vR = (i1R + h2Env * i2R + h3Env * i3R) * env;
        buf.addWrap(startIdx + i, static_cast<float>(vL * gL), static_cast<float>(vR * gR));

        // Advance phasors
        double nr, ni;
        nr = r1L * c1L - i1L * s1L; ni = r1L * s1L + i1L * c1L; r1L = nr; i1L = ni;
        nr = r1R * c1R - i1R * s1R; ni = r1R * s1R + i1R * c1R; r1R = nr; i1R = ni;
        nr = r2L * c2L - i2L * s2L; ni = r2L * s2L + i2L * c2L; r2L = nr; i2L = ni;
        nr = r2R * c2R - i2R * s2R; ni = r2R * s2R + i2R * c2R; r2R = nr; i2R = ni;
        nr = r3L * c3L - i3L * s3L; ni = r3L * s3L + i3L * c3L; r3L = nr; i3L = ni;
        nr = r3R * c3R - i3R * s3R; ni = r3R * s3R + i3R * c3R; r3R = nr; i3R = ni;

        h2Env *= h2Decay;
        h3Env *= h3Decay;

        // Re-normalize phasors & check cancel every 1024 samples
        if ((i & 1023u) == 1023u) {
            if (cancel && cancel->load(std::memory_order_relaxed)) return false;
            auto renorm = [](double& re, double& im) {
                const double inv = 1.0 / std::sqrt(re * re + im * im);
                re *= inv; im *= inv;
            };
            renorm(r1L, i1L); renorm(r1R, i1R);
            renorm(r2L, i2L); renorm(r2R, i2R);
            renorm(r3L, i3L); renorm(r3R, i3R);
        }
    }
    return true;
}

} // namespace detail::sfx

// Synthesizes a valid 44-byte RIFF/WAVE + stereo 16-bit PCM buffer ready for
// Mix_LoadWAV_RW(SDL_RWFromConstMem(buf.data(), static_cast<int>(buf.size())), 1).
// Returns empty vector for SfxPack::ClassicRomfs or invalid sound IDs.
inline std::vector<uint8_t> synthesizeSfxWav(SfxPack pack, ProceduralSound sound, int sampleRate = 48000) {
    if (pack == SfxPack::ClassicRomfs) return {};
    const int sid = static_cast<int>(sound);
    if (sid < 0 || sid >= static_cast<int>(ProceduralSound::Count)) return {};
    const int sr = detail::sfx::clampi(sampleRate, 8000, 96000);

    switch (pack) {
        case SfxPack::ChrysalisGlass: return detail::sfx::synthChrysalisGlass(sound, sr);
        case SfxPack::PlazaWarm:      return detail::sfx::synthPlazaWarm(sound, sr);
        case SfxPack::PocketCrisp:    return detail::sfx::synthPocketCrisp(sound, sr);
        case SfxPack::WiiMinimal:     return detail::sfx::synthWiiMinimal(sound, sr);
        case SfxPack::ClassicRomfs:
        default:                      return {};
    }
}

// Synthesizes a mathematically seamless 16-second stereo 16-bit WAV ambient menu pad loop:
// - Daytime (nightVoicing == false): Sunny Plaza Fmaj9 -> Em7/G6 -> Am9 -> Cmaj9 + celesta droplets
// - Nighttime (nightVoicing == true): Starlight Lounge Dm9 -> Bbmaj9 -> Gm9 -> A7sus4 + soft bell droplets
// Uses circular wrap-around rendering + exact integer-cycle LFO + 2-pass filter priming for ZERO seam click.
inline std::vector<uint8_t> synthesizeCozyAmbientBgmWav(bool nightVoicing, int sampleRate,
                                                        const std::atomic<bool>& cancel) {
    using namespace detail::sfx;

    if (cancel.load(std::memory_order_relaxed)) return {};
    const int sr = clampi(sampleRate, 11025, 48000);
    constexpr double kLoopSec = 16.0;
    StereoBuffer buf(sr, kLoopSec);
    if (buf.frames == 0) return {};

    // 4 bars x 4.0s = 16.0s progression (5 voices per bar: root bass + 4-note extended voicing)
    const double dayChords[4][5] = {
        {174.61, 261.63, 329.63, 392.00, 440.00}, // Fmaj9  (F3 C4 E4 G4 A4)
        {164.81, 246.94, 293.66, 392.00, 440.00}, // Em7/11 (E3 B3 D4 G4 A4)
        {220.00, 329.63, 392.00, 493.88, 523.25}, // Am9    (A3 E4 G4 B4 C5)
        {130.81, 196.00, 293.66, 329.63, 493.88}, // Cmaj9  (C3 G3 D4 E4 B4)
    };
    const double nightChords[4][5] = {
        {146.83, 220.00, 261.63, 329.63, 349.23}, // Dm9    (D3 A3 C4 E4 F4)
        {116.54, 174.61, 220.00, 261.63, 293.66}, // Bbmaj9 (Bb2 F3 A3 C4 D4)
        {98.00,  146.83, 174.61, 220.00, 233.08}, // Gm9    (G2 D3 F3 A3 Bb3)
        {110.00, 164.81, 196.00, 261.63, 293.66}, // A7sus4 (A2 E3 G3 C4 D4)
    };

    const double (*chords)[5] = nightVoicing ? nightChords : dayChords;
    const double voiceAmps[5] = {0.145, 0.095, 0.090, 0.085, 0.075};
    const double voicePans[5] = {0.0, -0.32, 0.24, -0.18, 0.34};
    const double voiceDet[5]  = {0.0008, 0.0018, -0.0016, 0.0022, -0.0020};

    for (int bar = 0; bar < 4; ++bar) {
        const double barStart = bar * 4.0;
        for (int v = 0; v < 5; ++v) {
            if (cancel.load(std::memory_order_relaxed)) return {};
            if (!addAmbientChordVoice(
                    buf,
                    barStart + v * 0.06,               // Gentle rolled electric-piano stagger
                    chords[bar][v],
                    voiceAmps[v],
                    nightVoicing ? 0.72 : 0.55,        // Soft cushiony attack
                    2.55,                              // Lush sustain across bar
                    2.10,                              // Overlaps warmly into next bar (wraps at 16s!)
                    voicePans[v],
                    voiceDet[v],
                    &cancel)) {
                return {};
            }
        }
    }

    // Sparse delicate pentatonic celesta / marimba droplets (airy, never busy)
    struct Droplet { double t; double hz; double pan; };
    const Droplet dayDrops[8] = {
        {1.25, 659.25, -0.34}, // E5
        {2.75, 783.99,  0.30}, // G5
        {5.50, 880.00, -0.26}, // A5
        {7.00, 587.33,  0.32}, // D5
        {9.75, 1046.5, -0.30}, // C6
        {11.0, 987.77,  0.28}, // B5
        {13.5, 783.99, -0.24}, // G5
        {14.8, 659.25,  0.34}, // E5
    };
    const Droplet nightDrops[8] = {
        {1.50, 587.33, -0.32}, // D5
        {3.10, 698.46,  0.28}, // F5
        {5.75, 880.00, -0.26}, // A5
        {7.25, 523.25,  0.34}, // C5
        {9.50, 659.25, -0.30}, // E5
        {11.2, 587.33,  0.24}, // D5
        {13.6, 698.46, -0.28}, // F5
        {15.1, 440.00,  0.30}, // A4 (tail wraps seamlessly across 16s->0s!)
    };

    const Droplet* drops = nightVoicing ? nightDrops : dayDrops;
    const PartialSpec dropSpec = nightVoicing ? wiiBellPartials() : glassPartials();
    for (int i = 0; i < 8; ++i) {
        if (cancel.load(std::memory_order_relaxed)) return {};
        NoteParams n;
        n.startSec  = drops[i].t;
        n.fStart    = drops[i].hz;
        n.fEnd      = drops[i].hz;
        n.amp       = nightVoicing ? 0.068 : 0.075;
        n.attackSec = nightVoicing ? 0.016 : 0.009;
        n.decaySec  = nightVoicing ? 0.42  : 0.34;
        n.pan       = drops[i].pan;
        n.haasMs    = 0.9;
        n.detuneR   = 0.002;
        n.spec      = dropSpec;
        addNote(buf, n, /*wrap=*/true);
    }

    if (cancel.load(std::memory_order_relaxed)) return {};

    // Exact integer-cycle quadrature stereo tremolo (seamless LFO phase at i=0 and i=N)
    const double lfoCycles = nightVoicing ? 4.0 : 5.0; // 0.25 Hz night / 0.3125 Hz day
    const double lfoDepth  = nightVoicing ? 0.12 : 0.14;
    const double lpfHz     = nightVoicing ? 1050.0 : 1450.0;
    const double invSr     = 1.0 / static_cast<double>(buf.sr);
    const double lpAlpha   = 1.0 - std::exp(-kTwoPi * lpfHz * invSr);
    const double invN      = 1.0 / static_cast<double>(buf.frames);

    // 2-pass filter + DC-blocker priming so steady-state memory at i=0 matches i=N-1 exactly!
    double lpL = 0.0, lpR = 0.0;
    double dcInL = 0.0, dcOutL = 0.0;
    double dcInR = 0.0, dcOutR = 0.0;

    std::vector<uint8_t> wav = allocateWavBuffer(buf.sr, buf.frames);
    uint8_t* pcm = wav.data() + 44u;
    constexpr float kDrive = 1.10f;
    const float invTanhDrive = 1.0f / std::tanh(kDrive);

    const double lfoW   = kTwoPi * lfoCycles * invN;
    const double lfoCos = std::cos(lfoW);
    const double lfoSin = std::sin(lfoW);

    for (int pass = 0; pass < 2; ++pass) {
        double lfoRe = 1.0, lfoIm = 0.0; // cos(ph), sin(ph) — zero per-sample trig!
        for (size_t i = 0; i < buf.frames; ++i) {
            const double modL = 1.0 + lfoDepth * lfoIm;
            const double modR = 1.0 + lfoDepth * lfoRe;

            const double inL = static_cast<double>(buf.left[i])  * modL;
            const double inR = static_cast<double>(buf.right[i]) * modR;

            lpL += lpAlpha * (inL - lpL);
            lpR += lpAlpha * (inR - lpR);

            dcOutL = lpL - dcInL + 0.9985 * dcOutL;
            dcInL = lpL;
            dcOutR = lpR - dcInR + 0.9985 * dcOutR;
            dcInR = lpR;

            if (pass == 1) {
                const float sL = std::tanh(static_cast<float>(dcOutL) * kDrive) * invTanhDrive;
                const float sR = std::tanh(static_cast<float>(dcOutR) * kDrive) * invTanhDrive;
                const int16_t qL = static_cast<int16_t>(std::lround(clampf(sL, -0.95f, 0.95f) * 32767.0f));
                const int16_t qR = static_cast<int16_t>(std::lround(clampf(sR, -0.95f, 0.95f) * 32767.0f));
                writeLe16(pcm + i * 4u + 0u, static_cast<uint16_t>(qL));
                writeLe16(pcm + i * 4u + 2u, static_cast<uint16_t>(qR));
            }

            const double nRe = lfoRe * lfoCos - lfoIm * lfoSin;
            const double nIm = lfoRe * lfoSin + lfoIm * lfoCos;
            lfoRe = nRe;
            lfoIm = nIm;
            if ((i & 4095u) == 4095u) {
                if (cancel.load(std::memory_order_relaxed)) return {};
                const double inv = 1.0 / std::sqrt(lfoRe * lfoRe + lfoIm * lfoIm);
                lfoRe *= inv; lfoIm *= inv;
            }
        }
    }

    return wav;
}

inline std::vector<uint8_t> synthesizeCozyAmbientBgmWav(bool nightVoicing, int sampleRate = 24000) {
    static const std::atomic<bool> kNeverCancel{false};
    return synthesizeCozyAmbientBgmWav(nightVoicing, sampleRate, kNeverCancel);
}

// ═════════════════════════════════════════════════════════════════════════════
// Clean-Room Main-Console Folder Signature Chimes (Hover = short cue, Enter = chord/jingle)
// Used automatically as zero-file fallback when no custom SD file exists in
// sdmc:/switch/ChrysalisNX/sounds/consoles/{hover,enter}/<slug>.(wav|ogg|mp3|flac).
// ═════════════════════════════════════════════════════════════════════════════
inline std::vector<uint8_t> synthesizeConsoleChimeWav(const std::string& slug,
                                                      bool isEnter,
                                                      int sampleRate = 48000) {
    using namespace detail::sfx;
    const int sr = (sampleRate >= 22050 && sampleRate <= 48000) ? sampleRate : 48000;

    // Harmonic templates tuned to iconic hardware eras (100% original clean-room synthesis)
    constexpr PartialSpec kBell      = {{1.0, 2.0, 3.0, 4.02}, {1.0, 0.36, 0.14, 0.06}, 1.55};
    constexpr PartialSpec kCrystal   = {{1.0, 2.0, 2.99, 5.01}, {1.0, 0.42, 0.20, 0.10}, 1.35};
    constexpr PartialSpec kMarimba   = {{1.0, 3.98, 0.0, 0.0}, {1.0, 0.18, 0.0, 0.0}, 2.10};
    constexpr PartialSpec kSquare8   = {{1.0, 3.0, 5.0, 7.0}, {1.0, 0.33, 0.20, 0.12}, 0.85};
    constexpr PartialSpec kFmBell    = {{1.0, 2.0, 3.5, 5.0}, {1.0, 0.44, 0.22, 0.10}, 1.40};
    constexpr PartialSpec kWarmPad   = {{1.0, 2.0, 3.0, 0.0}, {1.0, 0.28, 0.10, 0.0}, 1.85};

    auto addTone = [&](StereoBuffer& b, double st, double f0, double f1, double tauP,
                       double amp, double atk, double dec, double pan, const PartialSpec& sp) {
        NoteParams n{};
        n.startSec  = st;
        n.fStart    = f0;
        n.fEnd      = f1;
        n.tauPitch  = tauP;
        n.amp       = amp;
        n.attackSec = atk;
        n.decaySec  = dec;
        n.pan       = pan;
        n.haasMs    = 0.55;
        n.detuneR   = 0.0022;
        n.spec      = sp;
        addNote(b, n);
    };

    if (slug == "switch") {
        // Tactile dual Joy-Con slide-snap click!
        StereoBuffer buf(sr, isEnter ? 0.28 : 0.18);
        NoiseParams c1{};
        c1.startSec = 0.002; c1.amp = 0.38; c1.attackSec = 0.0005; c1.decaySec = 0.009;
        c1.hpHz = 1200.0; c1.lpStartHz = 6500.0; c1.lpEndHz = 2600.0; c1.pan = -0.18; c1.seed = 0x5117C401u;
        addNoise(buf, c1);
        addTone(buf, 0.002, 520.0, 310.0, 0.012, 0.34, 0.0006, 0.018, -0.18, kMarimba);
        if (isEnter) {
            NoiseParams c2 = c1;
            c2.startSec = 0.088; c2.amp = 0.44; c2.hpHz = 1800.0; c2.lpStartHz = 8200.0; c2.pan = 0.18; c2.seed = 0x5117C402u;
            addNoise(buf, c2);
            addTone(buf, 0.088, 920.0, 640.0, 0.010, 0.38, 0.0006, 0.032, 0.18, kMarimba);
        }
        return finalizeSfxWav(buf, 11000.0, 1.10f);
    }

    if (slug == "hb") {
        // Cozy bubbly Homebrew pop + gentle ascending chime
        StereoBuffer buf(sr, isEnter ? 0.42 : 0.22);
        addTone(buf, 0.004, 340.0, 690.0, 0.022, 0.32, 0.002, 0.045, -0.10, kMarimba);
        if (isEnter) {
            addTone(buf, 0.075, 523.25, 880.0, 0.026, 0.28, 0.002, 0.065, 0.12, kBell);
            addTone(buf, 0.155, 1046.5, 1046.5, 0.0, 0.24, 0.003, 0.110, 0.0, kBell);
        }
        return finalizeSfxWav(buf, 8600.0, 1.08f);
    }

    if (slug == "gb" || slug == "gbc") {
        // Crisp retro handheld square-wave ping -> classic bright two-note octave ding
        const bool isColor = (slug == "gbc");
        StereoBuffer buf(sr, isEnter ? 0.46 : 0.22);
        const double f1 = isColor ? 1046.50 : 987.77;
        addTone(buf, 0.004, f1, f1, 0.0, 0.24, 0.001, isEnter ? 0.065 : 0.055, 0.0, kSquare8);
        if (isEnter) {
            addTone(buf, 0.082, f1 * 2.0, f1 * 2.0, 0.0, 0.28, 0.001, 0.165, 0.0, kSquare8);
            if (isColor) {
                addTone(buf, 0.082, f1 * 1.5, f1 * 1.5, 0.0, 0.16, 0.002, 0.140, 0.14, kBell);
            }
        }
        return finalizeSfxWav(buf, 6400.0, 1.05f);
    }

    if (slug == "gba") {
        // Sparkling handheld glassy chime
        StereoBuffer buf(sr, isEnter ? 0.50 : 0.24);
        addTone(buf, 0.004, 1174.66, 1174.66, 0.0, 0.28, 0.0015, 0.075, -0.08, kCrystal);
        if (isEnter) {
            addTone(buf, 0.072, 1567.98, 1567.98, 0.0, 0.30, 0.0015, 0.175, 0.08, kCrystal);
            addTone(buf, 0.076, 783.99,  783.99,  0.0, 0.18, 0.004,  0.160, 0.0,  kWarmPad);
        }
        return finalizeSfxWav(buf, 9800.0, 1.08f);
    }

    if (slug == "nds") {
        // Crisp Nintendo DS dual-tone glass ping
        StereoBuffer buf(sr, isEnter ? 0.48 : 0.24);
        addTone(buf, 0.004, 880.0, 880.0, 0.0, 0.28, 0.0015, 0.075, -0.14, kBell);
        if (isEnter) {
            addTone(buf, 0.085, 1318.51, 1318.51, 0.0, 0.30, 0.0015, 0.165, 0.14, kBell);
            addTone(buf, 0.165, 1760.0,  1760.0,  0.0, 0.20, 0.002,  0.130, 0.0,  kCrystal);
        }
        return finalizeSfxWav(buf, 9400.0, 1.06f);
    }

    if (slug == "3ds") {
        // Shimmering 3DS banner bloom triad
        StereoBuffer buf(sr, isEnter ? 0.54 : 0.26);
        addTone(buf, 0.004, 659.25, 659.25, 0.0, 0.26, 0.002, 0.085, -0.16, kCrystal);
        if (isEnter) {
            addTone(buf, 0.055, 830.61, 830.61, 0.0, 0.26, 0.002, 0.110, 0.0,  kCrystal);
            addTone(buf, 0.110, 987.77, 987.77, 0.0, 0.28, 0.002, 0.155, 0.16, kCrystal);
            addTone(buf, 0.165, 1318.5, 1318.5, 0.0, 0.24, 0.003, 0.165, 0.0,  kBell);
        }
        return finalizeSfxWav(buf, 10200.0, 1.08f);
    }

    if (slug == "gc") {
        // Bouncy tactile wooden/glass cube percussion sequence
        StereoBuffer buf(sr, isEnter ? 0.54 : 0.22);
        addTone(buf, 0.004, 587.33, 587.33, 0.0, 0.32, 0.001, 0.048, -0.20, kMarimba);
        if (isEnter) {
            addTone(buf, 0.075, 659.25, 659.25, 0.0, 0.30, 0.001, 0.048, -0.06, kMarimba);
            addTone(buf, 0.145, 783.99, 783.99, 0.0, 0.32, 0.001, 0.052,  0.10, kMarimba);
            addTone(buf, 0.225, 1174.66,1174.66,0.0, 0.34, 0.001, 0.140,  0.20, kBell);
            addTone(buf, 0.225, 293.66, 293.66, 0.0, 0.24, 0.002, 0.135,  0.0,  kWarmPad);
        }
        return finalizeSfxWav(buf, 8800.0, 1.10f);
    }

    if (slug == "wii") {
        // Breezy, airy Wii Channel porcelain bell chime
        StereoBuffer buf(sr, isEnter ? 0.56 : 0.26);
        addTone(buf, 0.004, 783.99, 783.99, 0.0, 0.26, 0.003, 0.105, -0.10, kBell);
        if (isEnter) {
            addTone(buf, 0.080, 987.77, 987.77, 0.0, 0.26, 0.003, 0.125, 0.10, kBell);
            addTone(buf, 0.165, 1174.66,1174.66,0.0, 0.28, 0.004, 0.175, 0.0,  kCrystal);
            addTone(buf, 0.165, 587.33, 587.33, 0.0, 0.16, 0.008, 0.180, 0.0,  kWarmPad);
        }
        return finalizeSfxWav(buf, 9200.0, 1.05f);
    }

    if (slug == "nes" || slug == "snes" || slug == "n64") {
        StereoBuffer buf(sr, isEnter ? 0.48 : 0.22);
        const PartialSpec& sp = (slug == "nes") ? kSquare8 : (slug == "snes" ? kBell : kMarimba);
        const double root = (slug == "nes") ? 523.25 : (slug == "snes" ? 587.33 : 440.0);
        addTone(buf, 0.004, root, root, 0.0, 0.26, 0.0015, 0.060, -0.12, sp);
        if (isEnter) {
            addTone(buf, 0.072, root * 1.25, root * 1.25, 0.0, 0.26, 0.0015, 0.070, 0.0, sp);
            addTone(buf, 0.144, root * 1.50, root * 1.50, 0.0, 0.28, 0.0015, 0.095, 0.12, sp);
            addTone(buf, 0.215, root * 2.00, root * 2.00, 0.0, 0.26, 0.002,  0.130, 0.0,  sp);
        }
        return finalizeSfxWav(buf, (slug == "nes") ? 6200.0 : 8800.0, 1.08f);
    }

    if (slug == "psx" || slug == "ps2" || slug == "psp") {
        // Atmospheric Sony crystalline ambient swell
        StereoBuffer buf(sr, isEnter ? 0.62 : 0.26);
        const double base = (slug == "ps2") ? 220.0 : (slug == "psx" ? 261.63 : 329.63);
        addTone(buf, 0.004, base * 2.0, base * 2.0, 0.0, 0.24, 0.006, 0.095, -0.14, kCrystal);
        if (isEnter) {
            addTone(buf, 0.015, base,        base,        0.0, 0.26, 0.028, 0.240,  0.0,  kWarmPad);
            addTone(buf, 0.035, base * 1.5,  base * 1.5,  0.0, 0.22, 0.024, 0.220, -0.22, kCrystal);
            addTone(buf, 0.060, base * 2.25, base * 2.25, 0.0, 0.20, 0.020, 0.210,  0.22, kCrystal);
        }
        return finalizeSfxWav(buf, 9600.0, 1.06f);
    }

    if (slug == "dreamcast" || slug == "genesis" || slug == "saturn") {
        // Sega watery swirl (Dreamcast) / punchy FM-bell (Genesis/Saturn)
        StereoBuffer buf(sr, isEnter ? 0.54 : 0.24);
        if (slug == "dreamcast") {
            addTone(buf, 0.004, 493.88, 783.99, 0.045, 0.28, 0.004, 0.085, -0.15, kCrystal);
            if (isEnter) {
                addTone(buf, 0.085, 783.99, 1046.5, 0.040, 0.28, 0.004, 0.145, 0.15, kCrystal);
                addTone(buf, 0.180, 1318.5, 1318.5, 0.0,   0.26, 0.005, 0.175, 0.0,  kBell);
            }
        } else {
            const double f0 = (slug == "genesis") ? 440.0 : 523.25;
            addTone(buf, 0.004, f0, f0, 0.0, 0.28, 0.0015, 0.080, -0.12, kFmBell);
            if (isEnter) {
                addTone(buf, 0.095, f0 * 1.25, f0 * 1.25, 0.0, 0.28, 0.002, 0.150,  0.12, kFmBell);
                addTone(buf, 0.095, f0 * 1.50, f0 * 1.50, 0.0, 0.22, 0.003, 0.155, -0.12, kFmBell);
            }
        }
        return finalizeSfxWav(buf, 9200.0, 1.08f);
    }

    return {};
}

// ═════════════════════════════════════════════════════════════════════════════
// Clean-Room Retro Nintendo OOBE Setup Loop (Wii U / 3DS / DSi Shop vibe!)
// 16-second seamless wrapped stereo loop: warm Rhodes maj9 chords, bouncy
// marimba pulse, and delicate celesta melody. 100% original synthesis.
// ═════════════════════════════════════════════════════════════════════════════
inline std::vector<uint8_t> synthesizeSetupBgmWav(int sampleRate,
                                                  const std::atomic<bool>& cancel) {
    using namespace detail::sfx;
    const int sr = (sampleRate >= 22050 && sampleRate <= 48000) ? sampleRate : 24000;
    constexpr double kDur = 16.0; // 4 bars at 60 BPM (16 beats = 4s/bar, seamless wrap!)
    StereoBuffer buf(sr, kDur);

    constexpr PartialSpec kRhodes  = {{1.0, 2.0, 3.0, 4.0},   {1.0, 0.30, 0.10, 0.04}, 1.75};
    constexpr PartialSpec kMarimba = {{1.0, 3.98, 0.0, 0.0},  {1.0, 0.16, 0.0,  0.0},  2.20};
    constexpr PartialSpec kCelesta = {{1.0, 2.0, 3.01, 4.98}, {1.0, 0.40, 0.16, 0.06}, 1.50};

    // 4-bar bright nostalgic progression: Fmaj9 -> Em7 -> Dm9 -> G13 (classic Wii U / 3DS OOBE warmth!)
    struct Chord { double t; double hz[4]; };
    constexpr Chord kChords[4] = {
        { 0.0, {174.61, 220.00, 261.63, 329.63}}, // Fmaj7
        { 4.0, {164.81, 196.00, 246.94, 293.66}}, // Em7
        { 8.0, {146.83, 220.00, 261.63, 329.63}}, // Dm9
        {12.0, {196.00, 246.94, 293.66, 329.63}}, // G6/9
    };

    for (const auto& ch : kChords) {
        if (cancel.load(std::memory_order_relaxed)) return {};
        for (int k = 0; k < 4; ++k) {
            NoteParams n{};
            n.startSec  = ch.t + static_cast<double>(k) * 0.055;
            n.fStart    = ch.hz[k];
            n.fEnd      = ch.hz[k];
            n.amp       = 0.115;
            n.attackSec = 0.060;
            n.decaySec  = 2.10;
            n.pan       = -0.32 + static_cast<double>(k) * 0.21;
            n.haasMs    = 0.95;
            n.detuneR   = 0.0022;
            n.spec      = kRhodes;
            addNote(buf, n, /*wrap=*/true);
        }
    }

    // Playful Wii/DSi-style marimba pulse (gentle eighth/quarter bounce)
    constexpr double kBass[16] = {
        174.61, 261.63, 220.00, 261.63,
        164.81, 246.94, 196.00, 246.94,
        146.83, 220.00, 174.61, 220.00,
        196.00, 293.66, 246.94, 261.63,
    };
    for (int i = 0; i < 16; ++i) {
        if (cancel.load(std::memory_order_relaxed)) return {};
        NoteParams n{};
        n.startSec  = static_cast<double>(i) * 1.0 + 0.02;
        n.fStart    = kBass[i];
        n.fEnd      = kBass[i];
        n.amp       = (i % 2 == 0) ? 0.135 : 0.095;
        n.attackSec = 0.004;
        n.decaySec  = 0.26;
        n.pan       = (i % 2 == 0) ? -0.14 : 0.14;
        n.haasMs    = 0.5;
        n.spec      = kMarimba;
        addNote(buf, n, /*wrap=*/true);
    }

    // Sparkling Nintendo-plaza celesta melody
    struct MelNote { double t; double hz; double amp; double dec; double pan; };
    constexpr MelNote kMel[] = {
        { 0.50, 659.25, 0.090, 0.48, -0.22}, // E5
        { 1.00, 783.99, 0.095, 0.52,  0.10}, // G5
        { 1.50, 880.00, 0.100, 0.62,  0.26}, // A5
        { 2.50, 783.99, 0.088, 0.55, -0.10}, // G5
        { 3.00, 659.25, 0.085, 0.60,  0.18}, // E5
        { 4.50, 587.33, 0.090, 0.48, -0.20}, // D5
        { 5.00, 659.25, 0.092, 0.52,  0.12}, // E5
        { 5.50, 783.99, 0.098, 0.65,  0.24}, // G5
        { 7.00, 587.33, 0.084, 0.58, -0.12}, // D5
        { 8.50, 523.25, 0.092, 0.50, -0.24}, // C5
        { 9.00, 659.25, 0.095, 0.52,  0.08}, // E5
        { 9.50, 880.00, 0.102, 0.66,  0.28}, // A5
        {10.50, 783.99, 0.090, 0.54, -0.06}, // G5
        {11.25, 659.25, 0.085, 0.52,  0.16}, // E5
        {12.50, 587.33, 0.092, 0.50, -0.18}, // D5
        {13.00, 659.25, 0.095, 0.52,  0.08}, // E5
        {13.50, 783.99, 0.100, 0.60,  0.22}, // G5
        {14.50,1046.50, 0.098, 0.85,  0.00}, // C6
    };
    for (const auto& m : kMel) {
        if (cancel.load(std::memory_order_relaxed)) return {};
        NoteParams n{};
        n.startSec  = m.t;
        n.fStart    = m.hz;
        n.fEnd      = m.hz;
        n.amp       = m.amp;
        n.attackSec = 0.005;
        n.decaySec  = m.dec;
        n.pan       = m.pan;
        n.haasMs    = 0.8;
        n.detuneR   = 0.0018;
        n.spec      = kCelesta;
        addNote(buf, n, /*wrap=*/true);
    }

    if (cancel.load(std::memory_order_relaxed)) return {};

    // Seamless 2-pass warmth LPF + DC blocker (exact loop continuity at frame 0 == frame N!)
    const double invSr   = 1.0 / static_cast<double>(buf.sr);
    const double lpAlpha = 1.0 - std::exp(-kTwoPi * 3200.0 * invSr);
    double lpL = 0.0, lpR = 0.0;
    double dcInL = 0.0, dcOutL = 0.0;
    double dcInR = 0.0, dcOutR = 0.0;

    std::vector<uint8_t> wav = allocateWavBuffer(buf.sr, buf.frames);
    uint8_t* pcm = wav.data() + 44u;
    constexpr float kDrive = 1.08f;
    const float invTanhDrive = 1.0f / std::tanh(kDrive);

    for (int pass = 0; pass < 2; ++pass) {
        for (size_t i = 0; i < buf.frames; ++i) {
            if ((i & 4095u) == 4095u && cancel.load(std::memory_order_relaxed)) return {};
            lpL += lpAlpha * (static_cast<double>(buf.left[i])  - lpL);
            lpR += lpAlpha * (static_cast<double>(buf.right[i]) - lpR);
            dcOutL = lpL - dcInL + 0.9985 * dcOutL; dcInL = lpL;
            dcOutR = lpR - dcInR + 0.9985 * dcOutR; dcInR = lpR;
            if (pass == 1) {
                const float sL = std::tanh(static_cast<float>(dcOutL) * kDrive) * invTanhDrive;
                const float sR = std::tanh(static_cast<float>(dcOutR) * kDrive) * invTanhDrive;
                const int16_t qL = static_cast<int16_t>(std::lround(clampf(sL, -0.94f, 0.94f) * 32767.0f));
                const int16_t qR = static_cast<int16_t>(std::lround(clampf(sR, -0.94f, 0.94f) * 32767.0f));
                writeLe16(pcm + i * 4u + 0u, static_cast<uint16_t>(qL));
                writeLe16(pcm + i * 4u + 2u, static_cast<uint16_t>(qR));
            }
        }
    }
    return wav;
}

} // namespace chrysalis
