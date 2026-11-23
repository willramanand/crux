// R6a.4f (r6a-os-interop.md, D852): storage for std::io's one process-global buffered stdout.
// Included by panic.c (one precompiled runtime object, each symbol in its own section), so a
// program that never prints through std::io links none of it. std::io owns the logic; the
// runtime keeps the bytes (Crux has no mutable globals) and the flush hook that runs at normal
// exit (atexit), from `process::exit`, before a panic message and around `crux test` cases.
// Single-threaded: std has no threads yet (H4 / R8 add a lock).
#include <stdint.h>
#include <stdlib.h>

// Must equal OUT_CAPACITY in stdlib/std/io.cx (tests/test_compiler.py
// test_io_stdout_capacity_matches_runtime).
#define CRUX_STDOUT_CAPACITY 8192

// Mirrors `c struct StdoutState` in stdlib/std/io.cx (same field order and types).
struct CruxStdout {
    uint64_t used;
    uint64_t handle;
    uint32_t mode; // 0 not set up yet; else 1 | 2 line-buffered | 4 console (UTF-16)
    uint32_t spare;
    unsigned char bytes[CRUX_STDOUT_CAPACITY];
};

struct CruxStdout crux_rt_stdout;

static void (*crux_stdout_flush)(void);
static int crux_stdout_busy;

// Writes out whatever std::io holds (no-op before the first buffered write). A flush that
// fails or re-enters (a panic inside the flush) is dropped: there is nobody left to report to.
void crux_rt_flush_stdout(void) {
    void (*flush)(void) = crux_stdout_flush;
    if (flush == NULL || crux_stdout_busy) {
        return;
    }
    crux_stdout_busy = 1;
    flush();
    crux_stdout_busy = 0;
}

static void crux_stdout_at_exit(void) {
    crux_rt_flush_stdout();
}

// std::io registers its flush once, on its first buffered write.
void crux_rt_stdout_hook(void (*flush)(void)) {
    if (crux_stdout_flush == NULL) {
        crux_stdout_flush = flush;
        atexit(crux_stdout_at_exit);
    }
}
