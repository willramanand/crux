/* Fault shim for std OS-layer tests (r6a-os-interop.md R6a.2b, R6a.4b). Linked into a test program
 * (test-only vendor fixture), after fault_install() it replaces the backend's write call (Windows:
 * the WriteFile import slot; Linux: write(2) by static interposition):
 *   - every call writes at most FAULT_CHUNK bytes (a short write), so std::io::write_all must loop;
 *   - POSIX: every other call fails with EINTR first, so the backend's retry loop must run;
 *   - after fault_fail_writes_after(n), n more calls work and every later one fails "disk full"
 *     (Windows ERROR_DISK_FULL, POSIX ENOSPC) until fault_fail_writes_after(-1).
 * fault_install_reads() does the same for the read call: at most FAULT_CHUNK bytes per call;
 * after fault_fail_reads_after(n), n more reads work and every later one fails with a device
 * error (Windows ERROR_CRC, POSIX EIO) until fault_fail_reads_after(-1) (R6a.4d).
 * fault_calls() / fault_eintr() / fault_read_calls() / fault_failed() report how often each
 * happened. Test code only; never shipped. */

#define FAULT_CHUNK 7u

static int calls;
static int eintr;
static int read_calls;
static int failed;
static int fail_after = -1;
static int read_fail_after = -1;

int fault_calls(void) {
    return calls;
}
int fault_eintr(void) {
    return eintr;
}
int fault_read_calls(void) {
    return read_calls;
}
int fault_failed(void) {
    return failed;
}
void fault_fail_writes_after(int n) {
    fail_after = n;
}
void fault_fail_reads_after(int n) {
    read_fail_after = n;
}

/* True when this write must fail (the countdown reached 0). */
static int write_fails(void) {
    if (fail_after == 0) {
        ++failed;
        return 1;
    }
    if (fail_after > 0) {
        --fail_after;
    }
    return 0;
}

/* True when this read must fail. */
static int read_fails(void) {
    if (read_fail_after == 0) {
        ++failed;
        return 1;
    }
    if (read_fail_after > 0) {
        --read_fail_after;
    }
    return 0;
}

#if defined(_WIN32)

typedef int(__stdcall* write_file_fn)(void*, const void*, unsigned long, unsigned long*, void*);
typedef int(__stdcall* read_file_fn)(void*, void*, unsigned long, unsigned long*, void*);
__declspec(dllimport) int __stdcall VirtualProtect(void* address, unsigned long long size,
                                                   unsigned long protect, unsigned long* old);
__declspec(dllimport) void __stdcall SetLastError(unsigned long code);
#define FAULT_PAGE_READWRITE 0x04u
#define FAULT_ERROR_DISK_FULL 112u
#define FAULT_ERROR_CRC 23u

/* The program's import-address-table slots for kernel32 WriteFile / ReadFile (the CRT imports
 * them too, so a second definition would be a duplicate symbol: patch the slots instead). */
extern void* __imp_WriteFile;
extern void* __imp_ReadFile;
static write_file_fn real_write_file;
static read_file_fn real_read_file;

static int __stdcall fault_write_file(void* handle, const void* buffer, unsigned long count,
                                      unsigned long* done, void* overlapped) {
    ++calls;
    if (write_fails()) {
        SetLastError(FAULT_ERROR_DISK_FULL);
        return 0;
    }
    if (count > FAULT_CHUNK) {
        count = FAULT_CHUNK;
    }
    return real_write_file(handle, buffer, count, done, overlapped);
}

static int __stdcall fault_read_file(void* handle, void* buffer, unsigned long count,
                                     unsigned long* done, void* overlapped) {
    ++read_calls;
    if (read_fails()) {
        SetLastError(FAULT_ERROR_CRC);
        return 0;
    }
    if (count > FAULT_CHUNK) {
        count = FAULT_CHUNK;
    }
    return real_read_file(handle, buffer, count, done, overlapped);
}

static void patch(void** slot, void* hook) {
    unsigned long old = 0;
    VirtualProtect(slot, sizeof *slot, FAULT_PAGE_READWRITE, &old);
    *slot = hook;
    VirtualProtect(slot, sizeof *slot, old, &old);
}

/* Routes every later WriteFile call of the process through the shim. */
void fault_install(void) {
    if (real_write_file) {
        return;
    }
    real_write_file = (write_file_fn)__imp_WriteFile;
    patch(&__imp_WriteFile, (void*)fault_write_file);
}

/* Routes every later ReadFile call of the process through the shim. */
void fault_install_reads(void) {
    if (real_read_file) {
        return;
    }
    real_read_file = (read_file_fn)__imp_ReadFile;
    patch(&__imp_ReadFile, (void*)fault_read_file);
}

#elif defined(__linux__)

#include <errno.h>
#include <sys/syscall.h>
#include <unistd.h>

static int reads_on;

/* Static linking already prefers the shim's write / read over libc's. */
void fault_install(void) {}
void fault_install_reads(void) {
    reads_on = 1;
}

/* Shadows libc's write; the real one is the raw syscall. */
ssize_t write(int fd, const void* buffer, size_t count) {
    ++calls;
    if (calls % 2 == 1) {
        ++eintr;
        errno = EINTR;
        return -1;
    }
    if (write_fails()) {
        errno = ENOSPC;
        return -1;
    }
    if (count > FAULT_CHUNK) {
        count = FAULT_CHUNK;
    }
    return (ssize_t)syscall(SYS_write, fd, buffer, count);
}

/* Shadows libc's read (capped once fault_install_reads ran). */
ssize_t read(int fd, void* buffer, size_t count) {
    if (reads_on) {
        ++read_calls;
        if (read_fails()) {
            errno = EIO;
            return -1;
        }
        if (count > FAULT_CHUNK) {
            count = FAULT_CHUNK;
        }
    }
    return (ssize_t)syscall(SYS_read, fd, buffer, count);
}

#else
#error "fault_shim.c: no write shim for this target yet (Linux / Windows only)"
#endif
