// R6a.4f (r6a-os-interop.md, D852): the flush hook of std::io's one process-global buffered
// stdout. Included by panic.c (one precompiled runtime object, each symbol in its own section),
// so a program that never prints through std::io links none of it. std::io owns the buffer and
// its lock (R8.5, D880: Crux statics); the runtime keeps the hook that runs at normal exit
// (atexit), from `process::exit`, before a panic message and around `crux test` cases.
#include <stdlib.h>

static void (*crux_stdout_flush)(void);

// Writes out whatever std::io holds (no-op before the first buffered write). The hook never
// blocks: it skips while another thread holds the buffer or this thread is inside a buffer
// operation (a panic there), so a flush that fails or re-enters is dropped.
void crux_rt_flush_stdout(void) {
    const CruxHostRt* host = __atomic_load_n(&crux_host_rt, __ATOMIC_ACQUIRE);
    if (host && host->flush_stdout && host->flush_stdout != crux_rt_flush_stdout) {
        host->flush_stdout();
        return;
    }
    void (*flush)(void) = __atomic_load_n(&crux_stdout_flush, __ATOMIC_ACQUIRE);
    if (flush != NULL) {
        flush();
    }
}

static void crux_stdout_at_exit(void) {
    crux_rt_flush_stdout();
}

// std::io registers its flush once, on its first buffered write (under its stdout lock).
void crux_rt_stdout_hook(void (*flush)(void)) {
    if (__atomic_load_n(&crux_stdout_flush, __ATOMIC_RELAXED) == NULL) {
        __atomic_store_n(&crux_stdout_flush, flush, __ATOMIC_RELEASE);
        atexit(crux_stdout_at_exit);
    }
}
