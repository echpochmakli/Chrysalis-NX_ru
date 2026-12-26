#include <switch.h>
#include <ctime>
#include <cstdint>

// Under QLaunch (and when time:* sessions are constrained), libnx's default
// clock_gettime(CLOCK_MONOTONIC) can fail or drift if timeInitialize() had to
// be skipped. Routing monotonic clocks straight to the ARM system counter
// guarantees std::chrono::steady_clock is always monotonic, lock-free, and
// zero-IPC on every thread.
extern "C" {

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
    return __real_clock_gettime(clk_id, tp);
}

} // extern "C"
