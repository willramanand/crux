#include "daemon.hpp"

#include "compiler_identity.hpp"
#include "crux.hpp"
#include "hash.hpp"
#include "process_tuning.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <system_error>
#include <thread>
#include <unordered_map>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef PSAPI_VERSION
#define PSAPI_VERSION 2
#endif
#include <windows.h>
// windows.h first: these use its types.
#include <aclapi.h>
#include <io.h>
#include <process.h>
#include <psapi.h>
#include <sddl.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
#include <sys/ucred.h>
#endif
extern char** environ;
#endif

namespace crux {
namespace fs = std::filesystem;

namespace {

std::atomic<bool> g_is_server_process{false};
std::atomic<bool> g_stop_requested{false};

#ifdef _WIN32
std::atomic<HANDLE> g_stop_event{nullptr};

BOOL WINAPI daemon_ctrl_handler(DWORD ctrl_type) {
    if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT ||
        ctrl_type == CTRL_CLOSE_EVENT || ctrl_type == CTRL_SHUTDOWN_EVENT) {
        g_stop_requested.store(true, std::memory_order_release);
        if (HANDLE ev = g_stop_event.load(std::memory_order_acquire)) {
            SetEvent(ev);
        }
        return TRUE;
    }
    return FALSE;
}

void daemon_signal_handler(int) {
    g_stop_requested.store(true, std::memory_order_release);
    if (HANDLE ev = g_stop_event.load(std::memory_order_acquire)) {
        SetEvent(ev);
    }
}
#else
void daemon_signal_handler(int) {
    g_stop_requested.store(true, std::memory_order_release);
}
#endif

// --- Little-endian binary serialization helpers ---

void append_u8(std::string& out, uint8_t v) {
    out.push_back(static_cast<char>(v));
}

void append_u32(std::string& out, uint32_t v) {
    const unsigned char buf[4] = {
        static_cast<unsigned char>(v & 0xFFU),
        static_cast<unsigned char>((v >> 8U) & 0xFFU),
        static_cast<unsigned char>((v >> 16U) & 0xFFU),
        static_cast<unsigned char>((v >> 24U) & 0xFFU),
    };
    out.append(reinterpret_cast<const char*>(buf), 4);
}

void append_i32(std::string& out, int32_t v) {
    append_u32(out, static_cast<uint32_t>(v));
}

void append_u64(std::string& out, uint64_t v) {
    for (unsigned shift = 0; shift < 64; shift += 8) {
        out.push_back(static_cast<char>((v >> shift) & 0xFFU));
    }
}

bool append_str(std::string& out, std::string_view s, size_t max_total) {
    if (s.size() > max_total || out.size() + 4 > max_total ||
        s.size() > max_total - out.size() - 4) {
        return false;
    }
    append_u32(out, static_cast<uint32_t>(s.size()));
    out.append(s.data(), s.size());
    return true;
}

class WireReader {
  public:
    explicit WireReader(std::string_view data) : data_(data) {}

    [[nodiscard]] size_t remaining() const noexcept {
        return data_.size() - pos_;
    }

    bool read_u8(uint8_t& out) {
        if (remaining() < 1) {
            return false;
        }
        out = static_cast<uint8_t>(data_[pos_++]);
        return true;
    }

    bool read_bool(bool& out) {
        uint8_t v = 0;
        if (!read_u8(v) || v > 1) {
            return false;
        }
        out = v != 0;
        return true;
    }

    bool read_u32(uint32_t& out) {
        if (remaining() < 4) {
            return false;
        }
        const auto* p = reinterpret_cast<const unsigned char*>(data_.data() + pos_);
        out = static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8U) |
              (static_cast<uint32_t>(p[2]) << 16U) | (static_cast<uint32_t>(p[3]) << 24U);
        pos_ += 4;
        return true;
    }

    bool read_i32(int32_t& out) {
        uint32_t u = 0;
        if (!read_u32(u)) {
            return false;
        }
        out = static_cast<int32_t>(u);
        return true;
    }

    bool read_u64(uint64_t& out) {
        if (remaining() < 8) {
            return false;
        }
        const auto* p = reinterpret_cast<const unsigned char*>(data_.data() + pos_);
        uint64_t v = 0;
        for (unsigned i = 0; i < 8; ++i) {
            v |= static_cast<uint64_t>(p[i]) << (i * 8U);
        }
        out = v;
        pos_ += 8;
        return true;
    }

    bool read_str(std::string& out) {
        uint32_t len = 0;
        if (!read_u32(len) || len > remaining()) {
            return false;
        }
        out.assign(data_.data() + pos_, len);
        pos_ += len;
        return true;
    }

    [[nodiscard]] bool at_end() const noexcept {
        return pos_ == data_.size();
    }

  private:
    std::string_view data_;
    size_t pos_ = 0;
};

bool valid_msg_type(uint32_t raw) {
    return raw >= static_cast<uint32_t>(DaemonMsgType::StatusReq) &&
           raw <= static_cast<uint32_t>(DaemonMsgType::CompileResp);
}

bool ascii_iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        const auto ca = static_cast<unsigned char>(a[i]);
        const auto cb = static_cast<unsigned char>(b[i]);
        const auto la = (ca >= 'A' && ca <= 'Z') ? static_cast<unsigned char>(ca - 'A' + 'a') : ca;
        const auto lb = (cb >= 'A' && cb <= 'Z') ? static_cast<unsigned char>(cb - 'A' + 'a') : cb;
        if (la != lb) {
            return false;
        }
    }
    return true;
}

bool ascii_istarts_with(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && ascii_iequals(s.substr(0, prefix.size()), prefix);
}

std::optional<uint64_t> parse_u64_env(std::string_view text) {
    if (text.empty() || text.size() > 20) {
        return std::nullopt;
    }
    uint64_t val = 0;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), val);
    if (ec != std::errc{} || ptr != text.data() + text.size()) {
        return std::nullopt;
    }
    return val;
}

#ifdef _WIN32
std::string utf16_to_utf8(std::wstring_view wide) {
    if (wide.empty()) {
        return {};
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                                           nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), needed,
                        nullptr, nullptr);
    return out;
}

std::wstring utf8_to_utf16(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
                                           static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
                            static_cast<int>(utf8.size()), out.data(), needed) <= 0) {
        return {};
    }
    return out;
}

// Queries current process token user SID string (e.g. "S-1-5-21-...").
std::wstring current_user_sid_wide() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return {};
    }
    struct Closer {
        HANDLE h;
        ~Closer() {
            if (h) {
                CloseHandle(h);
            }
        }
    } closer{token};
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    if (size == 0) {
        return {};
    }
    std::vector<unsigned char> buffer(size);
    if (!GetTokenInformation(token, TokenUser, buffer.data(), size, &size)) {
        return {};
    }
    PSID sid = reinterpret_cast<TOKEN_USER*>(buffer.data())->User.Sid;
    LPWSTR text = nullptr;
    if (!ConvertSidToStringSidW(sid, &text) || !text) {
        return {};
    }
    std::wstring result(text);
    LocalFree(text);
    return result;
}

struct WindowsProcessIdentity {
    std::vector<unsigned char> sid_buf;
    PSID sid = nullptr;
    DWORD integrity_rid = 0;
    bool elevated = false;
};

bool query_process_identity(HANDLE process, WindowsProcessIdentity& out) {
    out = WindowsProcessIdentity{};
    HANDLE token = nullptr;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token) || !token) {
        return false;
    }
    struct TokenCloser {
        HANDLE h;
        ~TokenCloser() {
            if (h) {
                CloseHandle(h);
            }
        }
    } closer{token};

    // 1. User SID
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    if (size == 0) {
        return false;
    }
    out.sid_buf.resize(size);
    if (!GetTokenInformation(token, TokenUser, out.sid_buf.data(), size, &size)) {
        return false;
    }
    out.sid = reinterpret_cast<TOKEN_USER*>(out.sid_buf.data())->User.Sid;
    if (!out.sid || !IsValidSid(out.sid)) {
        return false;
    }

    // 2. Mandatory Integrity Level RID (e.g. Medium=8192, High=12288)
    DWORD il_size = 0;
    GetTokenInformation(token, TokenIntegrityLevel, nullptr, 0, &il_size);
    if (il_size == 0) {
        return false;
    }
    std::vector<unsigned char> il_buf(il_size);
    if (!GetTokenInformation(token, TokenIntegrityLevel, il_buf.data(), il_size, &il_size)) {
        return false;
    }
    PSID il_sid = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(il_buf.data())->Label.Sid;
    if (!il_sid || !IsValidSid(il_sid)) {
        return false;
    }
    const PUCHAR sub_count = GetSidSubAuthorityCount(il_sid);
    if (!sub_count || *sub_count == 0) {
        return false;
    }
    out.integrity_rid = *GetSidSubAuthority(il_sid, static_cast<DWORD>(*sub_count - 1));

    // 3. UAC Elevation flag
    TOKEN_ELEVATION elev{};
    DWORD elev_size = sizeof(elev);
    if (!GetTokenInformation(token, TokenElevation, &elev, sizeof(elev), &elev_size)) {
        return false;
    }
    out.elevated = (elev.TokenIsElevated != 0);
    return true;
}

// Builds an explicit owner-only SECURITY_DESCRIPTOR (protected DACL granting access strictly to
// the current user SID + explicit Mandatory Integrity Label matching this process's integrity RID
// with NO_WRITE_UP/NO_READ_UP/NO_EXECUTE_UP; never NULL default DACL). Caller frees via LocalFree.
bool build_owner_only_sd(PSECURITY_DESCRIPTOR& sd_out) {
    sd_out = nullptr;
    const std::wstring sid = current_user_sid_wide();
    WindowsProcessIdentity self_id;
    if (sid.empty() || !query_process_identity(GetCurrentProcess(), self_id)) {
        return false;
    }
    // Protected DACL (`D:P`) granting full access (`GA`) strictly to the current user, plus
    // Mandatory Integrity Label (`S:(ML;;NWNRNX;;;S-1-16-<rid>)`) enforced by the Windows kernel.
    const std::wstring sddl = L"O:" + sid + L"D:P(A;;GA;;;" + sid + L")S:(ML;;NWNRNX;;;S-1-16-" +
                              std::to_wstring(self_id.integrity_rid) + L")";
    return ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1,
                                                                &sd_out, nullptr) != 0 &&
           sd_out != nullptr;
}

std::string current_user_identity() {
    return utf16_to_utf8(current_user_sid_wide());
}

// Overlapped exact read/write on a Windows Named Pipe handle (server side uses
// FILE_FLAG_OVERLAPPED).
bool pipe_read_exact_overlapped(HANDLE pipe, void* dst, size_t len, DWORD timeout_ms) {
    auto* bytes = static_cast<unsigned char*>(dst);
    size_t got_total = 0;
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ev) {
        return false;
    }
    struct EvGuard {
        HANDLE h;
        ~EvGuard() {
            CloseHandle(h);
        }
    } guard{ev};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (got_total < len) {
        ResetEvent(ev);
        OVERLAPPED ov{};
        ov.hEvent = ev;
        const DWORD want = static_cast<DWORD>(std::min<size_t>(len - got_total, 65536));
        DWORD n = 0;
        if (ReadFile(pipe, bytes + got_total, want, &n, &ov)) {
            if (n == 0) {
                return false;
            }
            got_total += n;
            continue;
        }
        const DWORD err = GetLastError();
        if (err != ERROR_IO_PENDING) {
            return false;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            CancelIoEx(pipe, &ov);
            DWORD canceled_n = 0;
            (void)GetOverlappedResult(pipe, &ov, &canceled_n, TRUE);
            return false;
        }
        const auto rem =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        const DWORD wait_rc =
            WaitForSingleObject(ev, static_cast<DWORD>(std::max<long long>(1, rem)));
        if (wait_rc != WAIT_OBJECT_0) {
            CancelIoEx(pipe, &ov);
            DWORD canceled_n = 0;
            (void)GetOverlappedResult(pipe, &ov, &canceled_n, TRUE);
            return false;
        }
        if (!GetOverlappedResult(pipe, &ov, &n, FALSE) || n == 0) {
            return false;
        }
        got_total += n;
    }
    return true;
}

bool pipe_write_exact_overlapped(HANDLE pipe, const void* src, size_t len, DWORD timeout_ms) {
    const auto* bytes = static_cast<const unsigned char*>(src);
    size_t sent_total = 0;
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ev) {
        return false;
    }
    struct EvGuard {
        HANDLE h;
        ~EvGuard() {
            CloseHandle(h);
        }
    } guard{ev};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (sent_total < len) {
        ResetEvent(ev);
        OVERLAPPED ov{};
        ov.hEvent = ev;
        const DWORD want = static_cast<DWORD>(std::min<size_t>(len - sent_total, 65536));
        DWORD n = 0;
        if (WriteFile(pipe, bytes + sent_total, want, &n, &ov)) {
            if (n == 0) {
                return false;
            }
            sent_total += n;
            continue;
        }
        const DWORD err = GetLastError();
        if (err != ERROR_IO_PENDING) {
            return false;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            CancelIoEx(pipe, &ov);
            DWORD canceled_n = 0;
            (void)GetOverlappedResult(pipe, &ov, &canceled_n, TRUE);
            return false;
        }
        const auto rem =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        const DWORD wait_rc =
            WaitForSingleObject(ev, static_cast<DWORD>(std::max<long long>(1, rem)));
        if (wait_rc != WAIT_OBJECT_0) {
            CancelIoEx(pipe, &ov);
            DWORD canceled_n = 0;
            (void)GetOverlappedResult(pipe, &ov, &canceled_n, TRUE);
            return false;
        }
        if (!GetOverlappedResult(pipe, &ov, &n, FALSE) || n == 0) {
            return false;
        }
        sent_total += n;
    }
    return true;
}

// Bounded wait for the client to finish draining the response and close its pipe handle so
// DisconnectNamedPipe never truncates unread buffered bytes AND a stalled client cannot hang.
void pipe_wait_client_close_bounded(HANDLE pipe, DWORD timeout_ms) {
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ev) {
        return;
    }
    struct EvGuard {
        HANDLE h;
        ~EvGuard() {
            CloseHandle(h);
        }
    } guard{ev};
    char dummy = 0;
    DWORD n = 0;
    OVERLAPPED ov{};
    ov.hEvent = ev;
    if (!ReadFile(pipe, &dummy, 1, &n, &ov) && GetLastError() == ERROR_IO_PENDING) {
        if (WaitForSingleObject(ev, timeout_ms) != WAIT_OBJECT_0) {
            CancelIoEx(pipe, &ov);
        }
        (void)GetOverlappedResult(pipe, &ov, &n, TRUE);
    }
}

// Synchronous exact read/write for the client pipe handle.
bool pipe_read_exact_sync(HANDLE pipe, void* dst, size_t len) {
    auto* bytes = static_cast<unsigned char*>(dst);
    size_t got_total = 0;
    while (got_total < len) {
        const DWORD want = static_cast<DWORD>(std::min<size_t>(len - got_total, 65536));
        DWORD n = 0;
        if (!ReadFile(pipe, bytes + got_total, want, &n, nullptr) || n == 0) {
            return false;
        }
        got_total += n;
    }
    return true;
}

bool pipe_write_exact_sync(HANDLE pipe, const void* src, size_t len) {
    const auto* bytes = static_cast<const unsigned char*>(src);
    size_t sent_total = 0;
    while (sent_total < len) {
        const DWORD want = static_cast<DWORD>(std::min<size_t>(len - sent_total, 65536));
        DWORD n = 0;
        if (!WriteFile(pipe, bytes + sent_total, want, &n, nullptr) || n == 0) {
            return false;
        }
        sent_total += n;
    }
    return true;
}

bool read_frame_from_pipe_sync(HANDLE pipe, DaemonFrame& out) {
    std::array<char, daemon_header_bytes> hdr{};
    if (!pipe_read_exact_sync(pipe, hdr.data(), hdr.size())) {
        return false;
    }
    if (std::memcmp(hdr.data(), daemon_magic, sizeof(daemon_magic)) != 0) {
        return false;
    }
    WireReader r(std::string_view(hdr.data() + 8, 12));
    uint32_t ver = 0, type_raw = 0, payload_len = 0;
    if (!r.read_u32(ver) || !r.read_u32(type_raw) || !r.read_u32(payload_len)) {
        return false;
    }
    if (ver != daemon_protocol_version || !valid_msg_type(type_raw) ||
        payload_len > daemon_max_frame_bytes) {
        return false;
    }
    out.version = ver;
    out.type = static_cast<DaemonMsgType>(type_raw);
    out.payload.resize(payload_len);
    if (payload_len > 0 && !pipe_read_exact_sync(pipe, out.payload.data(), payload_len)) {
        out.payload.clear();
        return false;
    }
    return true;
}

bool read_frame_from_pipe_overlapped(HANDLE pipe, DaemonFrame& out, DWORD timeout_ms) {
    std::array<char, daemon_header_bytes> hdr{};
    if (!pipe_read_exact_overlapped(pipe, hdr.data(), hdr.size(), timeout_ms)) {
        return false;
    }
    if (std::memcmp(hdr.data(), daemon_magic, sizeof(daemon_magic)) != 0) {
        return false;
    }
    WireReader r(std::string_view(hdr.data() + 8, 12));
    uint32_t ver = 0, type_raw = 0, payload_len = 0;
    if (!r.read_u32(ver) || !r.read_u32(type_raw) || !r.read_u32(payload_len)) {
        return false;
    }
    if (ver != daemon_protocol_version || !valid_msg_type(type_raw) ||
        payload_len > daemon_max_frame_bytes) {
        return false;
    }
    out.version = ver;
    out.type = static_cast<DaemonMsgType>(type_raw);
    out.payload.resize(payload_len);
    if (payload_len > 0 &&
        !pipe_read_exact_overlapped(pipe, out.payload.data(), payload_len, timeout_ms)) {
        out.payload.clear();
        return false;
    }
    return true;
}

// Verifies that the named pipe kernel object is owned by the current user SID AND that the
// server process hosting the pipe runs under the exact same user SID, integrity level RID, and
// UAC elevation state (defends against pipe squatting and cross-elevation privilege confusion).
bool verify_windows_pipe_server_identity(HANDLE pipe) {
    WindowsProcessIdentity caller;
    if (!query_process_identity(GetCurrentProcess(), caller)) {
        return false;
    }

    // 1. Verify the pipe object's owner SID matches the caller.
    PSID owner_sid = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    const DWORD sec_rc = GetSecurityInfo(pipe, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION,
                                         &owner_sid, nullptr, nullptr, nullptr, &sd);
    struct SdGuard {
        PSECURITY_DESCRIPTOR p;
        ~SdGuard() {
            if (p) {
                LocalFree(p);
            }
        }
    } sd_guard{sd};
    if (sec_rc != ERROR_SUCCESS || !owner_sid || !EqualSid(owner_sid, caller.sid)) {
        return false;
    }

    // 2. Verify the server process PID runs under the exact same user SID, integrity RID & UAC
    // state.
    ULONG server_pid = 0;
    if (!GetNamedPipeServerProcessId(pipe, &server_pid) || server_pid == 0) {
        return false;
    }
    HANDLE server_proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, server_pid);
    if (!server_proc) {
        return false;
    }
    struct ProcGuard {
        HANDLE h;
        ~ProcGuard() {
            if (h) {
                CloseHandle(h);
            }
        }
    } proc_guard{server_proc};
    WindowsProcessIdentity server;
    if (!query_process_identity(server_proc, server)) {
        return false;
    }
    return EqualSid(server.sid, caller.sid) != 0 && server.integrity_rid == caller.integrity_rid &&
           server.elevated == caller.elevated;
}

// Server-side counterpart: verifies the connected client process runs under the exact same user
// SID, integrity level RID, and UAC elevation state before reading any request bytes.
bool verify_windows_pipe_client_identity(HANDLE pipe) {
    WindowsProcessIdentity server;
    if (!query_process_identity(GetCurrentProcess(), server)) {
        return false;
    }
    ULONG client_pid = 0;
    if (!GetNamedPipeClientProcessId(pipe, &client_pid) || client_pid == 0) {
        return false;
    }
    HANDLE client_proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, client_pid);
    if (!client_proc) {
        return false;
    }
    struct ProcGuard {
        HANDLE h;
        ~ProcGuard() {
            if (h) {
                CloseHandle(h);
            }
        }
    } proc_guard{client_proc};
    WindowsProcessIdentity client;
    if (!query_process_identity(client_proc, client)) {
        return false;
    }
    return EqualSid(client.sid, server.sid) != 0 && client.integrity_rid == server.integrity_rid &&
           client.elevated == server.elevated;
}

// Opens a client handle to the daemon's named pipe, waiting up to `timeout_ms` if busy.
HANDLE connect_windows_pipe(const std::wstring& pipe_name, uint32_t timeout_ms,
                            bool& not_found_out) {
    not_found_out = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        HANDLE h =
            CreateFileW(pipe_name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                        SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            if (!verify_windows_pipe_server_identity(h)) {
                CloseHandle(h);
                return INVALID_HANDLE_VALUE;
            }
            DWORD mode = PIPE_READMODE_BYTE;
            SetNamedPipeHandleState(h, &mode, nullptr, nullptr);
            return h;
        }
        const DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND) {
            not_found_out = true;
            return INVALID_HANDLE_VALUE;
        }
        if (err != ERROR_PIPE_BUSY) {
            return INVALID_HANDLE_VALUE;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            return INVALID_HANDLE_VALUE;
        }
        const auto rem =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        if (!WaitNamedPipeW(pipe_name.c_str(), static_cast<DWORD>(std::max<long long>(1, rem)))) {
            if (GetLastError() == ERROR_FILE_NOT_FOUND) {
                not_found_out = true;
            }
            return INVALID_HANDLE_VALUE;
        }
    }
}

std::wstring quote_win_arg(const std::wstring& arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        return arg;
    }
    std::wstring out = L"\"";
    for (auto it = arg.begin();; ++it) {
        size_t backslashes = 0;
        while (it != arg.end() && *it == L'\\') {
            ++it;
            ++backslashes;
        }
        if (it == arg.end()) {
            out.append(backslashes * 2, L'\\');
            break;
        }
        if (*it == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
        } else {
            out.append(backslashes, L'\\');
            out.push_back(*it);
        }
    }
    out.push_back(L'"');
    return out;
}

#else // POSIX

std::string current_user_identity() {
    return std::to_string(static_cast<unsigned long long>(::geteuid()));
}

bool ensure_secure_socket_dir(const fs::path& dir) {
    if (dir.empty() || !dir.is_absolute()) {
        return false;
    }
    std::error_code ec;
    if (const auto parent = dir.parent_path(); !parent.empty()) {
        fs::create_directories(parent, ec);
        if (ec) {
            return false;
        }
    }
    const bool created = (::mkdir(dir.c_str(), 0700) == 0);
    if (!created && errno != EEXIST) {
        return false;
    }
    struct stat st{};
    if (::lstat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::geteuid()) {
        return false;
    }
    if ((st.st_mode & 0077) != 0) {
        // Never chmod a pre-existing directory (e.g., shared parent dir of a custom
        // CLYNX_DAEMON_SOCKET): only tighten a directory we just created; refuse unsafe existing.
        if (!created) {
            return false;
        }
        if (::chmod(dir.c_str(), 0700) != 0 || ::lstat(dir.c_str(), &st) != 0 ||
            !S_ISDIR(st.st_mode) || st.st_uid != ::geteuid() || (st.st_mode & 0077) != 0) {
            return false;
        }
    }
    return true;
}

bool verify_peer_uid(int fd) {
#if defined(__linux__)
    struct ucred cred{};
    socklen_t len = sizeof(cred);
    if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0) {
        return false;
    }
    return cred.uid == ::geteuid();
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
    uid_t euid = static_cast<uid_t>(-1);
    gid_t egid = static_cast<gid_t>(-1);
    if (::getpeereid(fd, &euid, &egid) != 0) {
        return false;
    }
    return euid == ::geteuid();
#else
    (void)fd;
    return false;
#endif
}

bool fd_read_exact(int fd, void* dst, size_t len, int timeout_ms) {
    auto* bytes = static_cast<unsigned char*>(dst);
    size_t got_total = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (got_total < len) {
        if (timeout_ms > 0) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                return false;
            }
            const int rem = static_cast<int>(std::max<long long>(
                1, std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count()));
            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLIN;
            int prc = 0;
            do {
                prc = ::poll(&pfd, 1, rem);
            } while (prc < 0 && errno == EINTR);
            if (prc <= 0) {
                return false;
            }
        }
        ssize_t n = 0;
        do {
            n = ::read(fd, bytes + got_total, len - got_total);
        } while (n < 0 && errno == EINTR);
        if (n <= 0) {
            return false;
        }
        got_total += static_cast<size_t>(n);
    }
    return true;
}

bool fd_write_exact(int fd, const void* src, size_t len, int timeout_ms = 0) {
    const auto* bytes = static_cast<const unsigned char*>(src);
    size_t sent_total = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (sent_total < len) {
        if (timeout_ms > 0) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                return false;
            }
            const int rem = static_cast<int>(std::max<long long>(
                1, std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count()));
            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLOUT;
            int prc = 0;
            do {
                prc = ::poll(&pfd, 1, rem);
            } while (prc < 0 && errno == EINTR);
            if (prc <= 0) {
                return false;
            }
        }
        ssize_t n = 0;
        do {
#ifdef MSG_NOSIGNAL
            n = ::send(fd, bytes + sent_total, len - sent_total, MSG_NOSIGNAL);
#else
            n = ::send(fd, bytes + sent_total, len - sent_total, 0);
#endif
        } while (n < 0 && errno == EINTR);
        if (n <= 0) {
            return false;
        }
        sent_total += static_cast<size_t>(n);
    }
    return true;
}

bool read_frame_from_fd(int fd, DaemonFrame& out, int timeout_ms) {
    std::array<char, daemon_header_bytes> hdr{};
    if (!fd_read_exact(fd, hdr.data(), hdr.size(), timeout_ms)) {
        return false;
    }
    if (std::memcmp(hdr.data(), daemon_magic, sizeof(daemon_magic)) != 0) {
        return false;
    }
    WireReader r(std::string_view(hdr.data() + 8, 12));
    uint32_t ver = 0, type_raw = 0, payload_len = 0;
    if (!r.read_u32(ver) || !r.read_u32(type_raw) || !r.read_u32(payload_len)) {
        return false;
    }
    if (ver != daemon_protocol_version || !valid_msg_type(type_raw) ||
        payload_len > daemon_max_frame_bytes) {
        return false;
    }
    out.version = ver;
    out.type = static_cast<DaemonMsgType>(type_raw);
    out.payload.resize(payload_len);
    if (payload_len > 0 && !fd_read_exact(fd, out.payload.data(), payload_len, timeout_ms)) {
        out.payload.clear();
        return false;
    }
    return true;
}

int connect_posix_socket(const std::string& sock_path, uint32_t timeout_ms, bool& not_found_out) {
    not_found_out = false;
    struct sockaddr_un addr{};
    if (sock_path.empty() || sock_path.size() >= sizeof(addr.sun_path)) {
        return -1;
    }
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, sock_path.data(), sock_path.size() + 1);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) {
            return -1;
        }
        if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0) {
#ifdef SO_NOSIGPIPE
            const int one = 1;
            (void)::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
            if (!verify_peer_uid(fd)) {
                ::close(fd);
                return -1;
            }
            return fd;
        }
        const int err = errno;
        ::close(fd);
        if (err == ENOENT || err == ECONNREFUSED) {
            not_found_out = true;
            return -1;
        }
        if (err != EAGAIN && err != EINTR) {
            return -1;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return -1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}
#endif

// Generic client RPC over the platform transport.
bool send_rpc(const std::string& endpoint_addr, const std::string& encoded_req,
              DaemonFrame& resp_out, uint32_t connect_timeout_ms, bool& not_found_out) {
    not_found_out = false;
#ifdef _WIN32
    const std::wstring wide_pipe = utf8_to_utf16(endpoint_addr);
    HANDLE pipe = connect_windows_pipe(wide_pipe, connect_timeout_ms, not_found_out);
    if (pipe == INVALID_HANDLE_VALUE) {
        return false;
    }
    struct PipeGuard {
        HANDLE h;
        ~PipeGuard() {
            CloseHandle(h);
        }
    } guard{pipe};
    if (!pipe_write_exact_sync(pipe, encoded_req.data(), encoded_req.size())) {
        return false;
    }
    return read_frame_from_pipe_sync(pipe, resp_out);
#else
    int fd = connect_posix_socket(endpoint_addr, connect_timeout_ms, not_found_out);
    if (fd < 0) {
        return false;
    }
    struct FdGuard {
        int f;
        ~FdGuard() {
            ::close(f);
        }
    } guard{fd};
    if (!fd_write_exact(fd, encoded_req.data(), encoded_req.size())) {
        return false;
    }
    return read_frame_from_fd(fd, resp_out, 0);
#endif
}

} // namespace

// --- Wire protocol implementation ---

std::optional<std::string> encode_daemon_frame(DaemonMsgType type, std::string_view payload) {
    if (payload.size() > daemon_max_frame_bytes) {
        return std::nullopt;
    }
    std::string out;
    out.reserve(daemon_header_bytes + payload.size());
    out.append(daemon_magic, sizeof(daemon_magic));
    append_u32(out, daemon_protocol_version);
    append_u32(out, static_cast<uint32_t>(type));
    append_u32(out, static_cast<uint32_t>(payload.size()));
    out.append(payload.data(), payload.size());
    return out;
}

bool decode_daemon_frame(std::string_view bytes, DaemonFrame& out) {
    if (bytes.size() < daemon_header_bytes) {
        return false;
    }
    if (std::memcmp(bytes.data(), daemon_magic, sizeof(daemon_magic)) != 0) {
        return false;
    }
    WireReader r(bytes.substr(8, 12));
    uint32_t ver = 0, type_raw = 0, payload_len = 0;
    if (!r.read_u32(ver) || !r.read_u32(type_raw) || !r.read_u32(payload_len)) {
        return false;
    }
    if (ver != daemon_protocol_version || !valid_msg_type(type_raw) ||
        payload_len > daemon_max_frame_bytes ||
        bytes.size() != daemon_header_bytes + static_cast<size_t>(payload_len)) {
        return false;
    }
    out.version = ver;
    out.type = static_cast<DaemonMsgType>(type_raw);
    out.payload.assign(bytes.data() + daemon_header_bytes, payload_len);
    return true;
}

std::optional<std::string> encode_status_resp(const DaemonStatus& status) {
    if (status.build_id.size() > daemon_max_frame_bytes ||
        status.endpoint.size() > daemon_max_frame_bytes ||
        48 + status.build_id.size() + status.endpoint.size() > daemon_max_frame_bytes) {
        return std::nullopt;
    }
    std::string out;
    out.reserve(48 + status.build_id.size() + status.endpoint.size());
    append_u64(out, status.pid);
    append_u64(out, status.uptime_secs);
    append_u64(out, status.requests_served);
    append_u64(out, status.rss_mib);
    append_u64(out, status.cache_entries);
    if (!append_str(out, status.build_id, daemon_max_frame_bytes) ||
        !append_str(out, status.endpoint, daemon_max_frame_bytes)) {
        return std::nullopt;
    }
    return out;
}

bool decode_status_resp(std::string_view payload, DaemonStatus& out) {
    if (payload.size() > daemon_max_frame_bytes) {
        return false;
    }
    WireReader r(payload);
    DaemonStatus parsed;
    if (!r.read_u64(parsed.pid) || !r.read_u64(parsed.uptime_secs) ||
        !r.read_u64(parsed.requests_served) || !r.read_u64(parsed.rss_mib) ||
        !r.read_u64(parsed.cache_entries) || !r.read_str(parsed.build_id) ||
        !r.read_str(parsed.endpoint) || !r.at_end()) {
        return false;
    }
    out = std::move(parsed);
    return true;
}

std::optional<std::string> encode_stop_resp(bool ok) {
    std::string out;
    append_u8(out, ok ? 1 : 0);
    return out;
}

bool decode_stop_resp(std::string_view payload, bool& ok_out) {
    WireReader r(payload);
    bool ok = false;
    if (!r.read_bool(ok) || !r.at_end()) {
        return false;
    }
    ok_out = ok;
    return true;
}

std::optional<std::string> encode_compile_req(const DaemonCompileReq& req) {
    if (!valid_compiler_id(req.build_id) || req.argv.size() > daemon_max_argv_count ||
        req.env.size() > daemon_max_env_count) {
        return std::nullopt;
    }
    std::string out = req.build_id;
    if (!append_str(out, req.cwd, daemon_max_frame_bytes)) {
        return std::nullopt;
    }
    if (out.size() + 4 > daemon_max_frame_bytes) {
        return std::nullopt;
    }
    append_u32(out, static_cast<uint32_t>(req.argv.size()));
    for (const auto& arg : req.argv) {
        if (!append_str(out, arg, daemon_max_frame_bytes)) {
            return std::nullopt;
        }
    }
    if (out.size() + 4 > daemon_max_frame_bytes) {
        return std::nullopt;
    }
    append_u32(out, static_cast<uint32_t>(req.env.size()));
    for (const auto& [k, v] : req.env) {
        if (!append_str(out, k, daemon_max_frame_bytes) ||
            !append_str(out, v, daemon_max_frame_bytes)) {
            return std::nullopt;
        }
    }
    if (out.size() + 3 > daemon_max_frame_bytes) {
        return std::nullopt;
    }
    append_u8(out, req.stdin_tty ? 1 : 0);
    append_u8(out, req.stdout_tty ? 1 : 0);
    append_u8(out, req.stderr_tty ? 1 : 0);
    return out;
}

bool decode_compile_req(std::string_view payload, DaemonCompileReq& out) {
    const auto id = payload.substr(0, compiler_id_size);
    if (payload.size() > daemon_max_frame_bytes || !valid_compiler_id(id)) {
        return false;
    }
    WireReader r(payload.substr(compiler_id_size));
    DaemonCompileReq parsed;
    parsed.build_id = id;
    if (!r.read_str(parsed.cwd)) {
        return false;
    }
    uint32_t argc = 0;
    if (!r.read_u32(argc) || argc > daemon_max_argv_count || argc > r.remaining() / 4) {
        return false;
    }
    parsed.argv.reserve(argc);
    for (uint32_t i = 0; i < argc; ++i) {
        std::string arg;
        if (!r.read_str(arg)) {
            return false;
        }
        parsed.argv.push_back(std::move(arg));
    }
    uint32_t envc = 0;
    if (!r.read_u32(envc) || envc > daemon_max_env_count || envc > r.remaining() / 8) {
        return false;
    }
    parsed.env.reserve(envc);
    for (uint32_t i = 0; i < envc; ++i) {
        std::string k, v;
        if (!r.read_str(k) || !r.read_str(v)) {
            return false;
        }
        parsed.env.emplace_back(std::move(k), std::move(v));
    }
    if (!r.read_bool(parsed.stdin_tty) || !r.read_bool(parsed.stdout_tty) ||
        !r.read_bool(parsed.stderr_tty) || !r.at_end()) {
        return false;
    }
    out = std::move(parsed);
    return true;
}

std::optional<std::string> encode_compile_resp(const DaemonCompileResp& resp) {
    std::string out;
    const size_t approx = 4 + 4 + resp.stdout_bytes.size() + 4 + resp.stderr_bytes.size() + 1 + 24;
    if (approx > daemon_max_frame_bytes) {
        return std::nullopt;
    }
    out.reserve(approx);
    append_i32(out, resp.exit_code);
    if (!append_str(out, resp.stdout_bytes, daemon_max_frame_bytes) ||
        !append_str(out, resp.stderr_bytes, daemon_max_frame_bytes)) {
        return std::nullopt;
    }
    if (out.size() + 25 > daemon_max_frame_bytes) {
        return std::nullopt;
    }
    append_u8(out, resp.daemon_hit ? 1 : 0);
    append_u64(out, resp.rss_mib);
    append_u64(out, resp.requests_served);
    append_u64(out, resp.cache_entries);
    return out;
}

bool decode_compile_resp(std::string_view payload, DaemonCompileResp& out) {
    if (payload.size() > daemon_max_frame_bytes) {
        return false;
    }
    WireReader r(payload);
    DaemonCompileResp parsed;
    if (!r.read_i32(parsed.exit_code) || !r.read_str(parsed.stdout_bytes) ||
        !r.read_str(parsed.stderr_bytes) || !r.read_bool(parsed.daemon_hit) ||
        !r.read_u64(parsed.rss_mib) || !r.read_u64(parsed.requests_served) ||
        !r.read_u64(parsed.cache_entries) || !r.at_end()) {
        return false;
    }
    out = std::move(parsed);
    return true;
}

// --- Endpoint & environment policy ---

std::string daemon_endpoint_key_for_identity(std::string_view build_id,
                                             const fs::path& compiler_exe,
                                             std::string_view user_identity, uint32_t integrity_rid,
                                             bool elevated, uint32_t pool_slot) {
    std::error_code ec;
    const fs::path canonical = fs::weakly_canonical(compiler_exe, ec);
    const std::string exe_str = (ec ? compiler_exe : canonical).generic_string();
    const std::string id_override = clynx_env("DAEMON_ID").value_or("");
    const std::string sock_override = clynx_env("DAEMON_SOCKET").value_or("");

    Hasher h;
    h.update("clynx-daemon-endpoint-2\n");
    h.update(std::to_string(build_id.size())).update(":").update(build_id).update("\n");
    h.update(std::to_string(exe_str.size())).update(":").update(exe_str).update("\n");
    h.update(std::to_string(user_identity.size())).update(":").update(user_identity).update("\n");
    h.update("il:").update(std::to_string(integrity_rid)).update("\n");
    h.update("elev:").update(elevated ? "1\n" : "0\n");
    h.update(std::to_string(id_override.size())).update(":").update(id_override).update("\n");
    h.update(std::to_string(sock_override.size())).update(":").update(sock_override).update("\n");
    if (pool_slot > 0) {
        h.update("pool:").update(std::to_string(pool_slot)).update("\n");
    }
    return h.hex_digest().substr(0, 32);
}

std::string daemon_endpoint_key(std::string_view build_id, const fs::path& compiler_exe,
                                uint32_t pool_slot) {
    const std::string user = current_user_identity();
    uint32_t integrity_rid = 0;
    bool elevated = false;
#ifdef _WIN32
    WindowsProcessIdentity self_id;
    if (query_process_identity(GetCurrentProcess(), self_id)) {
        integrity_rid = static_cast<uint32_t>(self_id.integrity_rid);
        elevated = self_id.elevated;
    }
#endif
    return daemon_endpoint_key_for_identity(build_id, compiler_exe, user, integrity_rid, elevated,
                                            pool_slot);
}

std::string daemon_endpoint_address(std::string_view build_id, const fs::path& compiler_exe,
                                    uint32_t pool_slot) {
    const auto sock_override = clynx_env("DAEMON_SOCKET");
#ifdef _WIN32
    if (sock_override && !sock_override->empty() && sock_override->starts_with(R"(\\.\pipe\)")) {
        if (pool_slot > 0) {
            return *sock_override + "-pool-" + std::to_string(pool_slot);
        }
        return *sock_override;
    }
    return std::string(R"(\\.\pipe\clynx-daemon-)") +
           daemon_endpoint_key(build_id, compiler_exe, pool_slot);
#else
    if (sock_override && !sock_override->empty()) {
        const fs::path p(*sock_override);
        if (p.is_absolute()) {
            if (pool_slot > 0) {
                return p.string() + ".pool-" + std::to_string(pool_slot);
            }
            return p.string();
        }
    }
    fs::path base;
    if (const auto xdg = environment_value("XDG_RUNTIME_DIR"); xdg && !xdg->empty()) {
        const fs::path xdg_path(*xdg);
        if (xdg_path.is_absolute()) {
            base = xdg_path / "clynx";
        }
    }
    if (base.empty()) {
        if (const auto home = environment_value("HOME"); home && !home->empty()) {
            const fs::path home_path(*home);
            if (home_path.is_absolute()) {
                base = home_path / ".cache" / "clynx";
            }
        }
    }
    if (base.empty()) {
        return {};
    }
    return (base / ("daemon-" + daemon_endpoint_key(build_id, compiler_exe, pool_slot) + ".sock"))
        .string();
#endif
}

std::optional<bool> daemon_env_enabled() {
    const auto val = clynx_env("DAEMON");
    if (!val || val->empty()) {
        return std::nullopt;
    }
    if (ascii_iequals(*val, "1") || ascii_iequals(*val, "on") || ascii_iequals(*val, "auto") ||
        ascii_iequals(*val, "true")) {
        return true;
    }
    if (ascii_iequals(*val, "0") || ascii_iequals(*val, "off") || ascii_iequals(*val, "false")) {
        return false;
    }
    return std::nullopt;
}

uint64_t resolve_daemon_idle_secs(std::optional<uint64_t> flag_override) {
    if (flag_override) {
        return std::clamp<uint64_t>(*flag_override, 1, 86400);
    }
    if (const auto env = clynx_env("DAEMON_IDLE_SECS"); env && !env->empty()) {
        if (const auto parsed = parse_u64_env(*env)) {
            return std::clamp<uint64_t>(*parsed, 1, 86400);
        }
    }
    return daemon_default_idle_secs;
}

uint64_t resolve_daemon_max_rss_mib(std::optional<uint64_t> flag_override) {
    if (flag_override) {
        return std::clamp<uint64_t>(*flag_override, 64, 65536);
    }
    if (const auto env = clynx_env("DAEMON_MAX_RSS_MIB"); env && !env->empty()) {
        if (const auto parsed = parse_u64_env(*env)) {
            return std::clamp<uint64_t>(*parsed, 64, 65536);
        }
    }
    return daemon_default_max_rss_mib;
}

uint32_t resolve_daemon_max_workers() {
    if (const auto env = clynx_env("DAEMON_MAX_WORKERS"); env && !env->empty()) {
        if (const auto parsed = parse_u64_env(*env)) {
            return static_cast<uint32_t>(std::clamp<uint64_t>(*parsed, 1, daemon_max_pool_workers));
        }
    }
    return daemon_max_pool_workers;
}

bool daemon_should_bypass(int argc, const char* const* argv) {
    if (argc < 2) {
        return true;
    }
    // Check environment overrides that require direct execution / fault injection / verification.
    if (const auto no_inc = clynx_env("NO_INCREMENTAL");
        no_inc && !no_inc->empty() && *no_inc != "0") {
        return true;
    }
    for (const char* env_name : {"CRUX_VERIFY_INCREMENTAL", "CLYNX_VERIFY_INCREMENTAL"}) {
        if (const auto v = environment_value(env_name); v && !v->empty() && *v != "0") {
            return true;
        }
    }
    // Bypass whenever any CRUX_INTERNAL_* / CLYNX_INTERNAL_* env var is set EXCEPT an explicit
    // safe allowlist so `static const` latched fault/limit hooks can never poison the daemon.
    auto is_safe_internal_var = [](std::string_view key) {
        return ascii_iequals(key, "CRUX_INTERNAL_VENDOR_ROOT") ||
               ascii_iequals(key, "CRUX_INTERNAL_NOOP_CHECKED") ||
               ascii_iequals(key, "CRUX_INTERNAL_TIMINGS_ORIGIN");
    };
    bool has_unsafe_internal = false;
#ifdef _WIN32
    if (LPWCH block = GetEnvironmentStringsW()) {
        for (const wchar_t* cur = block; *cur != L'\0';) {
            const size_t len = std::wcslen(cur);
            const std::wstring_view entry(cur, len);
            cur += len + 1;
            if (entry.empty() || entry[0] == L'=') {
                continue;
            }
            const size_t eq = entry.find(L'=');
            if (eq == std::wstring_view::npos || eq == 0) {
                continue;
            }
            const std::string key = utf16_to_utf8(entry.substr(0, eq));
            if ((ascii_istarts_with(key, "CRUX_INTERNAL_") ||
                 ascii_istarts_with(key, "CLYNX_INTERNAL_")) &&
                !is_safe_internal_var(key)) {
                const std::wstring_view val = entry.substr(eq + 1);
                if (!val.empty()) {
                    has_unsafe_internal = true;
                    break;
                }
            }
        }
        FreeEnvironmentStringsW(block);
    }
#else
    if (environ) {
        for (char** cur = environ; *cur != nullptr; ++cur) {
            const std::string_view entry(*cur);
            const size_t eq = entry.find('=');
            if (eq == std::string_view::npos || eq == 0) {
                continue;
            }
            const std::string_view key = entry.substr(0, eq);
            if ((ascii_istarts_with(key, "CRUX_INTERNAL_") ||
                 ascii_istarts_with(key, "CLYNX_INTERNAL_")) &&
                !is_safe_internal_var(key)) {
                if (eq + 1 < entry.size()) {
                    has_unsafe_internal = true;
                    break;
                }
            }
        }
    }
#endif
    if (has_unsafe_internal) {
        return true;
    }

    const std::string_view cmd = argv[1];
    if (cmd == "help" || cmd == "--help" || cmd == "-h" || cmd == "--version" ||
        cmd == "capabilities" || cmd == "run" || cmd == "doc" || cmd == "--lsp" ||
        cmd == "--daemon-serve" || cmd == "--daemon-status" || cmd == "--daemon-stop") {
        return true;
    }
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--no-daemon" || arg == "--no-incremental" || arg == "--verify-incremental" ||
            arg == "--daemon-serve" || arg == "--daemon-status" || arg == "--daemon-stop" ||
            arg == "--help" || arg == "-h" || arg == "--version" || arg == "--emit-llvm" ||
            arg == "--lsp" || arg == "-" || arg.starts_with("--dump-")) {
            return true;
        }
    }
    return false;
}

bool daemon_should_bypass(const std::vector<std::string>& argv) {
    std::vector<const char*> ptrs;
    ptrs.reserve(argv.size());
    for (const auto& a : argv) {
        ptrs.push_back(a.c_str());
    }
    return daemon_should_bypass(static_cast<int>(ptrs.size()), ptrs.data());
}

bool is_daemon_forwarded_env_key(std::string_view key) {
    if (key.empty()) {
        return false;
    }
    if (ascii_istarts_with(key, "CLYNX_") || ascii_istarts_with(key, "CRUX_")) {
        // Never forward daemon transport/toggle vars that could recurse or confuse endpoint state.
        if (ascii_iequals(key, "CLYNX_DAEMON") || ascii_iequals(key, "CRUX_DAEMON") ||
            ascii_iequals(key, "CLYNX_DAEMON_ID") || ascii_iequals(key, "CRUX_DAEMON_ID") ||
            ascii_iequals(key, "CLYNX_DAEMON_SOCKET") || ascii_iequals(key, "CRUX_DAEMON_SOCKET") ||
            ascii_iequals(key, "CLYNX_DAEMON_IDLE_SECS") ||
            ascii_iequals(key, "CRUX_DAEMON_IDLE_SECS") ||
            ascii_iequals(key, "CLYNX_DAEMON_MAX_RSS_MIB") ||
            ascii_iequals(key, "CRUX_DAEMON_MAX_RSS_MIB") ||
            ascii_iequals(key, "CLYNX_DAEMON_MAX_WORKERS") ||
            ascii_iequals(key, "CRUX_DAEMON_MAX_WORKERS")) {
            return false;
        }
        return true;
    }
    static constexpr std::string_view kAllowed[] = {
        "PATH",
        "PATHEXT",
        "LOCALAPPDATA",
        "APPDATA",
        "USERPROFILE",
        "HOMEDRIVE",
        "HOMEPATH",
        "HOME",
        "XDG_CACHE_HOME",
        "XDG_CONFIG_HOME",
        "XDG_RUNTIME_DIR",
        "TEMP",
        "TMP",
        "TMPDIR",
        "SYSTEMROOT",
        "WINDIR",
        "COMSPEC",
        "VCINSTALLDIR",
        "VCToolsInstallDir",
        "WindowsSdkDir",
        "INCLUDE",
        "LIB",
        "LIBPATH",
        "NO_COLOR",
        "FORCE_COLOR",
        "CLICOLOR",
        "CLICOLOR_FORCE",
        "TERM",
        "COLORTERM",
        "CI",
        "TZ",
        "LANG",
        "LC_ALL",
    };
    for (const auto allowed : kAllowed) {
        if (ascii_iequals(key, allowed)) {
            return true;
        }
    }
    return false;
}

std::vector<std::pair<std::string, std::string>> collect_daemon_client_env() {
    std::vector<std::pair<std::string, std::string>> env;
#ifdef _WIN32
    LPWCH block = GetEnvironmentStringsW();
    if (!block) {
        return env;
    }
    for (const wchar_t* cur = block; *cur != L'\0';) {
        const size_t len = std::wcslen(cur);
        const std::wstring_view entry(cur, len);
        cur += len + 1;
        // Skip Windows per-drive hidden vars like `=C:=...`
        if (entry.empty() || entry[0] == L'=') {
            continue;
        }
        const size_t eq = entry.find(L'=');
        if (eq == std::wstring_view::npos || eq == 0) {
            continue;
        }
        std::string key = utf16_to_utf8(entry.substr(0, eq));
        if (!is_daemon_forwarded_env_key(key)) {
            continue;
        }
        std::string val = utf16_to_utf8(entry.substr(eq + 1));
        env.emplace_back(std::move(key), std::move(val));
        if (env.size() >= daemon_max_env_count) {
            break;
        }
    }
    FreeEnvironmentStringsW(block);
#else
    if (environ) {
        for (char** cur = environ; *cur != nullptr; ++cur) {
            const std::string_view entry(*cur);
            const size_t eq = entry.find('=');
            if (eq == std::string_view::npos || eq == 0) {
                continue;
            }
            const std::string_view key = entry.substr(0, eq);
            if (!is_daemon_forwarded_env_key(key)) {
                continue;
            }
            env.emplace_back(std::string(key), std::string(entry.substr(eq + 1)));
            if (env.size() >= daemon_max_env_count) {
                break;
            }
        }
    }
#endif
    return env;
}

namespace {
std::string canonical_env_lookup_key(std::string_view key) {
    std::string out(key);
#ifdef _WIN32
    for (char& c : out) {
        if (c >= 'a' && c <= 'z') {
            c = static_cast<char>(c - 'a' + 'A');
        }
    }
#endif
    return out;
}
} // namespace

DaemonCompileReq build_daemon_compile_req(int argc, const char* const* argv) {
    std::vector<std::string> vec;
    vec.reserve(static_cast<size_t>(std::max(argc, 0)));
    for (int i = 0; i < argc; ++i) {
        vec.emplace_back(argv[i] ? argv[i] : "");
    }
    return build_daemon_compile_req(vec, {}, false);
}

DaemonCompileReq
build_daemon_compile_req(const std::vector<std::string>& argv,
                         const std::vector<std::pair<std::string, std::string>>& env_overrides,
                         bool capture_stdio) {
    DaemonCompileReq req;
    std::error_code ec;
    req.cwd = fs::current_path(ec).string();
    req.argv.reserve(argv.size());
    for (size_t i = 0; i < argv.size(); ++i) {
        if (i > 0 && argv[i] == "--daemon") {
            continue;
        }
        req.argv.push_back(argv[i]);
    }
    req.env = collect_daemon_client_env();
    if (!env_overrides.empty()) {
        std::unordered_map<std::string, size_t> index_by_key;
        index_by_key.reserve(req.env.size() + env_overrides.size());
        for (size_t i = 0; i < req.env.size(); ++i) {
            index_by_key[canonical_env_lookup_key(req.env[i].first)] = i;
        }
        for (const auto& [k, v] : env_overrides) {
            if (!is_daemon_forwarded_env_key(k)) {
                continue;
            }
            const std::string canon = canonical_env_lookup_key(k);
            if (const auto it = index_by_key.find(canon); it != index_by_key.end()) {
                req.env[it->second].first = k;
                req.env[it->second].second = v;
            } else if (req.env.size() < daemon_max_env_count) {
                index_by_key.emplace(canon, req.env.size());
                req.env.emplace_back(k, v);
            }
        }
    }
    if (capture_stdio) {
        req.stdin_tty = false;
        req.stdout_tty = false;
        req.stderr_tty = false;
    } else {
#ifdef _WIN32
        auto is_console = [](DWORD std_handle) {
            const HANDLE h = GetStdHandle(std_handle);
            DWORD mode = 0;
            return h && h != INVALID_HANDLE_VALUE && GetConsoleMode(h, &mode) != 0;
        };
        req.stdin_tty = is_console(STD_INPUT_HANDLE);
        req.stdout_tty = is_console(STD_OUTPUT_HANDLE);
        req.stderr_tty = is_console(STD_ERROR_HANDLE);
#else
        req.stdin_tty = ::isatty(0) != 0;
        req.stdout_tty = ::isatty(1) != 0;
        req.stderr_tty = ::isatty(2) != 0;
#endif
    }
    return req;
}

uint64_t daemon_current_rss_mib() {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (K32GetProcessMemoryInfo(GetCurrentProcess(),
                                reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        return static_cast<uint64_t>(pmc.WorkingSetSize) / (1024ULL * 1024ULL);
    }
    return 0;
#elif defined(__linux__)
    std::ifstream in("/proc/self/statm");
    uint64_t size_pages = 0, rss_pages = 0;
    if (in >> size_pages >> rss_pages) {
        const long page_size = ::sysconf(_SC_PAGESIZE);
        if (page_size > 0) {
            return (rss_pages * static_cast<uint64_t>(page_size)) / (1024ULL * 1024ULL);
        }
    }
    return 0;
#else
    struct rusage ru{};
    if (::getrusage(RUSAGE_SELF, &ru) == 0) {
#if defined(__APPLE__)
        return static_cast<uint64_t>(ru.ru_maxrss) / (1024ULL * 1024ULL);
#else
        return static_cast<uint64_t>(ru.ru_maxrss) / 1024ULL;
#endif
    }
    return 0;
#endif
}

bool daemon_is_server_process() noexcept {
    return g_is_server_process.load(std::memory_order_acquire);
}

void daemon_set_server_process(bool value) noexcept {
    g_is_server_process.store(value, std::memory_order_release);
}

// --- Client operations ---

std::optional<DaemonStatus> daemon_query_status(std::string_view build_id,
                                                const fs::path& compiler_exe, uint32_t pool_slot) {
    const std::string addr = daemon_endpoint_address(build_id, compiler_exe, pool_slot);
    if (addr.empty()) {
        return std::nullopt;
    }
    const auto req = encode_daemon_frame(DaemonMsgType::StatusReq, {});
    if (!req) {
        return std::nullopt;
    }
    DaemonFrame resp;
    bool not_found = false;
    if (!send_rpc(addr, *req, resp, daemon_connect_timeout_ms, not_found) ||
        resp.type != DaemonMsgType::StatusResp) {
        return std::nullopt;
    }
    DaemonStatus status;
    if (!decode_status_resp(resp.payload, status)) {
        return std::nullopt;
    }
    return status;
}

std::vector<DaemonWorkerStatus> daemon_query_all_status(std::string_view build_id,
                                                        const fs::path& compiler_exe) {
    std::vector<DaemonWorkerStatus> active;
    active.reserve(daemon_max_pool_workers);
    for (uint32_t slot = 0; slot < daemon_max_pool_workers; ++slot) {
        if (auto st = daemon_query_status(build_id, compiler_exe, slot)) {
            active.push_back(DaemonWorkerStatus{slot, std::move(*st)});
        }
    }
    return active;
}

namespace {
bool daemon_send_stop_once(std::string_view build_id, const fs::path& compiler_exe,
                           uint32_t pool_slot) {
    const std::string addr = daemon_endpoint_address(build_id, compiler_exe, pool_slot);
    if (addr.empty()) {
        return false;
    }
    const auto req = encode_daemon_frame(DaemonMsgType::StopReq, {});
    if (!req) {
        return false;
    }
    DaemonFrame resp;
    bool not_found = false;
    if (!send_rpc(addr, *req, resp, daemon_connect_timeout_ms, not_found) ||
        resp.type != DaemonMsgType::StopResp) {
        return false;
    }
    bool ok = false;
    return decode_stop_resp(resp.payload, ok) && ok;
}

void wait_endpoint_gone(std::string_view build_id, const fs::path& compiler_exe, uint32_t pool_slot,
                        uint32_t max_wait_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(max_wait_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (!daemon_query_status(build_id, compiler_exe, pool_slot)) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}
} // namespace

bool daemon_request_stop(std::string_view build_id, const fs::path& compiler_exe,
                         uint32_t pool_slot) {
    if (!daemon_send_stop_once(build_id, compiler_exe, pool_slot)) {
        return false;
    }
    wait_endpoint_gone(build_id, compiler_exe, pool_slot, 500);
    return true;
}

uint32_t daemon_request_stop_all(std::string_view build_id, const fs::path& compiler_exe) {
    std::vector<uint32_t> stopped_slots;
    for (uint32_t slot = 0; slot < daemon_max_pool_workers; ++slot) {
        if (daemon_send_stop_once(build_id, compiler_exe, slot)) {
            stopped_slots.push_back(slot);
        }
    }
    for (const uint32_t slot : stopped_slots) {
        wait_endpoint_gone(build_id, compiler_exe, slot, 500);
    }
    return static_cast<uint32_t>(stopped_slots.size());
}

bool daemon_spawn_server_process(const fs::path& compiler_exe, std::optional<uint64_t> idle_secs,
                                 std::optional<uint64_t> max_rss_mib, uint32_t pool_slot) {
#ifdef _WIN32
    std::wstring cmdline = quote_win_arg(compiler_exe.wstring()) + L" --daemon-serve";
    if (pool_slot > 0) {
        cmdline += L" --pool-slot=" + std::to_wstring(pool_slot);
    }
    if (idle_secs) {
        cmdline += L" --idle-timeout=" + std::to_wstring(*idle_secs);
    }
    if (max_rss_mib) {
        cmdline += L" --max-rss-mib=" + std::to_wstring(*max_rss_mib);
    }
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const DWORD base_flags = CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP;
    std::wstring cmd_copy = cmdline;
    BOOL ok = CreateProcessW(compiler_exe.c_str(), cmd_copy.data(), nullptr, nullptr, FALSE,
                             base_flags | CREATE_BREAKAWAY_FROM_JOB, nullptr, nullptr, &si, &pi);
    if (!ok) {
        // Parent job object may disallow breakaway: retry without CREATE_BREAKAWAY_FROM_JOB.
        cmd_copy = cmdline;
        ok = CreateProcessW(compiler_exe.c_str(), cmd_copy.data(), nullptr, nullptr, FALSE,
                            base_flags, nullptr, nullptr, &si, &pi);
    }
    if (!ok) {
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
#else
    std::vector<std::string> args;
    args.push_back(compiler_exe.string());
    args.push_back("--daemon-serve");
    if (pool_slot > 0) {
        args.push_back("--pool-slot=" + std::to_string(pool_slot));
    }
    if (idle_secs) {
        args.push_back("--idle-timeout=" + std::to_string(*idle_secs));
    }
    if (max_rss_mib) {
        args.push_back("--max-rss-mib=" + std::to_string(*max_rss_mib));
    }
    const pid_t pid = ::fork();
    if (pid < 0) {
        return false;
    }
    if (pid == 0) {
        // Grandchild double-fork so the daemon is reparented to init (no zombies) and fully
        // detached from the caller's session & stdio pipes.
        (void)::setsid();
        const pid_t grand = ::fork();
        if (grand != 0) {
            ::_exit(grand < 0 ? 1 : 0);
        }
        const int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            (void)::dup2(devnull, 0);
            (void)::dup2(devnull, 1);
            (void)::dup2(devnull, 2);
            if (devnull > 2) {
                ::close(devnull);
            }
        }
        daemon_close_inherited_fds();
        std::vector<char*> cargv;
        cargv.reserve(args.size() + 1);
        for (auto& a : args) {
            cargv.push_back(a.data());
        }
        cargv.push_back(nullptr);
        ::execv(compiler_exe.c_str(), cargv.data());
        ::_exit(127);
    }
    // Reap intermediate child immediately.
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return true;
#endif
}

bool daemon_start_detached(const fs::path& compiler_exe, std::string_view build_id,
                           std::optional<uint64_t> idle_secs, std::optional<uint64_t> max_rss_mib,
                           uint32_t pool_slot) {
    const std::string addr = daemon_endpoint_address(build_id, compiler_exe, pool_slot);
    if (addr.empty()) {
        return false;
    }
    // Fast check if already running.
    if (daemon_query_status(build_id, compiler_exe, pool_slot)) {
        return true;
    }

    std::optional<uint64_t> effective_idle = idle_secs;
    if (!effective_idle && pool_slot > 0) {
        effective_idle =
            std::min<uint64_t>(resolve_daemon_idle_secs(), daemon_pool_worker_idle_secs);
    }
    if (!daemon_spawn_server_process(compiler_exe, effective_idle, max_rss_mib, pool_slot)) {
        return false;
    }

    // Poll until the spawned daemon binds and answers STATUS (bounded wait).
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(daemon_spawn_wait_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (daemon_query_status(build_id, compiler_exe, pool_slot)) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

bool daemon_try_compile(std::string_view build_id, const fs::path& compiler_exe,
                        DaemonCompileReq req, DaemonCompileResp& resp, bool auto_spawn,
                        uint32_t pool_slot) {
    if (!valid_compiler_id(build_id)) {
        return false;
    }
    req.build_id = build_id;
    const uint32_t clamped_slot = pool_slot < daemon_max_pool_workers ? pool_slot : 0;
    const std::string addr = daemon_endpoint_address(build_id, compiler_exe, clamped_slot);
    if (addr.empty()) {
        return false;
    }
    const auto payload = encode_compile_req(req);
    if (!payload) {
        return false;
    }
    const auto frame = encode_daemon_frame(DaemonMsgType::CompileReq, *payload);
    if (!frame) {
        return false;
    }

    DaemonFrame raw_resp;
    bool not_found = false;
    if (!send_rpc(addr, *frame, raw_resp, daemon_compile_connect_timeout_ms, not_found)) {
        if (!not_found || !auto_spawn) {
            return false;
        }
        {
            static std::array<std::mutex, daemon_max_pool_workers> slot_spawn_mu;
            const std::lock_guard<std::mutex> lock(slot_spawn_mu[clamped_slot]);
            if (!daemon_start_detached(compiler_exe, build_id, std::nullopt, std::nullopt,
                                       clamped_slot)) {
                return false;
            }
        }
        not_found = false;
        if (!send_rpc(addr, *frame, raw_resp, daemon_compile_connect_timeout_ms, not_found)) {
            return false;
        }
    }
    if (raw_resp.type != DaemonMsgType::CompileResp) {
        return false;
    }
    return decode_compile_resp(raw_resp.payload, resp);
}

std::string format_daemon_status_json(const std::vector<DaemonWorkerStatus>& workers,
                                      std::string_view build_id,
                                      std::string_view primary_endpoint) {
    std::ostringstream oss;
    if (workers.empty()) {
        oss << "{\"status\":\"stopped\",\"build_id\":" << json_string(std::string(build_id))
            << ",\"endpoint\":" << json_string(std::string(primary_endpoint))
            << ",\"active_workers\":0,\"workers\":[]}\n";
        return oss.str();
    }
    const DaemonWorkerStatus* primary = &workers.front();
    uint64_t total_requests = 0;
    for (const auto& w : workers) {
        total_requests += w.status.requests_served;
        if (w.slot == 0) {
            primary = &w;
        }
    }
    const auto& s = primary->status;
    oss << "{\"status\":\"running\",\"pid\":" << s.pid << ",\"uptime_secs\":" << s.uptime_secs
        << ",\"requests_served\":" << s.requests_served
        << ",\"total_requests_served\":" << total_requests << ",\"rss_mib\":" << s.rss_mib
        << ",\"cache_entries\":" << s.cache_entries << ",\"build_id\":" << json_string(s.build_id)
        << ",\"endpoint\":" << json_string(s.endpoint) << ",\"active_workers\":" << workers.size()
        << ",\"workers\":[";
    for (size_t i = 0; i < workers.size(); ++i) {
        const auto& w = workers[i];
        if (i > 0) {
            oss << ',';
        }
        oss << "{\"slot\":" << w.slot << ",\"pid\":" << w.status.pid
            << ",\"uptime_secs\":" << w.status.uptime_secs
            << ",\"requests_served\":" << w.status.requests_served
            << ",\"rss_mib\":" << w.status.rss_mib
            << ",\"cache_entries\":" << w.status.cache_entries
            << ",\"endpoint\":" << json_string(w.status.endpoint) << '}';
    }
    oss << "]}\n";
    return oss.str();
}

std::string format_daemon_status_human(const std::vector<DaemonWorkerStatus>& workers) {
    std::ostringstream oss;
    if (workers.empty()) {
        oss << "Daemon status: stopped\n";
        return oss.str();
    }
    const DaemonWorkerStatus* primary = &workers.front();
    uint64_t total_requests = 0;
    for (const auto& w : workers) {
        total_requests += w.status.requests_served;
        if (w.slot == 0) {
            primary = &w;
        }
    }
    const auto& s = primary->status;
    oss << "Daemon status: running\n"
        << "  pid:             " << s.pid << '\n'
        << "  uptime_secs:     " << s.uptime_secs << '\n'
        << "  requests_served: " << s.requests_served << '\n'
        << "  rss_mib:         " << s.rss_mib << '\n'
        << "  cache_entries:   " << s.cache_entries << '\n'
        << "  build_id:        " << s.build_id << '\n'
        << "  endpoint:        " << s.endpoint << '\n'
        << "  active_workers:  " << workers.size() << '\n';
    if (workers.size() > 1) {
        oss << "  total_requests:  " << total_requests << '\n';
        for (const auto& w : workers) {
            oss << "  worker " << w.slot << ": pid=" << w.status.pid
                << " requests=" << w.status.requests_served << " rss_mib=" << w.status.rss_mib
                << " cache_entries=" << w.status.cache_entries << '\n';
        }
    }
    return oss.str();
}

// --- Server loop (`cruxc --daemon-serve`) ---

int daemon_serve(const DaemonServeOptions& options, const DaemonCompileHandler& handler,
                 const DaemonEvictCallback& on_evict, const DaemonCacheCountCallback& cache_count) {
    const std::string endpoint_addr =
        daemon_endpoint_address(options.build_id, options.compiler_exe, options.pool_slot);
    if (endpoint_addr.empty()) {
        std::fprintf(stderr, "cruxc: daemon: cannot determine local IPC endpoint\n");
        return 1;
    }

    // Apply low background scheduling priority (BelowNormal + EcoQoS opt-out on Windows) so a
    // resident daemon never interferes with foreground interactive apps.
    set_process_priority(resolve_process_priority(""));
    daemon_set_server_process(true);
    g_stop_requested.store(false, std::memory_order_release);

    struct ServerReset {
        ~ServerReset() {
            daemon_set_server_process(false);
        }
    } server_reset;

    const auto started = std::chrono::steady_clock::now();
    auto elapsed_since_start_ms = [&]() -> int64_t {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now() - started)
            .count();
    };
    std::atomic<int64_t> last_activity_ms{0};
    std::atomic<uint64_t> requests_served{0};
    std::atomic<uint32_t> inflight_compiles{0};

    auto make_status = [&]() -> DaemonStatus {
        DaemonStatus s;
#ifdef _WIN32
        s.pid = static_cast<uint64_t>(_getpid());
#else
        s.pid = static_cast<uint64_t>(::getpid());
#endif
        s.uptime_secs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                                  std::chrono::steady_clock::now() - started)
                                                  .count());
        s.requests_served = requests_served.load(std::memory_order_acquire);
        s.rss_mib = daemon_current_rss_mib();
        s.cache_entries = cache_count ? cache_count() : 0;
        s.build_id = options.build_id;
        s.endpoint = endpoint_addr;
        return s;
    };

    auto check_rss_guardrail = [&]() -> bool {
        if (options.max_rss_mib == 0) {
            return false;
        }
        if (daemon_current_rss_mib() <= options.max_rss_mib) {
            return false;
        }
        if (on_evict) {
            on_evict();
        }
        // Re-check after evicting in-memory caches: if still over cap, exit cleanly so the next
        // request spawns a fresh daemon.
        return daemon_current_rss_mib() > options.max_rss_mib;
    };

    // Dedicated serialized compile worker thread so STATUS and STOP requests answer immediately
    // on the listener thread without ever blocking behind an active compile, while CompileReq
    // execution remains strictly single-threaded per daemon process (zero shared-global races).
    constexpr size_t kMaxQueuedCompiles = 12;
    struct PendingCompile {
#ifdef _WIN32
        HANDLE pipe = INVALID_HANDLE_VALUE;
#else
        int client_fd = -1;
#endif
        DaemonCompileReq req;
    };
    std::mutex queue_mu;
    std::condition_variable queue_cv;
    std::deque<PendingCompile> compile_queue;
    bool queue_shutdown = false;

    auto close_pending_item = [](PendingCompile& item) {
#ifdef _WIN32
        if (item.pipe != INVALID_HANDLE_VALUE) {
            DisconnectNamedPipe(item.pipe);
            CloseHandle(item.pipe);
            item.pipe = INVALID_HANDLE_VALUE;
        }
#else
        if (item.client_fd >= 0) {
            ::close(item.client_fd);
            item.client_fd = -1;
        }
#endif
    };

    auto run_compile_worker = [&]() {
        for (;;) {
            PendingCompile item;
            {
                std::unique_lock<std::mutex> lock(queue_mu);
                queue_cv.wait(lock, [&] {
                    return queue_shutdown || g_stop_requested.load(std::memory_order_acquire) ||
                           !compile_queue.empty();
                });
                if (g_stop_requested.load(std::memory_order_acquire)) {
                    std::deque<PendingCompile> dropped;
                    dropped.swap(compile_queue);
                    lock.unlock();
                    for (auto& d : dropped) {
                        close_pending_item(d);
                        inflight_compiles.fetch_sub(1, std::memory_order_acq_rel);
                    }
                    break;
                }
                if (compile_queue.empty()) {
                    if (queue_shutdown) {
                        break;
                    }
                    continue;
                }
                item = std::move(compile_queue.front());
                compile_queue.pop_front();
            }
            {
                struct InflightGuard {
                    PendingCompile& pending;
                    decltype(close_pending_item)& closer;
                    std::atomic<int64_t>& last_act;
                    decltype(elapsed_since_start_ms)& elapsed;
                    std::atomic<uint32_t>& inflight;
                    ~InflightGuard() {
                        closer(pending);
                        last_act.store(elapsed(), std::memory_order_release);
                        inflight.fetch_sub(1, std::memory_order_acq_rel);
                    }
                } inflight_guard{item, close_pending_item, last_activity_ms, elapsed_since_start_ms,
                                 inflight_compiles};
                DaemonCompileResp cresp;
                try {
                    cresp = handler(item.req);
                } catch (const std::exception& ex) {
                    cresp.exit_code = 1;
                    cresp.stderr_bytes =
                        std::string("cruxc: daemon internal error: ") + ex.what() + "\n";
                } catch (...) {
                    cresp.exit_code = 1;
                    cresp.stderr_bytes = "cruxc: daemon internal error: unknown exception\n";
                }
                try {
                    const uint64_t served =
                        requests_served.fetch_add(1, std::memory_order_acq_rel) + 1;
                    cresp.requests_served = served;
                    cresp.rss_mib = daemon_current_rss_mib();
                    cresp.cache_entries = cache_count ? cache_count() : 0;
                    if (const auto body = encode_compile_resp(cresp)) {
                        if (const auto resp_bytes =
                                encode_daemon_frame(DaemonMsgType::CompileResp, *body)) {
#ifdef _WIN32
                            if (pipe_write_exact_overlapped(item.pipe, resp_bytes->data(),
                                                            resp_bytes->size(), 30000)) {
                                pipe_wait_client_close_bounded(item.pipe, 500);
                            }
#else
                            (void)fd_write_exact(item.client_fd, resp_bytes->data(),
                                                 resp_bytes->size(), 30000);
#endif
                        }
                    }
                } catch (...) { // NOLINT(bugprone-empty-catch): best-effort reply; InflightGuard
                                // cleans up
                    // Best-effort reply; InflightGuard closes the handle and decrements inflight.
                }
            }
            try {
                if (!g_stop_requested.load(std::memory_order_acquire) && check_rss_guardrail()) {
                    g_stop_requested.store(true, std::memory_order_release);
                    queue_cv.notify_all();
#ifdef _WIN32
                    if (HANDLE ev = g_stop_event.load(std::memory_order_acquire)) {
                        SetEvent(ev);
                    }
#endif
                }
            } catch (...) { // NOLINT(bugprone-empty-catch): best-effort RSS check
            }
        }
    };

    auto stop_and_join_worker = [&](std::thread& worker) {
        std::deque<PendingCompile> leftover;
        {
            const std::lock_guard<std::mutex> lock(queue_mu);
            queue_shutdown = true;
            leftover.swap(compile_queue);
        }
        queue_cv.notify_all();
        for (auto& item : leftover) {
            close_pending_item(item);
            inflight_compiles.fetch_sub(1, std::memory_order_acq_rel);
        }
        if (worker.joinable()) {
            worker.join();
        }
    };
    struct WorkerGuard {
        decltype(stop_and_join_worker)& stop;
        std::thread& worker;
        ~WorkerGuard() {
            try {
                stop(worker);
            } catch (...) { // NOLINT(bugprone-empty-catch): destructor must not throw
            }
        }
    };

#ifdef _WIN32
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!build_owner_only_sd(sd)) {
        std::fprintf(stderr, "cruxc: daemon: failed to build owner-only security descriptor\n");
        return 1;
    }
    struct SdGuard {
        PSECURITY_DESCRIPTOR p;
        ~SdGuard() {
            if (p) {
                LocalFree(p);
            }
        }
    } sd_guard{sd};

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = sd;
    sa.bInheritHandle = FALSE;

    constexpr DWORD kMaxPipeInstances = 16;
    const std::wstring wide_pipe = utf8_to_utf16(endpoint_addr);
    auto create_pipe_instance = [&](bool first) -> HANDLE {
        const DWORD open_mode =
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0);
        return CreateNamedPipeW(wide_pipe.c_str(), open_mode,
                                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT |
                                    PIPE_REJECT_REMOTE_CLIENTS,
                                kMaxPipeInstances, 65536, 65536, 0, &sa);
    };

    HANDLE pipe = create_pipe_instance(true);
    if (pipe == INVALID_HANDLE_VALUE) {
        const DWORD err = GetLastError();
        if (err == ERROR_ACCESS_DENIED || err == ERROR_PIPE_BUSY) {
            // Another daemon already owns this endpoint: exit cleanly.
            return 0;
        }
        std::fprintf(stderr, "cruxc: daemon: CreateNamedPipeW failed (error %lu)\n",
                     static_cast<unsigned long>(err));
        return 1;
    }
    struct PipeGuard {
        HANDLE h;
        ~PipeGuard() {
            if (h != INVALID_HANDLE_VALUE) {
                CloseHandle(h);
            }
        }
    } pipe_guard{pipe};

    HANDLE connect_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE stop_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!connect_ev || !stop_ev) {
        if (connect_ev) {
            CloseHandle(connect_ev);
        }
        if (stop_ev) {
            CloseHandle(stop_ev);
        }
        return 1;
    }
    g_stop_event.store(stop_ev, std::memory_order_release);
    SetConsoleCtrlHandler(daemon_ctrl_handler, TRUE);
    std::signal(SIGINT, daemon_signal_handler);
    std::signal(SIGTERM, daemon_signal_handler);
    struct WinCleanup {
        HANDLE c, s;
        ~WinCleanup() {
            SetConsoleCtrlHandler(daemon_ctrl_handler, FALSE);
            std::signal(SIGINT, SIG_DFL);
            std::signal(SIGTERM, SIG_DFL);
            g_stop_event.store(nullptr, std::memory_order_release);
            CloseHandle(c);
            CloseHandle(s);
        }
    } win_cleanup{connect_ev, stop_ev};
    // Spawn worker AFTER WinCleanup so exception unwind always joins compile_thread before
    // closing stop_ev/connect_ev or the listening pipe handle.
    std::thread compile_thread(run_compile_worker);
    WorkerGuard worker_guard{stop_and_join_worker, compile_thread};

    bool should_exit = false;
    while (!should_exit && !g_stop_requested.load(std::memory_order_acquire)) {
        ResetEvent(connect_ev);
        OVERLAPPED ov{};
        ov.hEvent = connect_ev;
        bool connected = false;
        if (ConnectNamedPipe(pipe, &ov)) {
            connected = true;
        } else {
            const DWORD err = GetLastError();
            if (err == ERROR_PIPE_CONNECTED) {
                connected = true;
            } else if (err == ERROR_IO_PENDING) {
                HANDLE waits[2] = {connect_ev, stop_ev};
                for (;;) {
                    const DWORD rc = WaitForMultipleObjects(2, waits, FALSE, 250);
                    if (rc == WAIT_OBJECT_0) {
                        DWORD dummy = 0;
                        connected = GetOverlappedResult(pipe, &ov, &dummy, FALSE) != 0;
                        break;
                    }
                    if (rc == WAIT_OBJECT_0 + 1 ||
                        g_stop_requested.load(std::memory_order_acquire)) {
                        CancelIoEx(pipe, &ov);
                        DWORD canceled_n = 0;
                        (void)GetOverlappedResult(pipe, &ov, &canceled_n, TRUE);
                        should_exit = true;
                        break;
                    }
                    if (rc == WAIT_TIMEOUT) {
                        if (inflight_compiles.load(std::memory_order_acquire) == 0) {
                            const int64_t now_ms = elapsed_since_start_ms();
                            const int64_t last_ms =
                                last_activity_ms.load(std::memory_order_acquire);
                            if (now_ms >= last_ms &&
                                static_cast<uint64_t>((now_ms - last_ms) / 1000) >=
                                    options.idle_timeout_secs) {
                                CancelIoEx(pipe, &ov);
                                DWORD canceled_n = 0;
                                (void)GetOverlappedResult(pipe, &ov, &canceled_n, TRUE);
                                should_exit = true;
                                break;
                            }
                        }
                        continue;
                    }
                    CancelIoEx(pipe, &ov);
                    DWORD canceled_n = 0;
                    (void)GetOverlappedResult(pipe, &ov, &canceled_n, TRUE);
                    should_exit = true;
                    break;
                }
            } else {
                break;
            }
        }

        if (!connected || should_exit) {
            break;
        }

        // Reject any client with a mismatched user SID, integrity level RID, or UAC elevation.
        if (!verify_windows_pipe_client_identity(pipe)) {
            DisconnectNamedPipe(pipe);
            continue;
        }

        DaemonFrame req_frame;
        if (read_frame_from_pipe_overlapped(pipe, req_frame, 5000)) {
            if (req_frame.type == DaemonMsgType::StatusReq) {
                if (req_frame.payload.empty()) {
                    if (const auto body = encode_status_resp(make_status())) {
                        if (const auto resp_bytes =
                                encode_daemon_frame(DaemonMsgType::StatusResp, *body)) {
                            if (pipe_write_exact_overlapped(pipe, resp_bytes->data(),
                                                            resp_bytes->size(), 5000)) {
                                pipe_wait_client_close_bounded(pipe, 500);
                            }
                        }
                    }
                }
                DisconnectNamedPipe(pipe);
                last_activity_ms.store(elapsed_since_start_ms(), std::memory_order_release);
                continue;
            }
            if (req_frame.type == DaemonMsgType::StopReq) {
                if (req_frame.payload.empty()) {
                    should_exit = true;
                    if (const auto body = encode_stop_resp(true)) {
                        if (const auto resp_bytes =
                                encode_daemon_frame(DaemonMsgType::StopResp, *body)) {
                            if (pipe_write_exact_overlapped(pipe, resp_bytes->data(),
                                                            resp_bytes->size(), 5000)) {
                                pipe_wait_client_close_bounded(pipe, 500);
                            }
                        }
                    }
                }
                DisconnectNamedPipe(pipe);
                continue;
            }
            if (req_frame.type == DaemonMsgType::CompileReq) {
                DaemonCompileReq creq;
                bool queued = false;
                if (decode_compile_req(req_frame.payload, creq) &&
                    creq.build_id == options.build_id) {
                    bool under_cap = false;
                    {
                        const std::lock_guard<std::mutex> lock(queue_mu);
                        under_cap = compile_queue.size() < kMaxQueuedCompiles;
                    }
                    if (under_cap) {
                        HANDLE next_pipe = create_pipe_instance(false);
                        if (next_pipe != INVALID_HANDLE_VALUE) {
                            struct NextPipeGuard {
                                HANDLE h;
                                ~NextPipeGuard() {
                                    if (h != INVALID_HANDLE_VALUE) {
                                        CloseHandle(h);
                                    }
                                }
                            } next_pipe_guard{next_pipe};
                            {
                                const std::lock_guard<std::mutex> lock(queue_mu);
                                compile_queue.push_back(PendingCompile{pipe, std::move(creq)});
                                last_activity_ms.store(elapsed_since_start_ms(),
                                                       std::memory_order_release);
                                inflight_compiles.fetch_add(1, std::memory_order_acq_rel);
                            }
                            queue_cv.notify_one();
                            pipe = next_pipe_guard.h;
                            next_pipe_guard.h = INVALID_HANDLE_VALUE;
                            pipe_guard.h = pipe;
                            queued = true;
                        }
                    }
                }
                if (!queued) {
                    DisconnectNamedPipe(pipe);
                }
                continue;
            }
        }
        DisconnectNamedPipe(pipe);
    }
    // Close the listening pipe handle before joining compile_thread so the endpoint disappears
    // promptly on StopReq.
    if (pipe_guard.h != INVALID_HANDLE_VALUE) {
        CloseHandle(pipe_guard.h);
        pipe_guard.h = INVALID_HANDLE_VALUE;
    }
    stop_and_join_worker(compile_thread);
    if (on_evict) {
        on_evict();
    }
    return 0;
#else
    const fs::path sock_path(endpoint_addr);
    if (!ensure_secure_socket_dir(sock_path.parent_path())) {
        std::fprintf(stderr, "cruxc: daemon: cannot secure socket directory %s\n",
                     sock_path.parent_path().c_str());
        return 1;
    }
    struct sockaddr_un addr{};
    if (endpoint_addr.size() >= sizeof(addr.sun_path)) {
        std::fprintf(stderr, "cruxc: daemon: socket path exceeds sun_path limit\n");
        return 1;
    }

    // Exclusive lockfile guarantees single daemon instance per endpoint and safe stale unlink.
    const fs::path lock_path = sock_path.string() + ".lock";
    const int lock_fd = ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (lock_fd < 0) {
        return 1;
    }
    struct LockGuard {
        int fd;
        ~LockGuard() {
            if (fd >= 0) {
                ::close(fd);
            }
        }
    } lock_guard{lock_fd};
    if (::flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
        // Another daemon already holds this endpoint: exit cleanly.
        return 0;
    }

    {
        struct stat existing{};
        if (::lstat(endpoint_addr.c_str(), &existing) == 0) {
            if (!S_ISSOCK(existing.st_mode)) {
                return 1;
            }
            if (::unlink(endpoint_addr.c_str()) != 0) {
                return 1;
            }
        } else if (errno != ENOENT) {
            return 1;
        }
    }
    const int listen_fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listen_fd < 0) {
        return 1;
    }
    struct ListenGuard {
        int fd;
        std::string path;
        ~ListenGuard() {
            if (fd >= 0) {
                ::close(fd);
            }
            if (!path.empty()) {
                ::unlink(path.c_str());
            }
        }
    } listen_guard{listen_fd, endpoint_addr};

    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, endpoint_addr.data(), endpoint_addr.size() + 1);
    const mode_t old_umask = ::umask(0077);
    const int bind_rc = ::bind(listen_fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
    ::umask(old_umask);
    if (bind_rc != 0) {
        return 1;
    }
    if (::chmod(endpoint_addr.c_str(), 0600) != 0 || ::listen(listen_fd, 16) != 0) {
        return 1;
    }

    std::signal(SIGPIPE, SIG_IGN);
    struct sigaction sa{};
    sa.sa_handler = daemon_signal_handler;
    sigemptyset(&sa.sa_mask);
    ::sigaction(SIGINT, &sa, nullptr);
    ::sigaction(SIGTERM, &sa, nullptr);
    // Spawn worker AFTER LockGuard and ListenGuard so exception unwind always joins
    // compile_thread before unlinking the socket or unlocking the lockfile.
    std::thread compile_thread(run_compile_worker);
    WorkerGuard worker_guard{stop_and_join_worker, compile_thread};

    bool should_exit = false;
    while (!should_exit && !g_stop_requested.load(std::memory_order_acquire)) {
        struct pollfd pfd{};
        pfd.fd = listen_fd;
        pfd.events = POLLIN;
        const int prc = ::poll(&pfd, 1, 250);
        if (prc < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (prc == 0) {
            if (inflight_compiles.load(std::memory_order_acquire) == 0) {
                const int64_t now_ms = elapsed_since_start_ms();
                const int64_t last_ms = last_activity_ms.load(std::memory_order_acquire);
                if (now_ms >= last_ms &&
                    static_cast<uint64_t>((now_ms - last_ms) / 1000) >= options.idle_timeout_secs) {
                    break;
                }
            }
            continue;
        }
        int client_fd = -1;
#ifdef __linux__
        client_fd = ::accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
#else
        client_fd = ::accept(listen_fd, nullptr, nullptr);
        if (client_fd >= 0) {
            (void)::fcntl(client_fd, F_SETFD, FD_CLOEXEC);
        }
#endif
        if (client_fd < 0) {
            if (errno == EINTR || errno == EAGAIN) {
                continue;
            }
            break;
        }
        struct ClientGuard {
            int fd;
            ~ClientGuard() {
                if (fd >= 0) {
                    ::close(fd);
                }
            }
        } client_guard{client_fd};

        // Strictly verify peer UID matches current user before reading a single byte.
        if (!verify_peer_uid(client_fd)) {
            continue;
        }
#ifdef SO_NOSIGPIPE
        {
            const int one = 1;
            (void)::setsockopt(client_fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
        }
#endif
        DaemonFrame req_frame;
        if (read_frame_from_fd(client_fd, req_frame, 5000)) {
            if (req_frame.type == DaemonMsgType::StatusReq) {
                if (req_frame.payload.empty()) {
                    if (const auto body = encode_status_resp(make_status())) {
                        if (const auto resp_bytes =
                                encode_daemon_frame(DaemonMsgType::StatusResp, *body)) {
                            (void)fd_write_exact(client_fd, resp_bytes->data(), resp_bytes->size(),
                                                 5000);
                        }
                    }
                }
                last_activity_ms.store(elapsed_since_start_ms(), std::memory_order_release);
                continue;
            }
            if (req_frame.type == DaemonMsgType::StopReq) {
                if (req_frame.payload.empty()) {
                    should_exit = true;
                    if (const auto body = encode_stop_resp(true)) {
                        if (const auto resp_bytes =
                                encode_daemon_frame(DaemonMsgType::StopResp, *body)) {
                            (void)fd_write_exact(client_fd, resp_bytes->data(), resp_bytes->size(),
                                                 5000);
                        }
                    }
                }
                continue;
            }
            if (req_frame.type == DaemonMsgType::CompileReq) {
                DaemonCompileReq creq;
                if (decode_compile_req(req_frame.payload, creq) &&
                    creq.build_id == options.build_id) {
                    bool queued = false;
                    {
                        const std::lock_guard<std::mutex> lock(queue_mu);
                        if (compile_queue.size() < kMaxQueuedCompiles) {
                            compile_queue.push_back(PendingCompile{client_fd, std::move(creq)});
                            last_activity_ms.store(elapsed_since_start_ms(),
                                                   std::memory_order_release);
                            inflight_compiles.fetch_add(1, std::memory_order_acq_rel);
                            client_guard.fd = -1; // transferred to compile_thread
                            queued = true;
                        }
                    }
                    if (queued) {
                        queue_cv.notify_one();
                    }
                }
                continue;
            }
        }
    }
    // Unlink and close listening socket before joining compile_thread so status sees stopped
    // immediately.
    if (listen_guard.fd >= 0) {
        ::close(listen_guard.fd);
        listen_guard.fd = -1;
    }
    if (!listen_guard.path.empty()) {
        ::unlink(listen_guard.path.c_str());
        listen_guard.path.clear();
    }
    stop_and_join_worker(compile_thread);
    if (on_evict) {
        on_evict();
    }
    return 0;
#endif
}

void daemon_close_inherited_fds() noexcept {
#ifndef _WIN32
    const long max_fd = ::sysconf(_SC_OPEN_MAX);
    const int limit = max_fd > 3 ? static_cast<int>(std::min<long>(max_fd, 4096L)) : 256;
    for (int fd = 3; fd < limit; ++fd) {
        ::close(fd);
    }
#endif
}

} // namespace crux
