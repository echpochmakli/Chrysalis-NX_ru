#pragma once
#include <cstdint>
#include <ctime>

namespace chrysalis::clock {

// Seed zero-IPC UTC clock + local timezone offset from daemon MenuTimeSeed or one-shot libnx time query.
void seedTime(uint64_t posixUtc, int32_t tzOffsetSec);

// Briefly initializes libnx time service, seeds libc + zero-IPC clock + TZ offset,
// and IMMEDIATELY calls timeExit() so 5-6 global glue/time IPC sessions are never pinned!
void seedFromLibnxOnce();

// Zero-IPC current UTC POSIX seconds (armGetSystemTick delta from seeded base).
uint64_t nowUtcSec();

// Cached local timezone offset from UTC in seconds (e.g. +10800 for UTC+3).
int32_t tzOffsetSec();

// Zero-IPC conversion of UTC POSIX seconds to local broken-down time (gmtime_r with tzOffsetSec).
bool toLocalTm(uint64_t posixUtc, std::tm& outTm);

} // namespace chrysalis::clock
