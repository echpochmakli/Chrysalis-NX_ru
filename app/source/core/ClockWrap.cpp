#include "core/ClockWrap.hpp"
#include <switch.h>
#include <atomic>
#include <cstdint>
#include <ctime>

extern "C" void __libnx_init_time(void);

namespace {
std::atomic<uint64_t> g_seedPosix{0};
std::atomic<uint64_t> g_seedTick{0};
std::atomic<int32_t>  g_tzOffsetSec{0};

uint64_t computeNowUtcNs(uint64_t& outSec, uint64_t& outNsec) {
    const uint64_t basePosix = g_seedPosix.load(std::memory_order_acquire);
    if (basePosix == 0) return 0;
    const uint64_t baseTick = g_seedTick.load(std::memory_order_acquire);
    const uint64_t nowTick  = armGetSystemTick();
    const uint64_t deltaNs  = (nowTick >= baseTick) ? armTicksToNs(nowTick - baseTick) : 0ULL;
    outSec  = basePosix + (deltaNs / 1000000000ULL);
    outNsec = deltaNs % 1000000000ULL;
    return basePosix;
}
} // namespace

namespace chrysalis::clock {

void seedTime(uint64_t posixUtc, int32_t tzOffsetSec) {
    if (posixUtc > 0) {
        g_seedTick.store(armGetSystemTick(), std::memory_order_release);
        g_seedPosix.store(posixUtc, std::memory_order_release);
    }
    if (tzOffsetSec != 0 || g_tzOffsetSec.load(std::memory_order_relaxed) == 0) {
        g_tzOffsetSec.store(tzOffsetSec, std::memory_order_release);
    }
}

void seedFromLibnxOnce() {
    Result rc = timeInitialize();
    if (R_FAILED(rc)) return;

    __libnx_init_time();

    u64 nowPosix = 0;
    if (R_FAILED(timeGetCurrentTime(TimeType_UserSystemClock, &nowPosix)) || nowPosix == 0) {
        if (R_FAILED(timeGetCurrentTime(TimeType_NetworkSystemClock, &nowPosix)) || nowPosix == 0) {
            timeGetCurrentTime(TimeType_LocalSystemClock, &nowPosix);
        }
    }
    int32_t tzOff = 0;
    if (nowPosix > 0) {
        TimeCalendarTime cal{};
        TimeCalendarAdditionalInfo info{};
        if (R_SUCCEEDED(timeToCalendarTimeWithMyRule(nowPosix, &cal, &info))) {
            tzOff = info.offset;
        }
        seedTime(nowPosix, tzOff);
    }
    // Immediately release all 5-6 glue/time IPC sessions so we never exhaust sm:!
    timeExit();
}

uint64_t nowUtcSec() {
    uint64_t sec = 0, nsec = 0;
    if (computeNowUtcNs(sec, nsec) != 0) return sec;
    return static_cast<uint64_t>(std::time(nullptr));
}

int32_t tzOffsetSec() {
    return g_tzOffsetSec.load(std::memory_order_acquire);
}

bool toLocalTm(uint64_t posixUtc, std::tm& outTm) {
    const int64_t localSec = static_cast<int64_t>(posixUtc) + static_cast<int64_t>(tzOffsetSec());
    const std::time_t tt = static_cast<std::time_t>(localSec);
    return gmtime_r(&tt, &outTm) != nullptr;
}

} // namespace chrysalis::clock

// Under QLaunch (and when time:* sessions are released to prevent 2021-0003),
// route CLOCK_MONOTONIC directly to the ARM system counter and CLOCK_REALTIME
// to our seeded zero-IPC UTC clock so std::chrono, std::time, mbedTLS, Discord,
// and YouTube Music stay accurate with zero pinned time:* IPC sessions!
extern "C" {

uint64_t chrysalis_clock_now_utc_sec(void) {
    return chrysalis::clock::nowUtcSec();
}

int32_t chrysalis_clock_tz_offset_sec(void) {
    return chrysalis::clock::tzOffsetSec();
}

int __real_clock_gettime(clockid_t clk_id, struct timespec* tp);

int __wrap_clock_gettime(clockid_t clk_id, struct timespec* tp) {
    if (tp && (clk_id == CLOCK_MONOTONIC
#ifdef CLOCK_MONOTONIC_RAW
               || clk_id == CLOCK_MONOTONIC_RAW
#endif
#ifdef CLOCK_BOOTTIME
               || clk_id == CLOCK_BOOTTIME
#endif
               )) {
        const uint64_t ns = armTicksToNs(armGetSystemTick());
        tp->tv_sec  = static_cast<time_t>(ns / 1000000000ULL);
        tp->tv_nsec = static_cast<long>(ns % 1000000000ULL);
        return 0;
    }
    if (tp && clk_id == CLOCK_REALTIME) {
        uint64_t sec = 0, nsec = 0;
        if (computeNowUtcNs(sec, nsec) != 0) {
            tp->tv_sec  = static_cast<time_t>(sec);
            tp->tv_nsec = static_cast<long>(nsec);
            return 0;
        }
    }
    return __real_clock_gettime(clk_id, tp);
}

} // extern "C"
