/* Fault shim for std OS-layer tests (r6a-os-interop.md R6a.2b). Linked into a test program (test-
 * only vendor fixture), after fault_install() it replaces the backend's write call (Windows: the
 * WriteFile import slot; Linux: write(2) by static interposition):
 *   - every call writes at most FAULT_CHUNK bytes (a short write), so std::io::write_all must loop;
 *   - POSIX: every other call fails with EINTR first, so the backend's retry loop must run.
 * fault_calls() / fault_eintr() report how often each happened. Test code only; never shipped. */

#define FAULT_CHUNK 7u

static int calls;
static int eintr;

int fault_calls(void) {
    return calls;
}
int fault_eintr(void) {
    return eintr;
}

#if defined(_WIN32)

typedef int(__stdcall* write_file_fn)(void*, const void*, unsigned long, unsigned long*, void*);
__declspec(dllimport) int __stdcall VirtualProtect(void* address, unsigned long long size,
                                                   unsigned long protect, unsigned long* old);
#define FAULT_PAGE_READWRITE 0x04u

/* The program's import-address-table slot for kernel32 WriteFile (the CRT imports it too, so a
 * second definition of WriteFile would be a duplicate symbol: patch the slot instead). */
extern void* __imp_WriteFile;
static write_file_fn real_write_file;

static int __stdcall fault_write_file(void* handle, const void* buffer, unsigned long count,
                                      unsigned long* done, void* overlapped) {
    ++calls;
    if (count > FAULT_CHUNK) {
        count = FAULT_CHUNK;
    }
    return real_write_file(handle, buffer, count, done, overlapped);
}

/* Routes every later WriteFile call of the process through the shim. */
void fault_install(void) {
    void** slot = &__imp_WriteFile;
    unsigned long old = 0;
    if (real_write_file) {
        return;
    }
    real_write_file = (write_file_fn)*slot;
    VirtualProtect(slot, sizeof *slot, FAULT_PAGE_READWRITE, &old);
    *slot = (void*)fault_write_file;
    VirtualProtect(slot, sizeof *slot, old, &old);
}

#elif defined(__linux__)

#include <errno.h>
#include <sys/syscall.h>
#include <unistd.h>

/* Static linking already prefers the shim's write over libc's. */
void fault_install(void) {}

/* Shadows libc's write; the real one is the raw syscall. */
ssize_t write(int fd, const void* buffer, size_t count) {
    ++calls;
    if (calls % 2 == 1) {
        ++eintr;
        errno = EINTR;
        return -1;
    }
    if (count > FAULT_CHUNK) {
        count = FAULT_CHUNK;
    }
    return (ssize_t)syscall(SYS_write, fd, buffer, count);
}

#else
#error "fault_shim.c: no write shim for this target yet (Linux / Windows only)"
#endif
