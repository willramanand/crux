// Process startup hooks (r6a-os-interop.md R6a.3, D982 / D844). Included by panic.c, so it is
// part of the one precompiled runtime object; each function sits in its own section and the
// linker drops whatever the entry shim does not call. The shim (`main(argc, argv)`) calls
// `crux_rt_set_args` only when the program imports std::env and `crux_rt_ignore_sigpipe` only
// when it imports std::io; a program importing neither keeps `main(void)` and links none of it.
// Windows reads its own command line (GetCommandLineW) and has no SIGPIPE: POSIX only.
#ifndef _WIN32
#include <signal.h>

static int crux_args_count;
static char** crux_args_vector;

// Keeps the C runtime's argv (never copied, never freed: it lives for the whole process). A
// negative count or a missing vector reads as no arguments.
void crux_rt_set_args(int argc, char** argv) {
    if (argc < 0 || argv == NULL) {
        argc = 0;
        argv = NULL;
    }
    crux_args_count = argc;
    crux_args_vector = argv;
}

int crux_rt_args_count(void) {
    return crux_args_count;
}

// Argument `index`, or NULL outside 0..count (and for a NULL entry).
const char* crux_rt_arg(int index) {
    if (index < 0 || index >= crux_args_count) {
        return NULL;
    }
    return crux_args_vector[index];
}

// Rust's rule (D844): a write to a closed pipe returns EPIPE (io ErrorKind.broken_pipe)
// instead of ending the process.
void crux_rt_ignore_sigpipe(void) {
    signal(SIGPIPE, SIG_IGN);
}
#endif
