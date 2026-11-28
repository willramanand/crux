#include "process_tuning.hpp"

#include <cstdlib> // defines __GLIBC__ on glibc (features.h)
#if defined(__GLIBC__)
#include <malloc.h>
#endif

namespace crux {

void tune_process() {
#if defined(__GLIBC__)
    // D-P2.33: glibc grows each thread arena a few pages at a time (mprotect) and trims it again
    // (MADV_DONTNEED); both take the process-wide mmap_lock that every page fault needs, so with
    // 32 codegen threads the pool serializes on it (1M O2 cold: 1.2 M minor faults, 24 k
    // voluntary switches). A 64 MiB pad (one glibc heap) makes a new arena heap writable at once
    // and keeps it untrimmed: faults 1.2 M -> 30 k, wall 0.87x, RSS +2 %.
    mallopt(M_TOP_PAD, 64 << 20);
#endif
}

} // namespace crux
