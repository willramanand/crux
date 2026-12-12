#include "crux.hpp"
#include "process_tuning.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <sys/stat.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <csignal>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#ifndef _WIN32
extern char** environ;
#endif

namespace crux {
namespace {
using File = std::unique_ptr<FILE, decltype(&std::fclose)>;
File temporary() {
    FILE* file = nullptr;
#ifdef _WIN32
    if (::tmpfile_s(&file)) {
        throw std::runtime_error("cannot create a temporary tool-output stream");
    }
#else
    file = std::tmpfile();
#endif
    if (!file) {
        throw std::runtime_error("cannot create a temporary tool-output stream");
    }
#ifndef _WIN32
    const int fd = fileno(file);
    if (fd >= 0) {
        const int flags = ::fcntl(fd, F_GETFD);
        if (flags >= 0) {
            (void)::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
        }
    }
#endif
    return File(file, &std::fclose);
}
// Windows: a watched capture is a named delete-on-close file, so the watch can open its own
// descriptor (its own read position) on it; a tmpfile stream cannot be reopened. POSIX: the
// watch reads the tmpfile with pread, so any capture works.
File watched_temporary(std::wstring& path) {
#ifdef _WIN32
    for (int attempt = 0; attempt < 16; ++attempt) {
        std::array<wchar_t, L_tmpnam_s> name{};
        if (_wtmpnam_s(name.data(), name.size())) {
            break;
        }
        int fd = -1;
        if (_wsopen_s(&fd, name.data(),
                      _O_CREAT | _O_EXCL | _O_RDWR | _O_BINARY | _O_TEMPORARY | _O_NOINHERIT,
                      _SH_DENYNO, _S_IREAD | _S_IWRITE) != 0) {
            continue; // the name was taken meanwhile
        }
        FILE* file = _fdopen(fd, "w+b");
        if (!file) {
            _close(fd);
            break;
        }
        path = name.data();
        return File(file, &std::fclose);
    }
    throw std::runtime_error("cannot create a temporary tool-output stream");
#else
    (void)path;
    return temporary();
#endif
}
int descriptor(FILE* file) {
#ifdef _WIN32
    return _fileno(file);
#else
    return fileno(file);
#endif
}
std::string timeout_text(unsigned timeout_ms) {
    return timeout_ms >= 1000 && timeout_ms % 1000 == 0 ? std::to_string(timeout_ms / 1000) + " s"
                                                        : std::to_string(timeout_ms) + " ms";
}
std::string contents(FILE* file, size_t limit, bool& truncated, bool tail) {
    bool skipped = false;
    if (tail) {
        // Start `limit` bytes before the end (the whole stream when it fits).
        if (std::fseek(file, 0, SEEK_END) != 0) {
            throw std::runtime_error("cannot seek captured tool output");
        }
        const long size = std::ftell(file);
        if (size < 0) {
            throw std::runtime_error("cannot size captured tool output");
        }
        const auto length = static_cast<size_t>(size);
        const size_t skip = length > limit ? length - limit : 0;
        skipped = skip > 0;
        truncated = truncated || skipped;
        // H1.6b: one byte before the cut too, so a cut exactly at a line start keeps that line.
        if (std::fseek(file, static_cast<long>(skipped ? skip - 1 : 0), SEEK_SET) != 0) {
            throw std::runtime_error("cannot seek captured tool output");
        }
    } else if (std::fseek(file, 0, SEEK_SET) != 0) {
        throw std::runtime_error("cannot seek captured tool output");
    }
    std::array<char, 4096> buffer{};
    std::string result;
    const size_t read_limit = skipped ? limit + 1 : limit;
    while (!std::feof(file) && !std::ferror(file)) {
        const auto count = std::fread(buffer.data(), 1, buffer.size(), file);
        const auto available = read_limit - result.size();
        result.append(buffer.data(), std::min(count, available));
        if (count > available) {
            truncated = true;
            break;
        }
        if (count == 0) {
            break;
        }
    }
    if (std::ferror(file)) {
        throw std::runtime_error("cannot read captured tool output");
    }
    if (tail && skipped) {
        // The cut may land mid-line or mid UTF-8 sequence: start at the next line, or, with no
        // line break in the tail, at the next UTF-8 lead byte, so the kept text stays valid.
        // result[0] is the byte before the cut (not part of the kept tail).
        const auto line = result.find('\n');
        size_t start = line == std::string::npos ? 1 : line + 1;
        if (line == std::string::npos) {
            while (start < result.size() &&
                   (static_cast<unsigned char>(result[start]) & 0xC0) == 0x80) {
                ++start;
            }
        }
        result.erase(0, start);
    }
    return result;
}
// Reads what the child appends to a capture file while it runs, through its own file position
// (Windows: its own descriptor on the named file; POSIX: pread), so the child's shared write
// position never moves.
class CaptureReader {
    int fd = -1;
#ifdef _WIN32
    bool owned = false;
#else
    off_t offset = 0;
#endif

  public:
    CaptureReader(int descriptor, const std::wstring& path) {
#ifdef _WIN32
        (void)descriptor;
        // _O_TEMPORARY = the delete share the writer's delete-on-close handle requires.
        owned = _wsopen_s(&fd, path.c_str(), _O_RDONLY | _O_BINARY | _O_TEMPORARY | _O_NOINHERIT,
                          _SH_DENYNO, 0) == 0;
        if (!owned) {
            fd = -1;
        }
#else
        (void)path;
        fd = descriptor;
#endif
    }
    CaptureReader(const CaptureReader&) = delete;
    CaptureReader& operator=(const CaptureReader&) = delete;
    CaptureReader(CaptureReader&&) = delete;
    CaptureReader& operator=(CaptureReader&&) = delete;
    ~CaptureReader() {
#ifdef _WIN32
        if (owned) {
            _close(fd);
        }
#endif
    }
    // Everything appended since the last call, handed to `watch` in chunks.
    void drain(const std::function<void(std::string_view)>& watch) {
        if (fd < 0) {
            return;
        }
        std::array<char, 16384> buffer{};
        for (;;) {
#ifdef _WIN32
            const int count = _read(fd, buffer.data(), static_cast<unsigned>(buffer.size()));
#else
            const auto count = ::pread(fd, buffer.data(), buffer.size(), offset);
#endif
            if (count <= 0) {
                return;
            }
#ifndef _WIN32
            offset += count;
#endif
            watch(std::string_view(buffer.data(), static_cast<size_t>(count)));
        }
    }
}; // The watch thread of one capture: drains the output file every 50 ms and once more after
// the child exits (joined on every exit path, a launch failure included).
class CaptureWatch {
    std::mutex mutex;
    std::condition_variable wake;
    bool finished = false;
    std::thread thread;

  public:
    CaptureWatch(int descriptor, const std::wstring& path,
                 const std::function<void(std::string_view)>& watch) {
        thread = std::thread([this, descriptor, &path, &watch] {
            CaptureReader reader(descriptor, path);
            std::unique_lock lock(mutex);
            for (;;) {
                const bool last = finished;
                lock.unlock();
                reader.drain(watch);
                lock.lock();
                if (last) {
                    return;
                }
                wake.wait_for(lock, std::chrono::milliseconds(50));
            }
        });
    }
    CaptureWatch(const CaptureWatch&) = delete;
    CaptureWatch& operator=(const CaptureWatch&) = delete;
    CaptureWatch(CaptureWatch&&) = delete;
    CaptureWatch& operator=(CaptureWatch&&) = delete;
    ~CaptureWatch() {
        {
            const std::lock_guard lock(mutex);
            finished = true;
        }
        wake.notify_all();
        thread.join();
    }
};
#ifdef _WIN32
struct HandleGuard {
    HANDLE handle = nullptr;
    HandleGuard() = default;
    explicit HandleGuard(HANDLE value) : handle(value) {}
    HandleGuard(const HandleGuard&) = delete;
    HandleGuard& operator=(const HandleGuard&) = delete;
    HandleGuard(HandleGuard&& other) noexcept : handle(other.handle) {
        other.handle = nullptr;
    }
    HandleGuard& operator=(HandleGuard&& other) noexcept {
        if (this != &other) {
            if (handle != nullptr && handle != INVALID_HANDLE_VALUE) {
                CloseHandle(handle);
            }
            handle = other.handle;
            other.handle = nullptr;
        }
        return *this;
    }
    ~HandleGuard() {
        if (handle != nullptr && handle != INVALID_HANDLE_VALUE) {
            CloseHandle(handle);
        }
    }
    [[nodiscard]] HANDLE get() const {
        return handle;
    }
};
struct AttrListGuard {
    LPPROC_THREAD_ATTRIBUTE_LIST list = nullptr;
    explicit AttrListGuard(LPPROC_THREAD_ATTRIBUTE_LIST value) : list(value) {}
    AttrListGuard(const AttrListGuard&) = delete;
    AttrListGuard& operator=(const AttrListGuard&) = delete;
    ~AttrListGuard() {
        if (list != nullptr) {
            DeleteProcThreadAttributeList(list);
        }
    }
};
std::wstring utf8_to_wide(std::string_view text) {
    if (text.empty()) {
        return {};
    }
    const int needed =
        MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (needed <= 0) {
        throw std::runtime_error("invalid UTF-8 tool argument");
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), needed);
    return out;
}
std::string quote_windows_command(const std::vector<std::string>& arguments) {
    std::string command;
    for (size_t i = 0; i < arguments.size(); ++i) {
        if (i > 0) {
            command += ' ';
        }
        command += '"';
        size_t slashes = 0;
        for (const char c : arguments[i]) {
            if (c == '\\') {
                ++slashes;
                continue;
            }
            command.append(slashes * (c == '"' ? 2U : 1U), '\\');
            slashes = 0;
            if (c == '"') {
                command += '\\';
            }
            command += c;
        }
        command.append(slashes * 2U, '\\');
        command += '"';
    }
    return command;
}
HandleGuard inheritable_file_handle(FILE* file) {
    const intptr_t osf = _get_osfhandle(descriptor(file));
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto* const source = reinterpret_cast<HANDLE>(osf);
    if (osf == -1 || source == INVALID_HANDLE_VALUE) {
        throw std::runtime_error("cannot obtain tool stream handle");
    }
    HANDLE dup = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), source, GetCurrentProcess(), &dup, 0, TRUE,
                         DUPLICATE_SAME_ACCESS)) {
        throw std::runtime_error("cannot duplicate tool stream handle");
    }
    return HandleGuard(dup);
}
std::wstring wide_env_key(const std::wstring& entry) {
    if (entry.empty()) {
        return {};
    }
    const size_t eq = entry.find(L'=', entry[0] == L'=' ? 1U : 0U);
    return eq == std::wstring::npos ? entry : entry.substr(0, eq);
}
bool wide_ieq(const std::wstring& a, const std::wstring& b) {
    return CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(),
                                static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}
std::wstring
build_windows_environment(const std::vector<std::string>* unset_environment,
                          const std::vector<std::pair<std::string, std::string>>* set_environment) {
    std::vector<std::wstring> drop_keys;
    if (unset_environment) {
        for (const auto& name : *unset_environment) {
            drop_keys.push_back(utf8_to_wide(name));
        }
    }
    std::vector<std::pair<std::wstring, std::wstring>> updates;
    if (set_environment) {
        for (const auto& [name, value] : *set_environment) {
            auto wname = utf8_to_wide(name);
            auto wvalue = utf8_to_wide(value);
            drop_keys.push_back(wname);
            auto it = std::find_if(updates.begin(), updates.end(), [&](const auto& existing) {
                return wide_ieq(existing.first, wname);
            });
            if (it != updates.end()) {
                it->second = std::move(wvalue);
            } else {
                updates.emplace_back(std::move(wname), std::move(wvalue));
            }
        }
    }
    struct EnvStringsGuard {
        LPWCH ptr = nullptr;
        ~EnvStringsGuard() {
            if (ptr) {
                FreeEnvironmentStringsW(ptr);
            }
        }
    } raw{GetEnvironmentStringsW()};
    if (!raw.ptr) {
        throw std::runtime_error("cannot read process environment");
    }
    std::vector<std::wstring> entries;
    for (const wchar_t* cursor = raw.ptr; *cursor != L'\0';) {
        const size_t len = std::wcslen(cursor);
        std::wstring entry(cursor, len);
        cursor += len + 1;
        const auto key = wide_env_key(entry);
        const bool dropped = std::any_of(drop_keys.begin(), drop_keys.end(),
                                         [&](const std::wstring& k) { return wide_ieq(key, k); });
        if (!dropped) {
            entries.push_back(std::move(entry));
        }
    }
    for (const auto& [name, value] : updates) {
        if (!value.empty()) {
            std::wstring entry;
            entry.reserve(name.size() + 1 + value.size());
            entry = name;
            entry.push_back(L'=');
            entry += value;
            entries.push_back(std::move(entry));
        }
    }
    std::sort(entries.begin(), entries.end(), [](const std::wstring& a, const std::wstring& b) {
        const auto ka = wide_env_key(a);
        const auto kb = wide_env_key(b);
        return CompareStringOrdinal(ka.data(), static_cast<int>(ka.size()), kb.data(),
                                    static_cast<int>(kb.size()), TRUE) == CSTR_LESS_THAN;
    });
    std::wstring block;
    for (const auto& entry : entries) {
        block.append(entry);
        block.push_back(L'\0');
    }
    if (block.empty()) {
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}
#else
std::vector<std::string>
build_posix_environment(const std::vector<std::string>* unset_environment,
                        const std::vector<std::pair<std::string, std::string>>* set_environment) {
    std::vector<std::string> drop_keys;
    if (unset_environment) {
        drop_keys.insert(drop_keys.end(), unset_environment->begin(), unset_environment->end());
    }
    std::vector<std::pair<std::string, std::string>> updates;
    if (set_environment) {
        for (const auto& [name, value] : *set_environment) {
            drop_keys.push_back(name);
            bool replaced = false;
            for (auto& existing : updates) {
                if (existing.first == name) {
                    existing.second = value;
                    replaced = true;
                    break;
                }
            }
            if (!replaced) {
                updates.emplace_back(name, value);
            }
        }
    }
    std::vector<std::string> entries;
    for (char** cursor = environ; cursor && *cursor; ++cursor) {
        const std::string_view entry(*cursor);
        const auto eq = entry.find('=');
        const std::string_view key = eq == std::string_view::npos ? entry : entry.substr(0, eq);
        const bool dropped = std::any_of(drop_keys.begin(), drop_keys.end(),
                                         [&](const std::string& k) { return k == key; });
        if (!dropped) {
            entries.emplace_back(entry);
        }
    }
    for (const auto& [name, value] : updates) {
        entries.push_back(name + "=" + value);
    }
    return entries;
}
#endif
std::mutex& spawn_mutex() {
    static std::mutex mu;
    return mu;
}
#ifdef _WIN32
bool restrict_linker_cpus(HANDLE child, size_t budget) {
    DWORD_PTR parent_mask = 0, child_mask = 0, system_mask = 0;
    if (GetActiveProcessorGroupCount() != 1 ||
        !GetProcessAffinityMask(GetCurrentProcess(), &parent_mask, &system_mask) ||
        !GetProcessAffinityMask(child, &child_mask, &system_mask)) {
        return false;
    }
    auto allowed = child_mask & parent_mask;
    while (static_cast<size_t>(std::popcount(allowed)) > budget) {
        allowed ^= std::bit_floor(allowed);
    }
    return allowed != 0 && (allowed == child_mask || SetProcessAffinityMask(child, allowed));
}
#endif
ProcessOutput capture_impl(const std::vector<std::string>& arguments, size_t limit, bool tail,
                           unsigned timeout_ms, const std::string* input,
                           const std::vector<std::string>* unset_environment,
                           const std::vector<std::pair<std::string, std::string>>* set_environment,
                           const std::function<void(std::string_view)>* watch, bool tune_priority,
                           bool user_program, [[maybe_unused]] size_t cpu_budget) {
#if defined(_WIN32)
    (void)user_program; // a child's priority class follows the process, not the thread
#endif
    if (arguments.empty()) {
        throw std::runtime_error("cannot launch empty command");
    }
    std::wstring watched_path; // Windows: the watched stdout capture's name
    auto output = watch ? watched_temporary(watched_path) : temporary();
    auto error = temporary();
    File source(nullptr, &std::fclose);
    if (input) {
        source = temporary();
        if (std::fwrite(input->data(), 1, input->size(), source.get()) != input->size() ||
            std::fflush(source.get()) != 0 || std::fseek(source.get(), 0, SEEK_SET) != 0) {
            throw std::runtime_error("cannot prepare tool input");
        }
    }
    const bool use_custom_env = (unset_environment && !unset_environment->empty()) ||
                                (set_environment && !set_environment->empty());
    int status = 0;
#ifdef _WIN32
    HandleGuard child_process;
    {
        auto h_out = inheritable_file_handle(output.get());
        auto h_err = inheritable_file_handle(error.get());
        HandleGuard h_in;
        if (source) {
            h_in = inheritable_file_handle(source.get());
        } else {
            SECURITY_ATTRIBUTES sa{};
            sa.nLength = sizeof(sa);
            sa.bInheritHandle = TRUE;
            HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                     OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (nul == INVALID_HANDLE_VALUE) {
                throw std::runtime_error("cannot open NUL for child input");
            }
            h_in = HandleGuard(nul);
        }
        std::array<HANDLE, 3> handles{h_in.get(), h_out.get(), h_err.get()};
        SIZE_T attr_size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
        std::vector<std::uint8_t> attr_buffer(attr_size);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        auto* attr_list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buffer.data());
        if (!InitializeProcThreadAttributeList(attr_list, 1, 0, &attr_size)) {
            throw std::runtime_error("cannot initialize process attribute list");
        }
        const AttrListGuard attr_guard(attr_list);
        if (!UpdateProcThreadAttribute(attr_list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                       static_cast<void*>(handles.data()),
                                       handles.size() * sizeof(HANDLE), nullptr, nullptr)) {
            throw std::runtime_error("cannot configure inherited handles");
        }
        std::wstring wide_cmd = utf8_to_wide(quote_windows_command(arguments));
        std::wstring env_block;
        if (use_custom_env) {
            env_block = build_windows_environment(unset_environment, set_environment);
        }
        STARTUPINFOEXW si{};
        si.StartupInfo.cb = sizeof(si);
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput = h_in.get();
        si.StartupInfo.hStdOutput = h_out.get();
        si.StartupInfo.hStdError = h_err.get();
        si.lpAttributeList = attr_list;
        PROCESS_INFORMATION pi{};
        BOOL launched = FALSE;
        {
            const std::lock_guard<std::mutex> lock(spawn_mutex());
            const DWORD flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW |
                                (use_custom_env ? CREATE_UNICODE_ENVIRONMENT : 0) |
                                (tune_priority ? CREATE_SUSPENDED : 0);
            launched =
                CreateProcessW(nullptr, wide_cmd.data(), nullptr, nullptr, TRUE, flags,
                               use_custom_env ? static_cast<void*>(env_block.data()) : nullptr,
                               nullptr, &si.StartupInfo, &pi);
        }
        if (!launched) {
            throw std::runtime_error("cannot launch " + arguments[0]);
        }
        const HandleGuard child_thread(pi.hThread);
        child_process = HandleGuard(pi.hProcess);
        if (tune_priority) {
            tune_child(child_process.get());
            if (cpu_budget && !restrict_linker_cpus(child_process.get(), cpu_budget)) {
                TerminateProcess(child_process.get(), 1);
                WaitForSingleObject(child_process.get(), INFINITE);
                return {1, {}, "cannot apply the Windows linker CPU budget\n"};
            }
            if (ResumeThread(child_thread.get()) == static_cast<DWORD>(-1)) {
                TerminateProcess(child_process.get(), 1);
                WaitForSingleObject(child_process.get(), INFINITE);
                throw std::runtime_error("cannot resume " + arguments[0]);
            }
        }
    }
    {
        std::optional<CaptureWatch> watching;
        if (watch) {
            watching.emplace(descriptor(output.get()), watched_path, *watch);
        }
        const DWORD wait_limit = timeout_ms == 0 ? INFINITE : static_cast<DWORD>(timeout_ms);
        const bool late = WaitForSingleObject(child_process.get(), wait_limit) != WAIT_OBJECT_0;
        DWORD code = 0;
        if (late) {
            TerminateProcess(child_process.get(), 1);
            WaitForSingleObject(child_process.get(), INFINITE);
            throw std::runtime_error(arguments[0] + " timed out after " + timeout_text(timeout_ms));
        }
        GetExitCodeProcess(child_process.get(), &code);
        status = static_cast<int>(code);
    }
#else
    std::vector<const char*> argv;
    argv.reserve(arguments.size() + 1);
    for (const auto& a : arguments) {
        argv.push_back(a.c_str());
    }
    argv.push_back(nullptr);
    std::vector<std::string> env_entries;
    std::vector<char*> envp;
    if (use_custom_env) {
        env_entries = build_posix_environment(unset_environment, set_environment);
        envp.reserve(env_entries.size() + 1);
        for (auto& entry : env_entries) {
            envp.push_back(entry.data());
        }
        envp.push_back(nullptr);
    }
    const int out_fd = descriptor(output.get());
    const int err_fd = descriptor(error.get());
    const int in_fd = source ? descriptor(source.get()) : -1;
    std::fflush(output.get());
    std::fflush(error.get());
    if (source) {
        std::fflush(source.get());
    }
    pid_t pid = -1;
    const auto spawn = [&] {
        const std::lock_guard<std::mutex> lock(spawn_mutex());
        pid = fork();
        if (pid == 0) {
            if (in_fd >= 0 && dup2(in_fd, 0) < 0) {
                _exit(127);
            }
            if (dup2(out_fd, 1) < 0 || dup2(err_fd, 2) < 0) {
                _exit(127);
            }
            if (tune_priority) {
                tune_child(nullptr);
            }
            if (use_custom_env) {
                execve(argv[0], const_cast<char* const*>(argv.data()), envp.data());
            } else {
                execv(argv[0], const_cast<char* const*>(argv.data()));
            }
            _exit(127);
        }
    };
    if (user_program && !tune_priority) {
        run_at_process_priority(spawn); // not the lowered nice of a pool worker thread
    } else {
        spawn(); // toolchain child: inherits this thread's (possibly lowered) nice
    }
    if (pid < 0) {
        throw std::runtime_error("fork failed");
    }
    {
        std::optional<CaptureWatch> watching;
        if (watch) {
            watching.emplace(out_fd, watched_path, *watch);
        }
        int wait_status = 0;
        if (timeout_ms != 0) {
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
            for (;;) {
                const auto done = waitpid(pid, &wait_status, WNOHANG);
                if (done < 0) {
                    throw std::runtime_error("waitpid failed");
                }
                if (done == pid) {
                    break;
                }
                if (std::chrono::steady_clock::now() >= deadline) {
                    kill(pid, SIGKILL);
                    waitpid(pid, &wait_status, 0);
                    throw std::runtime_error(arguments[0] + " timed out after " +
                                             timeout_text(timeout_ms));
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        } else if (waitpid(pid, &wait_status, 0) < 0) {
            throw std::runtime_error("waitpid failed");
        }
        status = WIFEXITED(wait_status) ? WEXITSTATUS(wait_status) : 128 + WTERMSIG(wait_status);
    }
#endif
    ProcessOutput result{status, {}, {}};
    result.out = contents(output.get(), limit, result.truncated, tail);
    result.err = contents(error.get(), limit, result.truncated, tail);
    return result;
}
} // namespace

ProcessOutput capture_process(
    const std::vector<std::string>& arguments, size_t limit, bool tail, unsigned timeout_ms,
    const std::string* input, const std::vector<std::string>* unset_environment,
    const std::vector<std::pair<std::string, std::string>>* set_environment,
    const std::function<void(std::string_view)>* watch, bool tune_priority, bool user_program) {
    return capture_impl(arguments, limit, tail, timeout_ms, input, unset_environment,
                        set_environment, watch, tune_priority, user_program, 0);
}

ProcessOutput capture_linker(const std::vector<std::string>& arguments, size_t cpu_budget) {
    return capture_impl(arguments, SIZE_MAX, false, 0, nullptr, nullptr, nullptr, nullptr, true,
                        false, cpu_budget);
}
} // namespace crux
