#pragma once
#include <atomic>
#ifdef __SWITCH__
#include <switch.h>
#endif

namespace nxui {
inline void moveToWorkerCores() {
#ifdef __SWITCH__
    static std::atomic<int> next{0};
    const int core = 1 + (next.fetch_add(1) & 1);
    svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, (1u << 1) | (1u << 2));
#endif
}
} // namespace nxui
