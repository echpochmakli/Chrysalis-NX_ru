#pragma once
#include <atomic>
#ifdef __SWITCH__
#include <switch.h>
#endif

namespace chrysalis {
// Move background decode/network threads off Core 0 onto Switch Cores 1 & 2 so UI stays 60 FPS!
inline void moveToWorkerCores() {
#ifdef __SWITCH__
    static std::atomic<int> next{0};
    const int core = 1 + (next.fetch_add(1) & 1);
    svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, (1u << 1) | (1u << 2));
#endif
}
} // namespace chrysalis
