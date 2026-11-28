#include "process_tuning.hpp"

#include <cstdlib> // defines __GLIBC__ on glibc (features.h)
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__GLIBC__)
#include <malloc.h>
#endif

namespace crux {

void tune_process() {
#if defined(_WIN32)
    // D-P2.34: Windows infers a QoS for every process; a build started from a terminal that is
    // not the foreground window gets EcoQoS, which on hybrid CPUs keeps every thread on the
    // efficiency cores (1M O2 cold: P-cores idle, E-cores 100 %, 40 s instead of 19 s). The user
    // waits on a build, so opt out: execution-speed throttling explicitly off = high QoS.
    // Best effort: older Windows rejects the class, which changes nothing.
    tune_child(GetCurrentProcess());
#elif defined(__GLIBC__)
    // D-P2.33: glibc grows each thread arena a few pages at a time (mprotect) and trims it again
    // (MADV_DONTNEED); both take the process-wide mmap_lock that every page fault needs, so with
    // 32 codegen threads the pool serializes on it (1M O2 cold: 1.2 M minor faults, 24 k
    // voluntary switches). A 64 MiB pad (one glibc heap) makes a new arena heap writable at once
    // and keeps it untrimmed: faults 1.2 M -> 30 k, wall 0.87x, RSS +2 %.
    mallopt(M_TOP_PAD, 64 << 20);
#endif
}

void tune_child(void* process) {
#if defined(_WIN32)
    PROCESS_POWER_THROTTLING_STATE state{};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    state.StateMask = 0;
    SetProcessInformation(process, ProcessPowerThrottling, &state, sizeof(state));
#else
    (void)process;
#endif
}

} // namespace crux
