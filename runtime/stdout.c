// R6a.4f (r6a-os-interop.md, D852): the flush hook of std::io's one process-global buffered
// stdout. Included by panic.c (one precompiled runtime object, each symbol in its own section),
// so a program that never prints through std::io links none of it. std::io owns the buffer and
// its lock (R8.5, D880: Crux statics); the runtime keeps the hook that runs at normal exit
// (atexit), from `process::exit`, before a panic message and around `crux test` cases.
#include <stdlib.h>

static void (*crux_stdout_flush)(void);

// Writes out this image's own std::io buffer (no-op before its first buffered write). A guest
// image bound to a host (std::dylib bind_host_runtime) still has its own std::io statics, so its
// buffered bytes go out here, before the host's (RO review 12).
void crux_rt_flush_stdout_local(void) {
    void (*flush)(void) = __atomic_load_n(&crux_stdout_flush, __ATOMIC_ACQUIRE);
    if (flush != NULL) {
        flush();
    }
}

// Writes out whatever std::io holds: this image's buffer first, then the bound host's. The hook
// never blocks: it skips while another thread holds the buffer or this thread is inside a buffer
// operation (a panic there), so a flush that fails or re-enters is dropped.
void crux_rt_flush_stdout(void) {
    crux_rt_flush_stdout_local();
    const CruxHostRt* host = __atomic_load_n(&crux_host_rt, __ATOMIC_ACQUIRE);
    if (host && host->flush_stdout && host->flush_stdout != crux_rt_flush_stdout) {
        host->flush_stdout();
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
