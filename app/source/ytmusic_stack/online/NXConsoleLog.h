#pragma once
#include <cstddef>
#include <string>

namespace nxlog {
inline void push(const std::string&) {}
inline void pushf(const char*, ...) {}
inline bool drain() { return false; }
inline void installBellLogger() {}
inline void setLogFile(const char*, size_t = 0) {}
inline void setQueueEnabled(bool) {}
inline void pushHeapUsage(const char*) {}
} // namespace nxlog
