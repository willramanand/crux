#pragma once

// Phase 4A: Resident Compiler Daemon (`cruxc --daemon-serve` + transparent client path).
//
// Transport & Security (strictly local, current-user only):
//   - Windows: Named Pipe `\\.\pipe\clynx-daemon-<endpoint_key>` created with
//     `PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS` and an
//     explicit owner-only DACL granting access strictly to the current user's SID (NEVER NULL).
//   - POSIX: Unix Domain Socket at `$XDG_RUNTIME_DIR/clynx/daemon-<endpoint_key>.sock` (or
//     `$HOME/.cache/clynx/daemon-<endpoint_key>.sock`), parent dir `0700`, socket `0600`, peer UID
//     verified via `SO_PEERCRED` / `getpeereid` before reading requests.
//   - Never placed in `%TEMP%` / `$TMPDIR`.
//   - Endpoint key hashes `(build_id, canonical compiler exe path, user SID/UID, optional
//     CLYNX_DAEMON_ID / CLYNX_DAEMON_SOCKET)`, so rebuilding `cruxc` automatically isolates a new
//     binary from any stale daemon.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace crux {

inline constexpr char daemon_magic[8] = {'C', 'L', 'X', 'D', '0', '1', '\0', '\0'};
inline constexpr uint32_t daemon_protocol_version = 1;
inline constexpr uint32_t daemon_header_bytes = 20;
inline constexpr uint32_t daemon_max_frame_bytes = 4U * 1024U * 1024U; // 4 MiB
inline constexpr uint32_t daemon_max_argv_count = 4096;
inline constexpr uint32_t daemon_max_env_count = 4096;
inline constexpr uint64_t daemon_default_idle_secs = 300;
inline constexpr uint64_t daemon_pool_worker_idle_secs = 120;
inline constexpr uint64_t daemon_default_max_rss_mib = 1024;
inline constexpr uint32_t daemon_max_pool_workers = 4; // slot 0 = primary, slots 1..3 = pool-1..3
inline constexpr uint32_t daemon_connect_timeout_ms = 150;
inline constexpr uint32_t daemon_compile_connect_timeout_ms = 500;
inline constexpr uint32_t daemon_spawn_wait_ms = 2000;

enum class DaemonMsgType : uint32_t {
    StatusReq = 1,
    StatusResp = 2,
    StopReq = 3,
    StopResp = 4,
    CompileReq = 5,
    CompileResp = 6,
};

struct DaemonFrame {
    uint32_t version = daemon_protocol_version;
    DaemonMsgType type = DaemonMsgType::StatusReq;
    std::string payload;
};

struct DaemonStatus {
    uint64_t pid = 0;
    uint64_t uptime_secs = 0;
    uint64_t requests_served = 0;
    uint64_t rss_mib = 0;
    uint64_t cache_entries = 0;
    std::string build_id;
    std::string endpoint;
};

struct DaemonWorkerStatus {
    uint32_t slot = 0;
    DaemonStatus status;
};

struct DaemonCompileReq {
    std::string cwd;
    std::vector<std::string> argv;
    std::vector<std::pair<std::string, std::string>> env;
    bool stdin_tty = false;
    bool stdout_tty = false;
    bool stderr_tty = false;
};

struct DaemonCompileResp {
    int32_t exit_code = 1;
    std::string stdout_bytes;
    std::string stderr_bytes;
    bool daemon_hit = false;
    uint64_t rss_mib = 0;
    uint64_t requests_served = 0;
    uint64_t cache_entries = 0;
};

// Pure wire protocol encoding/decoding (strictly bounded; every count validated against remaining
// bytes before `.reserve(...)`).
std::optional<std::string> encode_daemon_frame(DaemonMsgType type, std::string_view payload);
bool decode_daemon_frame(std::string_view bytes, DaemonFrame& out);

std::optional<std::string> encode_status_resp(const DaemonStatus& status);
bool decode_status_resp(std::string_view payload, DaemonStatus& out);

std::optional<std::string> encode_stop_resp(bool ok);
bool decode_stop_resp(std::string_view payload, bool& ok_out);

std::optional<std::string> encode_compile_req(const DaemonCompileReq& req);
bool decode_compile_req(std::string_view payload, DaemonCompileReq& out);

std::optional<std::string> encode_compile_resp(const DaemonCompileResp& resp);
bool decode_compile_resp(std::string_view payload, DaemonCompileResp& out);

// Endpoint identity & address helpers (`pool_slot == 0` is the primary default daemon;
// `pool_slot == 1..daemon_max_pool_workers-1` are keyed pool workers `pool-1..pool-3`).
std::string daemon_endpoint_key_for_identity(std::string_view build_id,
                                             const std::filesystem::path& compiler_exe,
                                             std::string_view user_identity,
                                             uint32_t integrity_rid, bool elevated,
                                             uint32_t pool_slot = 0);
std::string daemon_endpoint_key(std::string_view build_id,
                                const std::filesystem::path& compiler_exe,
                                uint32_t pool_slot = 0);
std::string daemon_endpoint_address(std::string_view build_id,
                                    const std::filesystem::path& compiler_exe,
                                    uint32_t pool_slot = 0);

// Policy & environment helpers.
// Returns `true` for 1/on/auto/true, `false` for 0/off/false, `nullopt` if unset/unrecognized.
std::optional<bool> daemon_env_enabled();
uint64_t resolve_daemon_idle_secs(std::optional<uint64_t> flag_override = std::nullopt);
uint64_t resolve_daemon_max_rss_mib(std::optional<uint64_t> flag_override = std::nullopt);
uint32_t resolve_daemon_max_workers();

// Returns true when this invocation must bypass the daemon and execute directly in-process.
bool daemon_should_bypass(int argc, const char* const* argv);
bool daemon_should_bypass(const std::vector<std::string>& argv);

// Builds a `DaemonCompileReq` for the current client process, stripping `--daemon`.
DaemonCompileReq build_daemon_compile_req(int argc, const char* const* argv);
// Builds a `DaemonCompileReq` from an explicit argv vector plus environment overrides (e.g. from
// `crux` calling the daemon directly without spawning `cruxc`).
DaemonCompileReq
build_daemon_compile_req(const std::vector<std::string>& argv,
                         const std::vector<std::pair<std::string, std::string>>& env_overrides,
                         bool capture_stdio);

// Returns true if an environment variable name is forwarded/managed across daemon requests.
bool is_daemon_forwarded_env_key(std::string_view key);

// Closes inherited file descriptors >= 3 in a freshly forked POSIX grandchild before execv.
void daemon_close_inherited_fds() noexcept;

// Captures the current process's forwarded environment variables.
std::vector<std::pair<std::string, std::string>> collect_daemon_client_env();

// Returns current process resident set size in MiB (best-effort, 0 if unavailable).
uint64_t daemon_current_rss_mib();

// Global flag indicating we are inside `cruxc --daemon-serve` (disables `std::_Exit`, routes
// linker output capture cleanly through `std::cerr`).
bool daemon_is_server_process() noexcept;
void daemon_set_server_process(bool value) noexcept;

// Client operations (timeout-bounded; return false/nullopt on connect/IPC failure so callers can
// fall back cleanly to direct execution).
std::optional<DaemonStatus> daemon_query_status(std::string_view build_id,
                                                const std::filesystem::path& compiler_exe,
                                                uint32_t pool_slot = 0);
std::vector<DaemonWorkerStatus> daemon_query_all_status(std::string_view build_id,
                                                        const std::filesystem::path& compiler_exe);
bool daemon_request_stop(std::string_view build_id, const std::filesystem::path& compiler_exe,
                         uint32_t pool_slot = 0);
uint32_t daemon_request_stop_all(std::string_view build_id,
                                 const std::filesystem::path& compiler_exe);
bool daemon_spawn_server_process(const std::filesystem::path& compiler_exe,
                                 std::optional<uint64_t> idle_secs = std::nullopt,
                                 std::optional<uint64_t> max_rss_mib = std::nullopt,
                                 uint32_t pool_slot = 0);
bool daemon_start_detached(const std::filesystem::path& compiler_exe, std::string_view build_id,
                           std::optional<uint64_t> idle_secs = std::nullopt,
                           std::optional<uint64_t> max_rss_mib = std::nullopt,
                           uint32_t pool_slot = 0);
bool daemon_try_compile(std::string_view build_id, const std::filesystem::path& compiler_exe,
                        const DaemonCompileReq& req, DaemonCompileResp& resp, bool auto_spawn,
                        uint32_t pool_slot = 0);

// Formats status reports consistently across `crux daemon status` and `cruxc --daemon-status`.
std::string format_daemon_status_json(const std::vector<DaemonWorkerStatus>& workers,
                                      std::string_view build_id,
                                      std::string_view primary_endpoint);
std::string format_daemon_status_human(const std::vector<DaemonWorkerStatus>& workers);

// Server entry point (`cruxc --daemon-serve`).
struct DaemonServeOptions {
    uint64_t idle_timeout_secs = daemon_default_idle_secs;
    uint64_t max_rss_mib = daemon_default_max_rss_mib;
    uint32_t pool_slot = 0;
    std::string build_id;
    std::filesystem::path compiler_exe;
};

using DaemonCompileHandler = std::function<DaemonCompileResp(const DaemonCompileReq&)>;
using DaemonEvictCallback = std::function<void()>;
using DaemonCacheCountCallback = std::function<uint64_t()>;

int daemon_serve(const DaemonServeOptions& options, const DaemonCompileHandler& handler,
                 const DaemonEvictCallback& on_evict,
                 const DaemonCacheCountCallback& cache_count);

} // namespace crux
