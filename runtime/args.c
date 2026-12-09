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

#include <poll.h>
#ifdef __linux__
#include <sys/eventfd.h>
#include <sys/syscall.h>
#endif

// Creates a close-on-exec pipe pair `[read_fd, write_fd]`. Returns 0 on success or `-errno`.
int crux_rt_pipe2(int fds[2]) {
#if defined(__linux__)
    if (pipe2(fds, O_CLOEXEC) != 0) {
        return -errno;
    }
    return 0;
#else
    if (pipe(fds) != 0) {
        return -errno;
    }
    fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    return 0;
#endif
}

// Polls up to 2 read fds (`< 0` = inactive). Stores revents masks in `rev0`/`rev1`.
// Returns 0 on success, `-errno` on error (retries EINTR).
int crux_rt_poll2(int fd0, int fd1, short* rev0, short* rev1) {
    struct pollfd p[2];
    nfds_t n = 0;
    int map0 = -1;
    int map1 = -1;
    *rev0 = 0;
    *rev1 = 0;
    if (fd0 >= 0) {
        map0 = (int)n;
        p[n].fd = fd0;
        p[n].events = POLLIN;
        p[n].revents = 0;
        n += 1;
    }
    if (fd1 >= 0) {
        map1 = (int)n;
        p[n].fd = fd1;
        p[n].events = POLLIN;
        p[n].revents = 0;
        n += 1;
    }
    if (n == 0) {
        return 0;
    }
    int r = 0;
    do {
        r = poll(p, n, -1);
    } while (r < 0 && errno == EINTR);
    if (r < 0) {
        return -errno;
    }
    if (map0 >= 0) {
        *rev0 = p[map0].revents;
    }
    if (map1 >= 0) {
        *rev1 = p[map1].revents;
    }
    return 0;
}

// Returns a pollable read fd (pidfd on Linux 5.3+) signalled when `pid` exits, or `-errno`.
int crux_rt_pidfd_open(int pid) {
#if defined(__linux__) && defined(__NR_pidfd_open)
    long r = syscall(__NR_pidfd_open, (pid_t)pid, 0);
    if (r >= 0) {
        return (int)r;
    }
    return -errno;
#else
    (void)pid;
    return -ENOSYS;
#endif
}

#ifdef __linux__
#include <sys/inotify.h>
#endif

// Opens an inotify instance (`IN_NONBLOCK | IN_CLOEXEC`), or `-ENOSYS`.
int crux_rt_inotify_init(void) {
#ifdef __linux__
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    return fd >= 0 ? fd : -errno;
#else
    return -ENOSYS;
#endif
}

// Adds an inotify watch for `path`, returning watch descriptor `>= 0` or `-errno`.
int crux_rt_inotify_add_watch(int fd, const char* path) {
#ifdef __linux__
    uint32_t mask = IN_CREATE | IN_DELETE | IN_MODIFY | IN_CLOSE_WRITE | IN_MOVED_FROM |
                    IN_MOVED_TO | IN_DELETE_SELF | IN_MOVE_SELF;
    int wd = inotify_add_watch(fd, path, mask);
    return wd >= 0 ? wd : -errno;
#else
    (void)fd;
    (void)path;
    return -ENOSYS;
#endif
}

// Reads queued inotify bytes (`>= 0`, 0 on EAGAIN), or `-errno`.
int crux_rt_inotify_read(int fd, unsigned char* buf, size_t cap) {
#ifdef __linux__
    ssize_t n = 0;
    do {
        n = read(fd, buf, cap);
    } while (n < 0 && errno == EINTR);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return 0;
        }
        return -errno;
    }
    return (int)n;
#else
    (void)fd;
    (void)buf;
    (void)cap;
    return -ENOSYS;
#endif
}

// RO.5: POSIX self-pipe signal handler for std::os::signal (SignalListener, cancel_on).
// The handler only does async-signal-safe work: atomic loads / adds and one write(2) to a
// non-blocking pipe. Everything else (cancelling a context, ...) runs on a reader thread.
#include <signal.h>
#include <sched.h>
static int crux_sig_pipe[2] = {-1, -1};
static struct sigaction crux_old_int;
static struct sigaction crux_old_term;
static struct sigaction crux_old_hup;
// Bits of the signals the current install takes: 1 = SIGINT, 2 = SIGTERM, 4 = SIGHUP. Atomic:
// the handler skips a signal outside it (a stale handler call from an earlier install never
// writes into a later install's pipe).
static int crux_sig_mask = 0;
// Handlers inside their write: uninstall closes the pipe only once this is 0, so a handler
// still running on another thread never writes to a closed (possibly reused) fd.
static int crux_sig_busy = 0;

static void crux_sig_handler(int signo) {
    unsigned char code = 0;
    int bit = 0;
    if (signo == SIGINT) {
        code = 1;
        bit = 1;
    } else if (signo == SIGTERM) {
        code = 2;
        bit = 2;
    } else if (signo == SIGHUP) {
        code = 3;
        bit = 4;
    }
    __atomic_fetch_add(&crux_sig_busy, 1, __ATOMIC_SEQ_CST);
    int fd = __atomic_load_n(&crux_sig_pipe[1], __ATOMIC_SEQ_CST);
    int mask = __atomic_load_n(&crux_sig_mask, __ATOMIC_SEQ_CST);
    if (code != 0 && (mask & bit) != 0 && fd >= 0) {
        int saved = errno;
        ssize_t ignored = write(fd, &code, 1);
        (void)ignored;
        errno = saved;
    }
    __atomic_fetch_sub(&crux_sig_busy, 1, __ATOMIC_SEQ_CST);
}

void crux_rt_signal_uninstall(void);

static void crux_sig_restore(int mask) {
    if (mask & 1) {
        sigaction(SIGINT, &crux_old_int, NULL);
    }
    if (mask & 2) {
        sigaction(SIGTERM, &crux_old_term, NULL);
    }
    if (mask & 4) {
        sigaction(SIGHUP, &crux_old_hup, NULL);
    }
}

// Installs the handler for the signals in `mask` (bits above) and returns the pipe's read end.
// The other signals keep their disposition. One install at a time (the caller guards it).
int crux_rt_signal_install(int mask, int* read_fd_out) {
    mask &= 7;
    if (mask == 0) {
        return -EINVAL;
    }
    int fds[2] = {-1, -1};
    if (pipe(fds) != 0) {
        return -errno;
    }
    for (int i = 0; i < 2; ++i) {
        int fl = fcntl(fds[i], F_GETFD);
        if (fl >= 0) {
            fcntl(fds[i], F_SETFD, fl | FD_CLOEXEC);
        }
        int st = fcntl(fds[i], F_GETFL);
        if (st >= 0) {
            fcntl(fds[i], F_SETFL, st | O_NONBLOCK);
        }
    }
    crux_sig_pipe[0] = fds[0];
    // The mask goes in before the handlers: a signal right after its sigaction is not dropped.
    __atomic_store_n(&crux_sig_mask, mask, __ATOMIC_SEQ_CST);
    __atomic_store_n(&crux_sig_pipe[1], fds[1], __ATOMIC_SEQ_CST);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = crux_sig_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    int done = 0;
    int err = 0;
    if ((mask & 1) && err == 0) {
        if (sigaction(SIGINT, &sa, &crux_old_int) != 0) {
            err = errno;
        } else {
            done |= 1;
        }
    }
    if ((mask & 2) && err == 0) {
        if (sigaction(SIGTERM, &sa, &crux_old_term) != 0) {
            err = errno;
        } else {
            done |= 2;
        }
    }
    if ((mask & 4) && err == 0) {
        if (sigaction(SIGHUP, &sa, &crux_old_hup) != 0) {
            err = errno;
        } else {
            done |= 4;
        }
    }
    if (err != 0) {
        __atomic_store_n(&crux_sig_mask, done, __ATOMIC_SEQ_CST);
        crux_rt_signal_uninstall();
        close(fds[0]);
        return -err;
    }
    *read_fd_out = fds[0];
    return 0;
}

// Wakes the reader without a signal: one 0 byte (`crux_rt_signal_read` returns 0 for it).
// Not for use inside a signal handler.
void crux_rt_signal_wake(void) {
    __atomic_fetch_add(&crux_sig_busy, 1, __ATOMIC_SEQ_CST);
    int fd = __atomic_load_n(&crux_sig_pipe[1], __ATOMIC_SEQ_CST);
    if (fd >= 0) {
        unsigned char code = 0;
        ssize_t ignored = write(fd, &code, 1);
        (void)ignored;
    }
    __atomic_fetch_sub(&crux_sig_busy, 1, __ATOMIC_SEQ_CST);
}

int crux_rt_signal_read(int read_fd) {
    unsigned char code = 0;
    ssize_t n = 0;
    do {
        n = read(read_fd, &code, 1);
    } while (n < 0 && errno == EINTR);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return 0;
        }
        return -errno;
    }
    return n == 1 ? (int)code : 0;
}

// Restores the previous dispositions, then closes the write end once no handler is inside its
// write. The read end belongs to the caller (its WaitHandle closes it).
void crux_rt_signal_uninstall(void) {
    crux_sig_restore(__atomic_exchange_n(&crux_sig_mask, 0, __ATOMIC_SEQ_CST));
    int w = __atomic_exchange_n(&crux_sig_pipe[1], -1, __ATOMIC_SEQ_CST);
    crux_sig_pipe[0] = -1;
    while (__atomic_load_n(&crux_sig_busy, __ATOMIC_SEQ_CST) != 0) {
        sched_yield();
    }
    if (w >= 0) {
        close(w);
    }
}

// Converts Unix seconds `secs` to local calendar components `[year, month (1..12), day (1..31),
// hour, minute, second]`. Returns 1 on success, 0 on failure.
int crux_rt_localtime(int64_t secs, int32_t out[6]) {
    time_t t = (time_t)secs;
    struct tm tm_val;
    if (localtime_r(&t, &tm_val) == NULL) {
        return 0;
    }
    out[0] = tm_val.tm_year + 1900;
    out[1] = tm_val.tm_mon + 1;
    out[2] = tm_val.tm_mday;
    out[3] = tm_val.tm_hour;
    out[4] = tm_val.tm_min;
    out[5] = tm_val.tm_sec;
    return 1;
}
#endif
