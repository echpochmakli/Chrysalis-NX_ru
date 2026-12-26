#pragma once
#include "util/log.h"
#include <cstdarg>
#include <cstdio>

class DebugLog {
public:
    static void log(const char* fmt, ...) {
        char buf[512];
        va_list args;
        va_start(args, fmt);
        std::vsnprintf(buf, sizeof(buf), fmt, args);
        va_end(args);
        Log::Write("%s", buf);
    }
};
