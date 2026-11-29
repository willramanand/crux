// RO.6 (`docs/architecture/vortex-mid-gaps.md`): crash minidump/report handler and P0007 stack
// overflow. Included at the end of runtime/panic.c so Windows builds keep zero static dbghelp
// import unless std::crash::install / dump_now runs.

#ifdef _WIN32

#include <dbghelp.h>
#include <sddl.h>
// Owner-only dump / report DACL (ConvertStringSecurityDescriptorToSecurityDescriptorW). An import
// library adds nothing to a program that never installs the handler.
#pragma comment(lib, "advapi32.lib")

typedef BOOL(WINAPI* CruxMiniDumpWriteDumpFn)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE,
                                              PMINIDUMP_EXCEPTION_INFORMATION,
                                              PMINIDUMP_USER_STREAM_INFORMATION,
                                              PMINIDUMP_CALLBACK_INFORMATION);

#define CRUX_CRASH_ERR_NOT_EXE (-1)
#define CRUX_CRASH_ERR_ALREADY (-2)
#define CRUX_CRASH_ERR_INVALID (-3)
#define CRUX_CRASH_DIR_CAP (MAX_PATH * 2)
// How long a faulting thread or dump_now waits for the dump thread (design: at most 30 s).
#define CRUX_CRASH_WAIT_MS 30000

static int crux_crash_installed = 0;
static long crux_crash_busy = 0;
static long crux_crash_in_filter = 0;
static uint64_t crux_crash_seq = 0;
// The dump thread missed a deadline and may still be inside a request: no new request (and no
// dbghelp unload) until it signals done (RO review 10).
static int crux_crash_worker_stuck = 0;
// The directory of the request in flight. The request never points at a caller's stack, so a
// dump_now that timed out cannot leave the dump thread reading a dead frame.
static wchar_t crux_crash_req_dir_w[CRUX_CRASH_DIR_CAP];
// Owner-only DACL for dumps / reports ("D:P(A;;FA;;;OW)", built at install: the filter never
// allocates). NULL until install; dump_now without install builds a temporary one.
static PSECURITY_DESCRIPTOR crux_crash_sd = NULL;

static HMODULE crux_dbghelp_mod = NULL;
static CruxMiniDumpWriteDumpFn crux_minidump_fn = NULL;
static LPTOP_LEVEL_EXCEPTION_FILTER crux_prev_filter = NULL;

static wchar_t crux_crash_dir_w[CRUX_CRASH_DIR_CAP];
static int crux_crash_dump_kind = 0;
static uint32_t crux_crash_keep_last = 5;

static HANDLE crux_crash_req_ev = NULL;
static HANDLE crux_crash_done_ev = NULL;
static HANDLE crux_crash_thread = NULL;

typedef struct {
    DWORD tid;
    PEXCEPTION_POINTERS ep;
    const wchar_t* dir_w;
    PSECURITY_DESCRIPTOR sd;
    int dump_kind;
    uint32_t keep_last;
    int quit;
    int err;
} CruxCrashRequest;

// A protected DACL with one ACE: full access for the file's owner (OWNER RIGHTS), nobody else.
// Free with LocalFree. NULL on failure (the caller then refuses to write).
static PSECURITY_DESCRIPTOR crux_crash_owner_only_sd(void) {
    PSECURITY_DESCRIPTOR sd = NULL;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;FA;;;OW)", SDDL_REVISION_1,
                                                              &sd, NULL)) {
        return NULL;
    }
    return sd;
}

static CruxCrashRequest crux_crash_req;

static void crux_crash_stack_init(void) {
    ULONG guarantee = 65536;
    SetThreadStackGuarantee(&guarantee);
}

static int crux_utf8_to_wide_dir(const char* dir_utf8, size_t dir_len, wchar_t* out,
                                 size_t out_cap) {
    if (!dir_utf8 || dir_len == 0 || dir_len > 32767) {
        return CRUX_CRASH_ERR_INVALID;
    }
    int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, dir_utf8, (int)dir_len, out,
                                     (int)(out_cap - 1));
    if (needed <= 0) {
        DWORD err = GetLastError();
        return err ? (int)err : CRUX_CRASH_ERR_INVALID;
    }
    while (needed > 1 && (out[needed - 1] == L'\\' || out[needed - 1] == L'/')) {
        --needed;
    }
    out[needed] = L'\0';
    DWORD attr = GetFileAttributesW(out);
    if (attr == INVALID_FILE_ATTRIBUTES) {
        DWORD err = GetLastError();
        return err ? (int)err : (int)ERROR_PATH_NOT_FOUND;
    }
    if ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        return (int)ERROR_DIRECTORY;
    }
    return 0;
}

static void crux_write_stderr_raw(const char* text) {
    if (!text) {
        return;
    }
    HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
    if (h != NULL && h != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(h, text, (DWORD)strlen(text), &written, NULL);
    }
}

static void crux_prune_crash_dir(const wchar_t* dir_w, uint32_t keep_last) {
    if (keep_last == 0 || !dir_w || !dir_w[0]) {
        return;
    }
    wchar_t pattern[CRUX_CRASH_DIR_CAP + 16];
    swprintf(pattern, CRUX_CRASH_DIR_CAP + 16, L"%ls\\*.dmp", dir_w);
    for (;;) {
        WIN32_FIND_DATAW fd;
        HANDLE hf = FindFirstFileW(pattern, &fd);
        if (hf == INVALID_HANDLE_VALUE) {
            return;
        }
        uint32_t count = 0;
        wchar_t oldest[MAX_PATH];
        oldest[0] = L'\0';
        do {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                continue;
            }
            ++count;
            if (!oldest[0] || wcscmp(fd.cFileName, oldest) < 0) {
                wcsncpy(oldest, fd.cFileName, MAX_PATH - 1);
                oldest[MAX_PATH - 1] = L'\0';
            }
        } while (FindNextFileW(hf, &fd));
        FindClose(hf);
        if (count <= keep_last || !oldest[0]) {
            return;
        }
        wchar_t target[CRUX_CRASH_DIR_CAP + MAX_PATH + 4];
        swprintf(target, CRUX_CRASH_DIR_CAP + MAX_PATH + 4, L"%ls\\%ls", dir_w, oldest);
        if (!DeleteFileW(target)) {
            // A locked / ACL-protected oldest dump stays the oldest: retrying it would spin
            // forever (and hang dump_now behind the dump thread). Leave the rest (RO review 10).
            return;
        }
        size_t len = wcslen(oldest);
        if (len >= 4 && wcscmp(oldest + len - 4, L".dmp") == 0) {
            oldest[len - 4] = L'\0';
            swprintf(target, CRUX_CRASH_DIR_CAP + MAX_PATH + 4, L"%ls\\%ls.txt", dir_w, oldest);
            DeleteFileW(target);
        }
    }
}

static int crux_execute_dump_request(const CruxCrashRequest* req, CruxMiniDumpWriteDumpFn md_fn) {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    uint64_t ts = ((uint64_t)ft.dwHighDateTime << 32) | (uint64_t)ft.dwLowDateTime;
    uint64_t seq = __atomic_add_fetch(&crux_crash_seq, 1, __ATOMIC_RELAXED);
    DWORD pid = GetCurrentProcessId();

    wchar_t base_name[96];
    swprintf(base_name, 96, L"%016llx-%lu-%06llu", (unsigned long long)ts, (unsigned long)pid,
             (unsigned long long)seq);

    wchar_t dmp_path[CRUX_CRASH_DIR_CAP + 128];
    swprintf(dmp_path, CRUX_CRASH_DIR_CAP + 128, L"%ls\\%ls.dmp", req->dir_w, base_name);

    if (req->sd == NULL) {
        return (int)ERROR_INVALID_SECURITY_DESCR;
    }
    SECURITY_ATTRIBUTES sa;
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = req->sd; // owner-only, never the directory's inherited ACL
    sa.bInheritHandle = FALSE;

    HANDLE h_dmp =
        CreateFileW(dmp_path, GENERIC_WRITE, 0, &sa, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h_dmp == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        return err ? (int)err : (int)ERROR_ACCESS_DENIED;
    }

    MINIDUMP_TYPE dtype = req->dump_kind == 1
                              ? (MINIDUMP_TYPE)(MiniDumpWithFullMemory | MiniDumpWithHandleData |
                                                MiniDumpWithThreadInfo)
                              : MiniDumpNormal;
    MINIDUMP_EXCEPTION_INFORMATION mei;
    PMINIDUMP_EXCEPTION_INFORMATION mei_ptr = NULL;
    if (req->ep != NULL) {
        mei.ThreadId = req->tid;
        mei.ExceptionPointers = req->ep;
        mei.ClientPointers = FALSE;
        mei_ptr = &mei;
    }

    int result = 0;
    if (!md_fn(GetCurrentProcess(), pid, h_dmp, dtype, mei_ptr, NULL, NULL)) {
        DWORD err = GetLastError();
        result = err ? (int)err : (int)ERROR_WRITE_FAULT;
    }
    CloseHandle(h_dmp);

    if (req->ep != NULL) {
        DWORD ex_code = req->ep->ExceptionRecord ? req->ep->ExceptionRecord->ExceptionCode : 0;
        uint64_t ex_addr = req->ep->ExceptionRecord
                               ? (uint64_t)(uintptr_t)req->ep->ExceptionRecord->ExceptionAddress
                               : 0;
        wchar_t txt_path[CRUX_CRASH_DIR_CAP + 128];
        swprintf(txt_path, CRUX_CRASH_DIR_CAP + 128, L"%ls\\%ls.txt", req->dir_w, base_name);
        HANDLE h_txt =
            CreateFileW(txt_path, GENERIC_WRITE, 0, &sa, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
        char report[512];
        int is_so = (ex_code == EXCEPTION_STACK_OVERFLOW);
        int n = snprintf(report, sizeof(report),
                         "crux-crash-1\ncode=0x%08lx\naddress=0x%llx\nthread=%lu\n%s"
                         "dump=%016llx-%lu-%06llu.dmp\n",
                         (unsigned long)ex_code, (unsigned long long)ex_addr,
                         (unsigned long)req->tid, is_so ? "error=P0007 stack overflow\n" : "",
                         (unsigned long long)ts, (unsigned long)pid, (unsigned long long)seq);
        if (h_txt != INVALID_HANDLE_VALUE && n > 0) {
            DWORD written = 0;
            WriteFile(h_txt, report, (DWORD)n, &written, NULL);
            CloseHandle(h_txt);
        }
        if (is_so) {
            crux_write_stderr_raw("P0007 stack overflow (crux-crash-1)\n");
        } else {
            char msg[160];
            snprintf(msg, sizeof(msg), "crux-crash-1 code=0x%08lx thread=%lu\n",
                     (unsigned long)ex_code, (unsigned long)req->tid);
            crux_write_stderr_raw(msg);
        }
    }

    if (result == 0) {
        crux_prune_crash_dir(req->dir_w, req->keep_last);
    }
    return result;
}

static DWORD WINAPI crux_crash_worker(LPVOID unused) {
    (void)unused;
    for (;;) {
        WaitForSingleObject(crux_crash_req_ev, INFINITE);
        if (crux_crash_req.quit) {
            SetEvent(crux_crash_done_ev);
            return 0;
        }
        CruxMiniDumpWriteDumpFn fn = crux_minidump_fn;
        crux_crash_req.err =
            fn ? crux_execute_dump_request(&crux_crash_req, fn) : (int)ERROR_MOD_NOT_FOUND;
        SetEvent(crux_crash_done_ev);
    }
}

static LONG WINAPI crux_unhandled_exception_filter(EXCEPTION_POINTERS* ep) {
    if (__atomic_exchange_n(&crux_crash_in_filter, 1, __ATOMIC_ACQ_REL) != 0) {
        for (;;) {
            Sleep(1000);
        }
    }
    if (crux_crash_req_ev && crux_crash_done_ev && !crux_crash_worker_stuck) {
        crux_crash_req.tid = GetCurrentThreadId();
        crux_crash_req.ep = ep;
        crux_crash_req.dir_w = crux_crash_dir_w;
        crux_crash_req.sd = crux_crash_sd;
        crux_crash_req.dump_kind = crux_crash_dump_kind;
        crux_crash_req.keep_last = crux_crash_keep_last;
        crux_crash_req.quit = 0;
        crux_crash_req.err = 0;
        SetEvent(crux_crash_req_ev);
        WaitForSingleObject(crux_crash_done_ev, CRUX_CRASH_WAIT_MS);
    }
    // Design: the fault continues to the previous filter, else to the OS (WER, a JIT / attached
    // debugger, the exception exit status), never swallowed here (RO review 8).
    if (crux_prev_filter != NULL) {
        return crux_prev_filter(ep);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

int crux_rt_crash_install(const char* dir_utf8, size_t dir_len, int dump_kind, uint32_t keep_last) {
    if (crux_rt_is_executable() == 0) {
        return CRUX_CRASH_ERR_NOT_EXE;
    }
    while (__atomic_exchange_n(&crux_crash_busy, 1, __ATOMIC_ACQUIRE) != 0) {}
    if (crux_crash_installed) {
        __atomic_store_n(&crux_crash_busy, 0, __ATOMIC_RELEASE);
        return CRUX_CRASH_ERR_ALREADY;
    }
    int dir_err = crux_utf8_to_wide_dir(dir_utf8, dir_len, crux_crash_dir_w, CRUX_CRASH_DIR_CAP);
    if (dir_err != 0) {
        __atomic_store_n(&crux_crash_busy, 0, __ATOMIC_RELEASE);
        return dir_err;
    }
    HMODULE mod = LoadLibraryExW(L"dbghelp.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mod) {
        DWORD err = GetLastError();
        __atomic_store_n(&crux_crash_busy, 0, __ATOMIC_RELEASE);
        return err ? (int)err : (int)ERROR_MOD_NOT_FOUND;
    }
    CruxMiniDumpWriteDumpFn fn =
        (CruxMiniDumpWriteDumpFn)(void*)GetProcAddress(mod, "MiniDumpWriteDump");
    if (!fn) {
        DWORD err = GetLastError();
        FreeLibrary(mod);
        __atomic_store_n(&crux_crash_busy, 0, __ATOMIC_RELEASE);
        return err ? (int)err : (int)ERROR_PROC_NOT_FOUND;
    }
    PSECURITY_DESCRIPTOR sd = crux_crash_owner_only_sd();
    HANDLE req_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    HANDLE done_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!req_ev || !done_ev || !sd) {
        DWORD err = GetLastError();
        if (req_ev) {
            CloseHandle(req_ev);
        }
        if (done_ev) {
            CloseHandle(done_ev);
        }
        if (sd) {
            LocalFree(sd);
        }
        FreeLibrary(mod);
        __atomic_store_n(&crux_crash_busy, 0, __ATOMIC_RELEASE);
        return err ? (int)err : (int)ERROR_OUTOFMEMORY;
    }
    crux_crash_sd = sd;
    crux_crash_worker_stuck = 0;
    crux_dbghelp_mod = mod;
    crux_minidump_fn = fn;
    crux_crash_dump_kind = dump_kind;
    crux_crash_keep_last = keep_last;
    crux_crash_req_ev = req_ev;
    crux_crash_done_ev = done_ev;
    memset(&crux_crash_req, 0, sizeof(crux_crash_req));

    HANDLE th = CreateThread(NULL, 0, crux_crash_worker, NULL, 0, NULL);
    if (!th) {
        DWORD err = GetLastError();
        CloseHandle(req_ev);
        CloseHandle(done_ev);
        FreeLibrary(mod);
        LocalFree(sd);
        crux_crash_sd = NULL;
        crux_dbghelp_mod = NULL;
        crux_minidump_fn = NULL;
        crux_crash_req_ev = NULL;
        crux_crash_done_ev = NULL;
        __atomic_store_n(&crux_crash_busy, 0, __ATOMIC_RELEASE);
        return err ? (int)err : (int)ERROR_OUTOFMEMORY;
    }
    crux_crash_thread = th;
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    crux_crash_stack_init();
    crux_rt_set_thread_stack_init_hook(crux_crash_stack_init);
    crux_prev_filter = SetUnhandledExceptionFilter(crux_unhandled_exception_filter);
    crux_crash_installed = 1;
    __atomic_store_n(&crux_crash_busy, 0, __ATOMIC_RELEASE);
    return 0;
}

int crux_rt_crash_dump_now(const char* dir_utf8, size_t dir_len, int dump_kind,
                           uint32_t keep_last) {
    wchar_t dir_w[CRUX_CRASH_DIR_CAP];
    int dir_err = crux_utf8_to_wide_dir(dir_utf8, dir_len, dir_w, CRUX_CRASH_DIR_CAP);
    if (dir_err != 0) {
        return dir_err;
    }
    while (__atomic_exchange_n(&crux_crash_busy, 1, __ATOMIC_ACQUIRE) != 0) {}
    HMODULE temp_mod = NULL;
    CruxMiniDumpWriteDumpFn fn = crux_minidump_fn;
    if (!fn) {
        temp_mod = LoadLibraryExW(L"dbghelp.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!temp_mod) {
            DWORD err = GetLastError();
            __atomic_store_n(&crux_crash_busy, 0, __ATOMIC_RELEASE);
            return err ? (int)err : (int)ERROR_MOD_NOT_FOUND;
        }
        fn = (CruxMiniDumpWriteDumpFn)(void*)GetProcAddress(temp_mod, "MiniDumpWriteDump");
        if (!fn) {
            DWORD err = GetLastError();
            FreeLibrary(temp_mod);
            __atomic_store_n(&crux_crash_busy, 0, __ATOMIC_RELEASE);
            return err ? (int)err : (int)ERROR_PROC_NOT_FOUND;
        }
    }
    int res = 0;
    if (crux_crash_installed && crux_crash_req_ev && crux_crash_done_ev) {
        if (crux_crash_worker_stuck) {
            // The late `done` of the request that timed out: only then is the thread free.
            if (WaitForSingleObject(crux_crash_done_ev, 0) != WAIT_OBJECT_0) {
                __atomic_store_n(&crux_crash_busy, 0, __ATOMIC_RELEASE);
                return (int)ERROR_BUSY;
            }
            crux_crash_worker_stuck = 0;
        }
        wcsncpy(crux_crash_req_dir_w, dir_w, CRUX_CRASH_DIR_CAP - 1);
        crux_crash_req_dir_w[CRUX_CRASH_DIR_CAP - 1] = L'\0';
        crux_crash_req.tid = GetCurrentThreadId();
        crux_crash_req.ep = NULL;
        crux_crash_req.dir_w = crux_crash_req_dir_w;
        crux_crash_req.sd = crux_crash_sd;
        crux_crash_req.dump_kind = dump_kind;
        crux_crash_req.keep_last = keep_last;
        crux_crash_req.quit = 0;
        crux_crash_req.err = 0;
        SetEvent(crux_crash_req_ev);
        // Bounded (RO review 10): a dump thread stuck in dbghelp or on a locked file cannot
        // hang the caller.
        if (WaitForSingleObject(crux_crash_done_ev, CRUX_CRASH_WAIT_MS) == WAIT_OBJECT_0) {
            res = crux_crash_req.err;
        } else {
            crux_crash_worker_stuck = 1;
            res = (int)ERROR_TIMEOUT;
        }
    } else {
        PSECURITY_DESCRIPTOR sd = crux_crash_owner_only_sd();
        CruxCrashRequest req;
        req.tid = GetCurrentThreadId();
        req.ep = NULL;
        req.dir_w = dir_w;
        req.sd = sd;
        req.dump_kind = dump_kind;
        req.keep_last = keep_last;
        req.quit = 0;
        req.err = 0;
        res = crux_execute_dump_request(&req, fn);
        if (sd) {
            LocalFree(sd);
        }
    }
    if (temp_mod) {
        FreeLibrary(temp_mod);
    }
    __atomic_store_n(&crux_crash_busy, 0, __ATOMIC_RELEASE);
    return res;
}

void crux_rt_crash_uninstall(void) {
    while (__atomic_exchange_n(&crux_crash_busy, 1, __ATOMIC_ACQUIRE) != 0) {}
    if (!crux_crash_installed) {
        __atomic_store_n(&crux_crash_busy, 0, __ATOMIC_RELEASE);
        return;
    }
    SetUnhandledExceptionFilter(crux_prev_filter);
    crux_prev_filter = NULL;
    crux_rt_set_thread_stack_init_hook(NULL);
    int worker_exited = 1;
    if (crux_crash_thread && crux_crash_req_ev && crux_crash_done_ev) {
        if (crux_crash_worker_stuck && WaitForSingleObject(crux_crash_done_ev, 0) == WAIT_OBJECT_0) {
            crux_crash_worker_stuck = 0;
        }
        crux_crash_req.quit = 1;
        SetEvent(crux_crash_req_ev);
        worker_exited = WaitForSingleObject(crux_crash_thread, 5000) == WAIT_OBJECT_0;
        CloseHandle(crux_crash_thread);
    }
    if (worker_exited) {
        if (crux_crash_req_ev) {
            CloseHandle(crux_crash_req_ev);
        }
        if (crux_crash_done_ev) {
            CloseHandle(crux_crash_done_ev);
        }
        if (crux_dbghelp_mod) {
            FreeLibrary(crux_dbghelp_mod);
        }
        if (crux_crash_sd) {
            LocalFree(crux_crash_sd);
        }
    }
    // else: a dump thread still inside dbghelp keeps its events, module and DACL (leaked, never
    // freed under it).
    crux_crash_sd = NULL;
    crux_crash_worker_stuck = 0;
    crux_crash_thread = NULL;
    crux_crash_req_ev = NULL;
    crux_crash_done_ev = NULL;
    crux_dbghelp_mod = NULL;
    crux_minidump_fn = NULL;
    crux_crash_dir_w[0] = L'\0';
    crux_crash_installed = 0;
    __atomic_store_n(&crux_crash_busy, 0, __ATOMIC_RELEASE);
}

#else

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>

#define CRUX_CRASH_ERR_NOT_EXE (-1)
#define CRUX_CRASH_ERR_ALREADY (-2)
#define CRUX_CRASH_ERR_INVALID (-3)
// Per-thread signal stack (the handler runs here when the thread's own stack overflowed).
#define CRUX_CRASH_ALTSTACK_SIZE (64 * 1024)
// How far below a thread's lowest stack address a fault still counts as an overflow: the main
// thread's guard gap (Linux stack_guard_gap, 256 pages) and one large frame past it.
#define CRUX_CRASH_GUARD_SLACK (1024 * 1024)
// Report names: <16 hex ns timestamp>-<pid>-<6-digit seq>.txt (as the Windows <name>.dmp).
#define CRUX_CRASH_NAME_CAP 64

static int crux_crash_installed = 0;
static char crux_crash_dir_posix[1024];
static uint32_t crux_crash_keep_last = 5;
static uint64_t crux_crash_seq = 0;
static stack_t crux_prev_altstack;
static int crux_have_prev_altstack = 0;
static void* crux_install_altstack = NULL;
static pthread_key_t crux_altstack_key;
static int crux_altstack_key_ok = 0;
static struct sigaction crux_old_segv, crux_old_bus, crux_old_ill, crux_old_fpe, crux_old_abrt;
// Each signal stack this file maps starts with this header: the owning thread's stack [lo, hi)
// for the P0007 test, recorded by the stack-init hook (never in the handler: pthread_getattr_np
// is not async-signal-safe). The handler finds it through sigaltstack (the bottom of the stack
// it runs on, so always mapped); a foreign signal stack fails the magic check. Not __thread: the
// runtime object is linked into shared libraries too, where local-exec TLS cannot link.
#define CRUX_ALTSTACK_MAGIC 0x6372757873746b31ULL // "cruxstk1"
typedef struct CruxAltstackHeader {
    uint64_t magic;
    uintptr_t lo;
    uintptr_t hi;
    uint64_t check; // magic ^ lo ^ hi
} CruxAltstackHeader;

static void crux_write_fd_str(int fd, const char* s) {
    size_t len = 0;
    while (s[len]) {
        ++len;
    }
    while (len > 0) {
        ssize_t w = write(fd, s, len);
        if (w <= 0) {
            break;
        }
        s += w;
        len -= (size_t)w;
    }
}

// `val` in decimal or lower-case hex, at least `width` digits (zero padded).
static void crux_fmt_u64(char* out, uint64_t val, int hex, int width) {
    char tmp[32];
    int n = 0;
    if (hex) {
        do {
            unsigned d = (unsigned)(val & 0xFU);
            tmp[n++] = (char)(d < 10 ? ('0' + d) : ('a' + (d - 10)));
            val >>= 4;
        } while (val);
    } else {
        do {
            tmp[n++] = (char)('0' + (val % 10));
            val /= 10;
        } while (val);
    }
    while (n < width && n < (int)sizeof(tmp)) {
        tmp[n++] = '0';
    }
    for (int i = 0; i < n; ++i) {
        out[i] = tmp[n - 1 - i];
    }
    out[n] = '\0';
}

// Async-signal-safe: a fresh report name (clock_gettime, getpid and an atomic are all safe).
static void crux_crash_name(char* out) {
    struct timespec ts;
    uint64_t ns = 0;
    if (clock_gettime(CLOCK_REALTIME, &ts) == 0) {
        ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
    }
    uint64_t seq = __atomic_add_fetch(&crux_crash_seq, 1, __ATOMIC_RELAXED);
    char part[32];
    size_t n = 0;
    crux_fmt_u64(part, ns, 1, 16);
    for (size_t i = 0; part[i]; ++i) {
        out[n++] = part[i];
    }
    out[n++] = '-';
    crux_fmt_u64(part, (uint64_t)getpid(), 0, 1);
    for (size_t i = 0; part[i]; ++i) {
        out[n++] = part[i];
    }
    out[n++] = '-';
    crux_fmt_u64(part, seq, 0, 6);
    for (size_t i = 0; part[i]; ++i) {
        out[n++] = part[i];
    }
    const char* suffix = ".txt";
    for (size_t i = 0; suffix[i]; ++i) {
        out[n++] = suffix[i];
    }
    out[n] = '\0';
}

// `<dir>/<name>` into `path` (cap bytes); 0 when it does not fit.
static int crux_crash_join(char* path, size_t cap, const char* dir, const char* name) {
    size_t n = 0;
    for (size_t i = 0; dir[i]; ++i) {
        if (n + 1 >= cap) {
            return 0;
        }
        path[n++] = dir[i];
    }
    if (n + 1 >= cap) {
        return 0;
    }
    path[n++] = '/';
    for (size_t i = 0; name[i]; ++i) {
        if (n + 1 >= cap) {
            return 0;
        }
        path[n++] = name[i];
    }
    path[n] = '\0';
    return 1;
}

// Whether `name` is a std-generated report name (only those are ever pruned).
static int crux_crash_is_report_name(const char* name) {
    size_t i = 0;
    for (; i < 16; ++i) {
        char c = name[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return 0;
        }
    }
    if (name[i++] != '-') {
        return 0;
    }
    size_t digits = 0;
    while (name[i] >= '0' && name[i] <= '9') {
        ++i;
        ++digits;
    }
    if (digits == 0 || name[i++] != '-') {
        return 0;
    }
    digits = 0;
    while (name[i] >= '0' && name[i] <= '9') {
        ++i;
        ++digits;
    }
    return digits >= 6 && strcmp(name + i, ".txt") == 0;
}

static int crux_crash_name_cmp(const void* a, const void* b) {
    return strcmp((const char*)a, (const char*)b);
}

// Keeps the newest `keep` std-generated reports in `dir` (names sort by timestamp first).
// keep == 0 keeps everything. Never runs in the signal handler (opendir / qsort allocate).
static void crux_prune_crash_dir_posix(const char* dir, uint32_t keep) {
    if (keep == 0 || !dir || !dir[0]) {
        return;
    }
    DIR* d = opendir(dir);
    if (!d) {
        return;
    }
    char (*names)[CRUX_CRASH_NAME_CAP] = NULL;
    size_t count = 0;
    size_t cap = 0;
    struct dirent* e;
    while ((e = readdir(d)) != NULL) {
        if (strlen(e->d_name) >= CRUX_CRASH_NAME_CAP || !crux_crash_is_report_name(e->d_name)) {
            continue;
        }
        if (count == cap) {
            size_t next = cap ? cap * 2 : 16;
            void* grown = realloc(names, next * CRUX_CRASH_NAME_CAP);
            if (!grown) {
                break;
            }
            names = grown;
            cap = next;
        }
        memcpy(names[count], e->d_name, strlen(e->d_name) + 1);
        ++count;
    }
    closedir(d);
    if (count > keep) {
        qsort(names, count, CRUX_CRASH_NAME_CAP, crux_crash_name_cmp);
        for (size_t i = 0; i < count - keep; ++i) {
            char path[1152];
            if (crux_crash_join(path, sizeof(path), dir, names[i]) && unlink(path) != 0) {
                break; // a file we may not remove stays the oldest: stop, never spin
            }
        }
    }
    free(names);
}

static void crux_altstack_free(void* stack) {
    if (stack) {
        stack_t off;
        memset(&off, 0, sizeof(off));
        off.ss_flags = SS_DISABLE;
        sigaltstack(&off, NULL);
        munmap(stack, CRUX_CRASH_ALTSTACK_SIZE);
    }
}

static void crux_record_stack_bounds(CruxAltstackHeader* h) {
    uintptr_t lo = 0;
    uintptr_t hi = 0;
#if defined(__linux__)
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) == 0) {
        void* addr = NULL;
        size_t size = 0;
        if (pthread_attr_getstack(&attr, &addr, &size) == 0 && addr && size) {
            lo = (uintptr_t)addr;
            hi = (uintptr_t)addr + size;
        }
        pthread_attr_destroy(&attr);
    }
#elif defined(__APPLE__)
    hi = (uintptr_t)pthread_get_stackaddr_np(pthread_self());
    size_t size = pthread_get_stacksize_np(pthread_self());
    lo = (hi && size) ? hi - size : 0;
    if (!lo) {
        hi = 0;
    }
#endif
    h->lo = lo;
    h->hi = hi;
    h->magic = CRUX_ALTSTACK_MAGIC;
    h->check = CRUX_ALTSTACK_MAGIC ^ (uint64_t)lo ^ (uint64_t)hi;
}

// The header at the bottom of the signal stack this thread has registered, or NULL when it is
// not one this file mapped. Async-signal-safe (one syscall, reads of the registered stack).
static CruxAltstackHeader* crux_current_altstack_header(void) {
    stack_t cur;
    if (sigaltstack(NULL, &cur) != 0 || (cur.ss_flags & SS_DISABLE) != 0 || !cur.ss_sp ||
        cur.ss_size < sizeof(CruxAltstackHeader)) {
        return NULL;
    }
    CruxAltstackHeader* h = (CruxAltstackHeader*)cur.ss_sp;
    if (h->magic != CRUX_ALTSTACK_MAGIC ||
        h->check != (CRUX_ALTSTACK_MAGIC ^ (uint64_t)h->lo ^ (uint64_t)h->hi)) {
        return NULL;
    }
    return h;
}

// Maps a signal stack whose header holds the calling thread's stack bounds; NULL on failure.
static void* crux_altstack_map(void) {
    void* stack = mmap(NULL, CRUX_CRASH_ALTSTACK_SIZE, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (stack == MAP_FAILED) {
        return NULL;
    }
    crux_record_stack_bounds((CruxAltstackHeader*)stack);
    return stack;
}

// The stack-init hook (std threads in run_job; thread::adopt_current): gives the thread its own
// signal stack holding its stack bounds, freed at thread exit (RO review 6). Idempotent: a
// thread on one of ours refreshes the bounds; a foreign signal stack is kept as is.
static void crux_crash_stack_init(void) {
    stack_t cur;
    if (sigaltstack(NULL, &cur) == 0 && (cur.ss_flags & SS_DISABLE) == 0) {
        CruxAltstackHeader* h = crux_current_altstack_header();
        if (h) {
            crux_record_stack_bounds(h);
        }
        return;
    }
    void* stack = crux_altstack_map();
    if (!stack) {
        return;
    }
    stack_t ss;
    memset(&ss, 0, sizeof(ss));
    ss.ss_sp = stack;
    ss.ss_size = CRUX_CRASH_ALTSTACK_SIZE;
    if (sigaltstack(&ss, NULL) != 0) {
        munmap(stack, CRUX_CRASH_ALTSTACK_SIZE);
        return;
    }
    if (crux_altstack_key_ok) {
        pthread_setspecific(crux_altstack_key, stack);
    }
}

// P0007 = a SIGSEGV / SIGBUS whose address lies in, or just below, the faulting thread's stack.
// Not the si_code: main-thread guard-gap faults are SEGV_MAPERR and a write to a read-only page
// is SEGV_ACCERR (RO review 7).
static int crux_is_stack_overflow(int signo, const siginfo_t* info) {
    if ((signo != SIGSEGV && signo != SIGBUS) || !info) {
        return 0;
    }
    const CruxAltstackHeader* h = crux_current_altstack_header();
    if (!h || h->hi == 0) {
        return 0;
    }
    uintptr_t addr = (uintptr_t)info->si_addr;
    uintptr_t floor = h->lo > CRUX_CRASH_GUARD_SLACK ? h->lo - CRUX_CRASH_GUARD_SLACK : 0;
    return addr >= floor && addr < h->hi;
}

static void crux_posix_crash_handler(int signo, siginfo_t* info, void* uctx) {
    (void)uctx;
    int saved_errno = errno;
    char name[CRUX_CRASH_NAME_CAP];
    char path[1152];
    crux_crash_name(name);
    int fd = -1;
    if (crux_crash_join(path, sizeof(path), crux_crash_dir_posix, name)) {
        fd = open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
    }
    char num[32];
    char addr[32];
    crux_fmt_u64(num, (uint64_t)signo, 0, 1);
    crux_fmt_u64(addr, info ? (uint64_t)(uintptr_t)info->si_addr : 0, 1, 1);
    const int so = crux_is_stack_overflow(signo, info);

    if (fd >= 0) {
        crux_write_fd_str(fd, "crux-crash-1\nsignal=");
        crux_write_fd_str(fd, num);
        crux_write_fd_str(fd, "\naddress=0x");
        crux_write_fd_str(fd, addr);
        crux_write_fd_str(fd, "\n");
        if (so) {
            crux_write_fd_str(fd, "error=P0007 stack overflow\n");
        }
        close(fd);
    }
    crux_write_fd_str(STDERR_FILENO, "crux-crash-1 signal=");
    crux_write_fd_str(STDERR_FILENO, num);
    if (so) {
        crux_write_fd_str(STDERR_FILENO, " P0007 stack overflow");
    }
    crux_write_fd_str(STDERR_FILENO, "\n");

    // Re-raise under the previous disposition (SIG_DFL unless someone else had one) so a core
    // is written when policy allows and the parent sees WIFSIGNALED (RO review 8). The signal
    // stays blocked until this handler returns; a hardware fault re-executes into the same
    // signal, a raised one (abort) is delivered pending.
    const struct sigaction* old = signo == SIGSEGV  ? &crux_old_segv
                                  : signo == SIGBUS ? &crux_old_bus
                                  : signo == SIGILL ? &crux_old_ill
                                  : signo == SIGFPE ? &crux_old_fpe
                                                    : &crux_old_abrt;
    if (sigaction(signo, old, NULL) != 0) {
        struct sigaction dfl;
        memset(&dfl, 0, sizeof(dfl));
        dfl.sa_handler = SIG_DFL;
        sigemptyset(&dfl.sa_mask);
        sigaction(signo, &dfl, NULL);
    }
    raise(signo);
    errno = saved_errno;
}

int crux_rt_crash_install(const char* dir_utf8, size_t dir_len, int dump_kind, uint32_t keep_last) {
    (void)dump_kind;
    if (crux_rt_is_executable() == 0) {
        return CRUX_CRASH_ERR_NOT_EXE;
    }
    if (crux_crash_installed) {
        return CRUX_CRASH_ERR_ALREADY;
    }
    if (!dir_utf8 || dir_len == 0 || dir_len >= sizeof(crux_crash_dir_posix) ||
        memchr(dir_utf8, '\0', dir_len) != NULL) {
        return CRUX_CRASH_ERR_INVALID;
    }
    memcpy(crux_crash_dir_posix, dir_utf8, dir_len);
    crux_crash_dir_posix[dir_len] = '\0';
    while (dir_len > 1 && crux_crash_dir_posix[dir_len - 1] == '/') {
        crux_crash_dir_posix[--dir_len] = '\0';
    }
    crux_crash_keep_last = keep_last;
    // Room for this run's fault report within keep_last (the handler cannot prune).
    crux_prune_crash_dir_posix(crux_crash_dir_posix, keep_last > 1 ? keep_last - 1 : keep_last);

    if (!crux_altstack_key_ok && pthread_key_create(&crux_altstack_key, crux_altstack_free) == 0) {
        crux_altstack_key_ok = 1;
    }
    // The installing thread: its own signal stack, restored at uninstall.
    void* stack = crux_altstack_map();
    if (!stack) {
        return errno ? errno : ENOMEM;
    }
    stack_t ss;
    memset(&ss, 0, sizeof(ss));
    ss.ss_sp = stack;
    ss.ss_size = CRUX_CRASH_ALTSTACK_SIZE;
    if (sigaltstack(&ss, &crux_prev_altstack) != 0) {
        int err = errno;
        munmap(stack, CRUX_CRASH_ALTSTACK_SIZE);
        return err;
    }
    crux_install_altstack = stack;
    crux_have_prev_altstack = 1;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = crux_posix_crash_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_ONSTACK | SA_SIGINFO | SA_RESETHAND;
    sigaction(SIGSEGV, &sa, &crux_old_segv);
    sigaction(SIGBUS, &sa, &crux_old_bus);
    sigaction(SIGILL, &sa, &crux_old_ill);
    sigaction(SIGFPE, &sa, &crux_old_fpe);
    sigaction(SIGABRT, &sa, &crux_old_abrt);
    // std threads (run_job) and adopted threads get their own signal stack (RO review 6).
    crux_rt_set_thread_stack_init_hook(crux_crash_stack_init);
    crux_crash_installed = 1;
    return 0;
}

int crux_rt_crash_dump_now(const char* dir_utf8, size_t dir_len, int dump_kind,
                           uint32_t keep_last) {
    (void)dump_kind;
    if (!dir_utf8 || dir_len == 0 || dir_len >= 1024 || memchr(dir_utf8, '\0', dir_len) != NULL) {
        return CRUX_CRASH_ERR_INVALID;
    }
    char dir[1024];
    memcpy(dir, dir_utf8, dir_len);
    dir[dir_len] = '\0';
    while (dir_len > 1 && dir[dir_len - 1] == '/') {
        dir[--dir_len] = '\0';
    }
    char name[CRUX_CRASH_NAME_CAP];
    char path[1152];
    crux_crash_name(name);
    if (!crux_crash_join(path, sizeof(path), dir, name)) {
        return CRUX_CRASH_ERR_INVALID;
    }
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) {
        return errno;
    }
    crux_write_fd_str(fd, "crux-crash-1\ndump=manual\n");
    close(fd);
    // While the handler is installed, keep one slot for a fault report.
    uint32_t keep = keep_last;
    if (crux_crash_installed && keep > 1) {
        keep -= 1;
    }
    crux_prune_crash_dir_posix(dir, keep);
    return 0;
}

void crux_rt_crash_uninstall(void) {
    if (!crux_crash_installed) {
        return;
    }
    crux_rt_set_thread_stack_init_hook(NULL);
    sigaction(SIGSEGV, &crux_old_segv, NULL);
    sigaction(SIGBUS, &crux_old_bus, NULL);
    sigaction(SIGILL, &crux_old_ill, NULL);
    sigaction(SIGFPE, &crux_old_fpe, NULL);
    sigaction(SIGABRT, &crux_old_abrt, NULL);
    if (crux_have_prev_altstack) {
        if (sigaltstack(&crux_prev_altstack, NULL) == 0 && crux_install_altstack) {
            munmap(crux_install_altstack, CRUX_CRASH_ALTSTACK_SIZE);
        }
        crux_install_altstack = NULL;
        crux_have_prev_altstack = 0;
    }
    crux_crash_installed = 0;
}

#endif
