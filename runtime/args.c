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

#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>

extern char** environ;

// Returns the live POSIX environ vector (`NULL`-terminated `KEY=VAL` strings).
char** crux_rt_environ(void) {
    return environ;
}

// Spawns `prog` via posix_spawn with explicit stdio fds `[in_fd, out_fd, err_fd]` (`-1` inherits,
// `-2` opens `/dev/null`, `>= 0` dups that fd and closes originals), resetting child signal mask
// and handlers. Optional `cwd` (`NULL` inherits). Returns child pid on success, `-errno` on error.
int crux_rt_posix_spawn(const char* prog, char* const argv[], char* const envp[], const char* cwd,
                        int in_fd, int out_fd, int err_fd, const int* extra_close,
                        size_t extra_close_count) {
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    if (posix_spawn_file_actions_init(&actions) != 0) {
        return -errno;
    }
    if (posix_spawnattr_init(&attr) != 0) {
        int e = errno;
        posix_spawn_file_actions_destroy(&actions);
        return -e;
    }

    int rc = 0;
    if (cwd != NULL) {
#if defined(__GLIBC__) || defined(__APPLE__)
        rc = posix_spawn_file_actions_addchdir_np(&actions, cwd);
#else
        rc = ENOSYS;
#endif
        if (rc != 0) {
            goto fail;
        }
    }

    int targets[3] = {0, 1, 2};
    int sources[3] = {in_fd, out_fd, err_fd};
    for (int i = 0; i < 3; ++i) {
        if (sources[i] == -2) {
            rc = posix_spawn_file_actions_addopen(&actions, targets[i], "/dev/null",
                                                  i == 0 ? O_RDONLY : O_WRONLY, 0);
        } else if (sources[i] >= 0 && sources[i] != targets[i]) {
            rc = posix_spawn_file_actions_adddup2(&actions, sources[i], targets[i]);
        }
        if (rc != 0) {
            goto fail;
        }
    }
    for (int i = 0; i < 3; ++i) {
        if (sources[i] > 2 && sources[i] != sources[0] && !(i == 2 && sources[2] == sources[1])) {
            rc = posix_spawn_file_actions_addclose(&actions, sources[i]);
            if (rc != 0) {
                goto fail;
            }
        }
    }
    for (size_t i = 0; i < extra_close_count; ++i) {
        if (extra_close[i] > 2) {
            rc = posix_spawn_file_actions_addclose(&actions, extra_close[i]);
            if (rc != 0) {
                goto fail;
            }
        }
    }

    sigset_t empty_mask;
    sigset_t all_sigs;
    sigemptyset(&empty_mask);
    sigfillset(&all_sigs);
    rc = posix_spawnattr_setsigmask(&attr, &empty_mask);
    if (rc == 0) {
        rc = posix_spawnattr_setsigdefault(&attr, &all_sigs);
    }
    if (rc == 0) {
        rc = posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
    }
    if (rc != 0) {
        goto fail;
    }

    pid_t pid = 0;
    rc = posix_spawn(&pid, prog, &actions, &attr, argv, envp ? envp : environ);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    return rc == 0 ? (int)pid : -rc;

fail:
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    return -rc;
}

// Waits on `pid`: `nohang` 0 blocks (retries EINTR), 1 polls (`WNOHANG`).
// Returns 1 if exited (`*raw_status` receives raw waitpid status), 0 if still running, `-errno` on
// error.
int crux_rt_waitpid(int pid, int nohang, int* raw_status) {
    int status = 0;
    pid_t r = 0;
    do {
        r = waitpid((pid_t)pid, &status, nohang ? WNOHANG : 0);
    } while (r < 0 && errno == EINTR && !nohang);
    if (r < 0) {
        return -errno;
    }
    if (r == 0) {
        return 0;
    }
    *raw_status = status;
    return 1;
}
#endif
