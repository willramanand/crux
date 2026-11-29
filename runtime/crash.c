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

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

#define CRUX_CRASH_ERR_NOT_EXE (-1)
#define CRUX_CRASH_ERR_ALREADY (-2)
#define CRUX_CRASH_ERR_INVALID (-3)

static int crux_crash_installed = 0;
static char crux_crash_dir_posix[1024];
static uint32_t crux_crash_keep_last = 5;
static char crux_crash_altstack[65536];
static stack_t crux_prev_altstack;
static int crux_have_prev_altstack = 0;
static struct sigaction crux_old_segv, crux_old_bus, crux_old_ill, crux_old_fpe, crux_old_abrt;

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

static void crux_fmt_u64(char* out, uint64_t val, int hex) {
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
    for (int i = 0; i < n; ++i) {
        out[i] = tmp[n - 1 - i];
    }
    out[n] = '\0';
}

static void crux_posix_crash_handler(int signo, siginfo_t* info, void* uctx) {
    (void)uctx;
    char path[1152];
    size_t dlen = 0;
    while (crux_crash_dir_posix[dlen] && dlen + 1 < sizeof(crux_crash_dir_posix)) {
        path[dlen] = crux_crash_dir_posix[dlen];
        ++dlen;
    }
    path[dlen++] = '/';
    char pid_buf[32];
    crux_fmt_u64(pid_buf, (uint64_t)getpid(), 0);
    for (size_t i = 0; pid_buf[i] && dlen + 16 < sizeof(path); ++i) {
        path[dlen++] = pid_buf[i];
    }
    const char* suffix = ".txt";
    for (size_t i = 0; suffix[i]; ++i) {
        path[dlen++] = suffix[i];
    }
    path[dlen] = '\0';

    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    char num[32];
    char addr[32];
    crux_fmt_u64(num, (uint64_t)signo, 0);
    crux_fmt_u64(addr, info ? (uint64_t)(uintptr_t)info->si_addr : 0, 1);

    if (fd >= 0) {
        crux_write_fd_str(fd, "crux-crash-1\nsignal=");
        crux_write_fd_str(fd, num);
        crux_write_fd_str(fd, "\naddress=0x");
        crux_write_fd_str(fd, addr);
        crux_write_fd_str(fd, "\n");
        if (signo == SIGSEGV && info && info->si_code == SEGV_ACCERR) {
            crux_write_fd_str(fd, "error=P0007 stack overflow\n");
        }
        close(fd);
    }
    crux_write_fd_str(STDERR_FILENO, "crux-crash-1 signal=");
    crux_write_fd_str(STDERR_FILENO, num);
    if (signo == SIGSEGV && info && info->si_code == SEGV_ACCERR) {
        crux_write_fd_str(STDERR_FILENO, " P0007 stack overflow");
    }
    crux_write_fd_str(STDERR_FILENO, "\n");
    _exit(128 + signo);
}

int crux_rt_crash_install(const char* dir_utf8, size_t dir_len, int dump_kind, uint32_t keep_last) {
    (void)dump_kind;
    if (crux_rt_is_executable() == 0) {
        return CRUX_CRASH_ERR_NOT_EXE;
    }
    if (crux_crash_installed) {
        return CRUX_CRASH_ERR_ALREADY;
    }
    if (!dir_utf8 || dir_len == 0 || dir_len >= sizeof(crux_crash_dir_posix)) {
        return CRUX_CRASH_ERR_INVALID;
    }
    memcpy(crux_crash_dir_posix, dir_utf8, dir_len);
    crux_crash_dir_posix[dir_len] = '\0';
    crux_crash_keep_last = keep_last;

    stack_t ss;
    ss.ss_sp = crux_crash_altstack;
    ss.ss_size = sizeof(crux_crash_altstack);
    ss.ss_flags = 0;
    if (sigaltstack(&ss, &crux_prev_altstack) != 0) {
        return errno;
    }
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
    crux_crash_installed = 1;
    return 0;
}

int crux_rt_crash_dump_now(const char* dir_utf8, size_t dir_len, int dump_kind,
                           uint32_t keep_last) {
    (void)dump_kind;
    (void)keep_last;
    if (!dir_utf8 || dir_len == 0 || dir_len >= 1024) {
        return CRUX_CRASH_ERR_INVALID;
    }
    char path[1152];
    memcpy(path, dir_utf8, dir_len);
    snprintf(path + dir_len, sizeof(path) - dir_len, "/%ld.txt", (long)getpid());
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0) {
        return errno;
    }
    crux_write_fd_str(fd, "crux-crash-1\ndump=manual\n");
    close(fd);
    return 0;
}

void crux_rt_crash_uninstall(void) {
    if (!crux_crash_installed) {
        return;
    }
    sigaction(SIGSEGV, &crux_old_segv, NULL);
    sigaction(SIGBUS, &crux_old_bus, NULL);
    sigaction(SIGILL, &crux_old_ill, NULL);
    sigaction(SIGFPE, &crux_old_fpe, NULL);
    sigaction(SIGABRT, &crux_old_abrt, NULL);
    if (crux_have_prev_altstack) {
        sigaltstack(&crux_prev_altstack, NULL);
        crux_have_prev_altstack = 0;
    }
    crux_crash_installed = 0;
}

#endif
