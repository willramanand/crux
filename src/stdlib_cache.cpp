#include "stdlib_cache.hpp"

#include "codegen/cgu.hpp"
#include "crux.hpp"
#include "daemon_cache.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <process.h>
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace crux {
namespace fs = std::filesystem;

namespace {
constexpr std::string_view obj_meta_header = "crux-std-obj-1\n";
constexpr std::string_view obj_meta_mac_domain = "crux-std-obj-mac-1\n";
constexpr std::string_view callees_header = "crux-std-callees-1\n";
constexpr std::string_view callees_mac_domain = "crux-std-callees-mac-1\n";
constexpr size_t hex_size = 2 * hash_size;

std::string unique_temp_suffix() {
    static std::atomic<uint64_t> counter{0};
#ifdef _WIN32
    const auto pid = static_cast<unsigned long long>(_getpid());
#else
    const auto pid = static_cast<unsigned long long>(::getpid());
#endif
    return std::to_string(pid) + "-" + std::to_string(++counter);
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

std::optional<fs::path> env_path(const char* name) {
#ifdef _WIN32
    const std::wstring wide(name, name + std::strlen(name));
    wchar_t* value = nullptr;
    size_t size = 0;
    if (_wdupenv_s(&value, &size, wide.c_str()) != 0) {
        return std::nullopt;
    }
    std::unique_ptr<wchar_t, decltype(&std::free)> storage(value, &std::free);
    return value && *value ? std::optional<fs::path>(fs::path(value)) : std::nullopt;
#else
    const auto value = environment_value(name);
    return value && !value->empty() ? std::optional<fs::path>(fs::path(*value)) : std::nullopt;
#endif
}

std::optional<Digest> parse_hex64(std::string_view text) {
    if (text.size() != hex_size) {
        return std::nullopt;
    }
    Digest out{};
    for (size_t i = 0; i < hash_size; ++i) {
        unsigned val = 0;
        for (size_t j = 0; j < 2; ++j) {
            const char c = text[2 * i + j];
            unsigned nib = 0;
            if (c >= '0' && c <= '9') {
                nib = static_cast<unsigned>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                nib = static_cast<unsigned>(c - 'a' + 10);
            } else {
                return std::nullopt;
            }
            val = (val << 4U) | nib;
        }
        out[i] = static_cast<unsigned char>(val);
    }
    return out;
}

std::optional<uint64_t> parse_u64(std::string_view text, uint64_t limit) {
    if (text.empty() || text.size() > 20 || (text.size() > 1 && text[0] == '0')) {
        return std::nullopt;
    }
    uint64_t value = 0;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || ptr != text.data() + text.size() || value > limit) {
        return std::nullopt;
    }
    return value;
}

std::optional<std::string_view> next_line(std::string_view& rest) {
    const auto nl = rest.find('\n');
    if (nl == std::string_view::npos) {
        return std::nullopt;
    }
    const auto line = rest.substr(0, nl);
    rest.remove_prefix(nl + 1);
    return line;
}

std::string digest_bytes(const Digest& d) {
    return {reinterpret_cast<const char*>(d.data()), d.size()};
}

Digest obj_meta_mac(const Digest& secret, std::string_view body) {
    Hasher h(secret);
    h.update(obj_meta_mac_domain).update(body);
    return h.digest();
}

Digest callees_mac(const Digest& secret, std::string_view body) {
    Hasher h(secret);
    h.update(callees_mac_domain).update(body);
    return h.digest();
}

// Streams a regular file (without following links) up to `limit` bytes, computing unkeyed BLAKE3,
// optionally a keyed `product_digest`, and optionally writing the exact streamed bytes to `copy_to`
// (an exclusively created staged file) in a single pass — eliminating any verify-then-copy TOCTOU.
// Returns nullopt if non-regular, unreadable, larger than `limit`, or write fails.
struct DualHash {
    uint64_t size = 0;
    Digest raw{};
    Digest product{};
};

std::optional<DualHash> stream_regular_file(const fs::path& file, uint64_t limit,
                                            const Digest* product_secret,
                                            const fs::path* copy_to = nullptr,
                                            uint64_t* bytes_streamed = nullptr) {
    Hasher raw;
    std::optional<Hasher> prod;
    if (product_secret) {
        prod.emplace(*product_secret);
        prod->update("crux-file-1\n");
    }
#ifdef _WIN32
    const HANDLE handle = CreateFileW(
        file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return std::nullopt;
    }
    struct Closer {
        HANDLE h;
        ~Closer() {
            if (h != INVALID_HANDLE_VALUE) {
                CloseHandle(h);
            }
        }
    } closer{handle};
    FILE_ATTRIBUTE_TAG_INFO tag{};
    if (!GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &tag, sizeof tag) ||
        (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
        ((tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 &&
         IsReparseTagNameSurrogate(tag.ReparseTag))) {
        return std::nullopt;
    }
    HANDLE out_handle = INVALID_HANDLE_VALUE;
    Closer out_closer{INVALID_HANDLE_VALUE};
    if (copy_to) {
        out_handle = CreateFileW(copy_to->c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                 FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (out_handle == INVALID_HANDLE_VALUE) {
            return std::nullopt;
        }
        out_closer.h = out_handle;
    }
    constexpr DWORD block = DWORD{1} << 20;
    thread_local const std::unique_ptr<char[]> buffer(new char[block]);
    uint64_t total = 0;
    while (total < limit) {
        const auto want = static_cast<DWORD>(std::min<uint64_t>(block, limit - total));
        DWORD got = 0;
        if (!ReadFile(handle, buffer.get(), want, &got, nullptr)) {
            return std::nullopt;
        }
        if (got == 0) {
            break;
        }
        total += got;
        if (bytes_streamed) {
            *bytes_streamed += got;
        }
        raw.update(buffer.get(), got);
        if (prod) {
            prod->update(buffer.get(), got);
        }
        if (out_handle != INVALID_HANDLE_VALUE) {
            DWORD written_total = 0;
            while (written_total < got) {
                DWORD chunk = 0;
                if (!WriteFile(out_handle, buffer.get() + written_total, got - written_total,
                               &chunk, nullptr) ||
                    chunk == 0) {
                    return std::nullopt;
                }
                written_total += chunk;
            }
        }
    }
    if (total == limit) {
        char extra = 0;
        DWORD got = 0;
        if (!ReadFile(handle, &extra, 1, &got, nullptr) || got != 0) {
            return std::nullopt;
        }
    }
    if (out_handle != INVALID_HANDLE_VALUE) {
        const bool closed = CloseHandle(out_handle) != 0;
        out_closer.h = INVALID_HANDLE_VALUE;
        if (!closed) {
            return std::nullopt;
        }
    }
    DualHash out;
    out.size = total;
    out.raw = raw.digest();
    if (prod) {
        out.product = prod->digest();
    }
    return out;
#else
    int fd = -1;
    do {
        fd = ::open(file.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        return std::nullopt;
    }
    struct FdCloser {
        int fd;
        ~FdCloser() {
            if (fd >= 0) {
                ::close(fd);
            }
        }
    } in_closer{fd};
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        return std::nullopt;
    }
    int out_fd = -1;
    FdCloser out_closer{-1};
    if (copy_to) {
        do {
            out_fd = ::open(copy_to->c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                            0666);
        } while (out_fd < 0 && errno == EINTR);
        if (out_fd < 0) {
            return std::nullopt;
        }
        out_closer.fd = out_fd;
    }
    std::array<char, 65536> buffer{};
    uint64_t total = 0;
    while (total < limit) {
        const auto want = static_cast<size_t>(std::min<uint64_t>(buffer.size(), limit - total));
        ssize_t got = -1;
        do {
            got = ::read(fd, buffer.data(), want);
        } while (got < 0 && errno == EINTR);
        if (got < 0) {
            return std::nullopt;
        }
        if (got == 0) {
            break;
        }
        total += static_cast<uint64_t>(got);
        if (bytes_streamed) {
            *bytes_streamed += static_cast<uint64_t>(got);
        }
        raw.update(buffer.data(), static_cast<size_t>(got));
        if (prod) {
            prod->update(buffer.data(), static_cast<size_t>(got));
        }
        if (out_fd >= 0) {
            size_t written_total = 0;
            while (written_total < static_cast<size_t>(got)) {
                const ssize_t chunk = ::write(out_fd, buffer.data() + written_total,
                                              static_cast<size_t>(got) - written_total);
                if (chunk < 0 && errno == EINTR) {
                    continue;
                }
                if (chunk <= 0) {
                    return std::nullopt;
                }
                written_total += static_cast<size_t>(chunk);
            }
        }
    }
    if (total == limit) {
        char extra = 0;
        ssize_t got = -1;
        do {
            got = ::read(fd, &extra, 1);
        } while (got < 0 && errno == EINTR);
        if (got != 0) {
            return std::nullopt;
        }
    }
    if (out_fd >= 0) {
        const bool closed = ::close(out_fd) == 0;
        out_closer.fd = -1;
        if (!closed) {
            return std::nullopt;
        }
    }
    DualHash out;
    out.size = total;
    out.raw = raw.digest();
    if (prod) {
        out.product = prod->digest();
    }
    return out;
#endif
}

std::optional<DualHash> hash_regular_file(const fs::path& file, uint64_t limit,
                                          const Digest* product_secret) {
    return stream_regular_file(file, limit, product_secret, nullptr);
}

bool atomic_publish_best_effort(const fs::path& staged, const fs::path& destination) {
    std::error_code ec;
    for (int attempt = 0;; ++attempt) {
        fs::rename(staged, destination, ec);
        if (!ec) {
            return true;
        }
        if (attempt == 5) {
            break;
        }
#ifdef _WIN32
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
#else
        break;
#endif
    }
    // Fall back to publish_file (handles overwrite on Windows via ReplaceFile/MoveFileEx).
    try {
        publish_file(staged, destination);
        return true;
    } catch (const std::exception&) {
        std::error_code ignored;
        fs::remove(staged, ignored);
        return false;
    }
}

bool write_and_publish_best_effort(const fs::path& destination, const std::string& content) {
    std::error_code ec;
    fs::create_directories(destination.parent_path(), ec);
    if (ec) {
        return false;
    }
    const fs::path staged = destination.parent_path() / ("." + destination.filename().string() +
                                                         ".tmp-" + unique_temp_suffix());
    try {
        stage_file(staged, content, destination);
    } catch (const std::exception&) {
        std::error_code ignored;
        fs::remove(staged, ignored);
        return false;
    }
    return atomic_publish_best_effort(staged, destination);
}

std::string format_reach_map(const Digest& secret, const SummaryReachMap& map) {
    std::vector<std::string> unit_keys;
    unit_keys.reserve(map.units.size());
    for (const auto& [k, _] : map.units) {
        if (k.size() == hash_size) {
            unit_keys.push_back(k);
        }
    }
    std::sort(unit_keys.begin(), unit_keys.end());
    std::string body;
    for (const auto& k : unit_keys) {
        Digest pred{};
        std::memcpy(pred.data(), k.data(), hash_size);
        const auto& fn_map = map.units.at(k);
        std::vector<const SummaryFunctionReach*> entries;
        entries.reserve(fn_map.size());
        for (const auto& [_, fn_reach] : fn_map) {
            entries.push_back(&fn_reach);
        }
        std::sort(entries.begin(), entries.end(),
                  [](const SummaryFunctionReach* a, const SummaryFunctionReach* b) {
                      return a->link_name < b->link_name;
                  });
        body += "unit " + to_hex(pred) + ' ' + std::to_string(entries.size()) + '\n';
        for (const auto* e : entries) {
            body += "fn " + std::to_string(e->link_name.size()) + ':' + e->link_name + ' ' +
                    std::to_string(e->callees.size()) + ' ' +
                    std::to_string(e->nominal_types.size()) + '\n';
            for (const auto& c : e->callees) {
                body += "c " + std::to_string(c.size()) + ':' + c + '\n';
            }
            for (const auto& t : e->nominal_types) {
                body += "t " + std::to_string(t.size()) + ':' + t + '\n';
            }
        }
    }
    Hasher h(secret);
    h.update("crux-summary-reach-mac-1\n").update(body);
    return std::string("crux-summary-reach-1\nmac ") + to_hex(h.digest()) + '\n' + body;
}

// Symlink-safe best-effort mtime touch so actively used cache entries stay hot for LRU eviction.
void touch_mtime_best_effort(const fs::path& file) {
#ifdef _WIN32
    const HANDLE handle = CreateFileW(
        file.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return;
    }
    FILE_ATTRIBUTE_TAG_INFO tag{};
    if (GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &tag, sizeof tag) &&
        (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 &&
        ((tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 ||
         !IsReparseTagNameSurrogate(tag.ReparseTag))) {
        FILETIME ft{};
        GetSystemTimeAsFileTime(&ft);
        SetFileTime(handle, nullptr, nullptr, &ft);
    }
    CloseHandle(handle);
#else
    (void)::utimensat(AT_FDCWD, file.c_str(), nullptr, AT_SYMLINK_NOFOLLOW);
#endif
}

// Best-effort cross-process exclusive advisory lock file (non-blocking or short bounded retry).
class StdCacheLock {
  public:
    StdCacheLock(const fs::path& lock_file, unsigned retry_ms) {
        std::error_code ec;
        if (lock_file.has_parent_path()) {
            fs::create_directories(lock_file.parent_path(), ec);
            if (ec) {
                return;
            }
        }
#ifdef _WIN32
        handle_ =
            CreateFileW(lock_file.c_str(), GENERIC_READ | GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                        OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (handle_ == INVALID_HANDLE_VALUE) {
            return;
        }
        FILE_ATTRIBUTE_TAG_INFO tag{};
        if (!GetFileInformationByHandleEx(handle_, FileAttributeTagInfo, &tag, sizeof tag) ||
            (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
            ((tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 &&
             IsReparseTagNameSurrogate(tag.ReparseTag))) {
            CloseHandle(handle_);
            handle_ = INVALID_HANDLE_VALUE;
            return;
        }
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(retry_ms);
        for (;;) {
            OVERLAPPED ov{};
            if (LockFileEx(handle_, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0,
                           &ov)) {
                locked_ = true;
                return;
            }
            if (retry_ms == 0 || std::chrono::steady_clock::now() >= deadline) {
                CloseHandle(handle_);
                handle_ = INVALID_HANDLE_VALUE;
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
#else
        fd_ = ::open(lock_file.c_str(), O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd_ < 0) {
            return;
        }
        struct stat st{};
        if (::fstat(fd_, &st) != 0 || !S_ISREG(st.st_mode)) {
            ::close(fd_);
            fd_ = -1;
            return;
        }
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(retry_ms);
        for (;;) {
            if (::flock(fd_, LOCK_EX | LOCK_NB) == 0) {
                locked_ = true;
                return;
            }
            if (retry_ms == 0 || std::chrono::steady_clock::now() >= deadline) {
                ::close(fd_);
                fd_ = -1;
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
#endif
    }
    StdCacheLock(const StdCacheLock&) = delete;
    StdCacheLock& operator=(const StdCacheLock&) = delete;
    ~StdCacheLock() {
#ifdef _WIN32
        if (handle_ != INVALID_HANDLE_VALUE) {
            if (locked_) {
                OVERLAPPED ov{};
                UnlockFileEx(handle_, 0, 1, 0, &ov);
            }
            CloseHandle(handle_);
        }
#else
        if (fd_ >= 0) {
            if (locked_) {
                (void)::flock(fd_, LOCK_UN);
            }
            ::close(fd_);
        }
#endif
    }
    [[nodiscard]] bool locked() const {
        return locked_;
    }

  private:
#ifdef _WIN32
    HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
    int fd_ = -1;
#endif
    bool locked_ = false;
};
} // namespace

uint64_t resolve_stdlib_cache_max_bytes() {
    if (const auto raw = clynx_env("STD_CACHE_MAX_MIB"); raw && !raw->empty()) {
        if (*raw == "0") {
            return 0;
        }
        if (const auto mib = parse_u64(*raw, uint64_t{1} << 20); mib && *mib > 0) {
            return *mib << 20U;
        }
    }
    return std_cache_default_max_bytes;
}

std::optional<fs::path> resolve_stdlib_cache_dir(bool no_incremental, bool verify_incremental) {
    if (no_incremental || verify_incremental ||
        environment_value("CRUX_INTERNAL_VERIFY_INCREMENTAL") == std::optional<std::string>("1")) {
        return std::nullopt;
    }
    if (const auto raw = clynx_env("STD_CACHE"); raw && !raw->empty()) {
        if (ascii_iequals(*raw, "off") || *raw == "0" || ascii_iequals(*raw, "false")) {
            return std::nullopt;
        }
        // Prefer wide path on Windows for non-ASCII paths.
        std::optional<fs::path> configured = env_path("CLYNX_STD_CACHE");
        if (!configured) {
            configured = env_path("CRUX_STD_CACHE");
        }
        const fs::path chosen = configured ? *configured : fs::path(*raw);
        std::error_code ec;
        const auto abs = fs::absolute(chosen, ec);
        if (ec || abs.empty()) {
            return std::nullopt;
        }
        return abs.lexically_normal();
    }
#ifdef _WIN32
    if (const auto local = env_path("LOCALAPPDATA"); local && local->is_absolute()) {
        return (*local / "clynx" / "std-cache").lexically_normal();
    }
    return std::nullopt;
#else
    if (const auto xdg = env_path("XDG_CACHE_HOME"); xdg && xdg->is_absolute()) {
        return (*xdg / "clynx" / "std-cache").lexically_normal();
    }
    if (const auto home = env_path("HOME"); home && home->is_absolute()) {
        return (*home / ".cache" / "clynx" / "std-cache").lexically_normal();
    }
    return std::nullopt;
#endif
}

bool is_std_cache_eligible(const Program& program, const Partition& cgus, size_t index) {
    if (index >= cgus.cgus.size()) {
        return false;
    }
    const auto& cgu = cgus.cgus[index];
    if (cgu.whole_program || cgu.entry || cgu.unit == 0 || cgu.unit >= program.units.size()) {
        return false;
    }
    if (cgu.instances && !cgu.std_instances) {
        return false;
    }
    if (!program.units[cgu.unit]->shipped_std) {
        return false;
    }
    for (const size_t provider : cgu.providers) {
        if (provider == 0 || provider >= program.units.size() ||
            !program.units[provider]->shipped_std) {
            return false;
        }
    }
    if (cgu.std_instances) {
        for (const auto& [u, _] : cgu.generic_providers) {
            if (u == 0 || u >= program.units.size() || !program.units[u]->shipped_std) {
                return false;
            }
        }
        for (const auto& fn : cgu.fns) {
            if (fn.unit == 0 || fn.unit >= program.units.size() ||
                !program.units[fn.unit]->shipped_std) {
                return false;
            }
        }
    }
    return true;
}

std::string format_std_object_meta(const Digest& secret, const StdObjectMeta& meta) {
    const std::string body =
        "size " + std::to_string(meta.size) + "\nblake3 " + to_hex(meta.blake3) + '\n';
    return std::string(obj_meta_header) + "mac " + to_hex(obj_meta_mac(secret, body)) + '\n' + body;
}

std::optional<StdObjectMeta> parse_std_object_meta(const Digest& secret, std::string_view bytes) {
    if (bytes.size() > std_cache_max_meta_bytes || !bytes.starts_with(obj_meta_header)) {
        return std::nullopt;
    }
    bytes.remove_prefix(obj_meta_header.size());
    constexpr std::string_view mac_tag = "mac ";
    if (bytes.size() < mac_tag.size() + hex_size + 1 || !bytes.starts_with(mac_tag) ||
        bytes[mac_tag.size() + hex_size] != '\n') {
        return std::nullopt;
    }
    const auto recorded_mac = parse_hex64(bytes.substr(mac_tag.size(), hex_size));
    if (!recorded_mac) {
        return std::nullopt;
    }
    bytes.remove_prefix(mac_tag.size() + hex_size + 1);
    if (!digest_equal(*recorded_mac, obj_meta_mac(secret, bytes))) {
        return std::nullopt;
    }
    const auto size_line = next_line(bytes);
    const auto hash_line = next_line(bytes);
    if (!size_line || !hash_line || !bytes.empty() || !size_line->starts_with("size ") ||
        !hash_line->starts_with("blake3 ")) {
        return std::nullopt;
    }
    const auto size = parse_u64(size_line->substr(5), std_cache_max_obj_bytes);
    const auto blake3 = parse_hex64(hash_line->substr(7));
    if (!size || !blake3) {
        return std::nullopt;
    }
    return StdObjectMeta{*size, *blake3};
}

std::string format_std_callees(const Digest& secret, const std::vector<std::string>& callees) {
    std::string body = "count " + std::to_string(callees.size()) + '\n';
    for (const auto& name : callees) {
        body += "fn ";
        body += name;
        body += '\n';
    }
    return std::string(callees_header) + "mac " + to_hex(callees_mac(secret, body)) + '\n' + body;
}

std::optional<std::vector<std::string>>
parse_std_callees(const Digest& secret, std::string_view bytes, size_t max_bytes) {
    const size_t limit = std::min(max_bytes, std_cache_max_callees_bytes);
    if (bytes.size() > limit || !bytes.starts_with(callees_header)) {
        return std::nullopt;
    }
    bytes.remove_prefix(callees_header.size());
    constexpr std::string_view mac_tag = "mac ";
    if (bytes.size() < mac_tag.size() + hex_size + 1 || !bytes.starts_with(mac_tag) ||
        bytes[mac_tag.size() + hex_size] != '\n') {
        return std::nullopt;
    }
    const auto recorded_mac = parse_hex64(bytes.substr(mac_tag.size(), hex_size));
    if (!recorded_mac) {
        return std::nullopt;
    }
    bytes.remove_prefix(mac_tag.size() + hex_size + 1);
    if (!digest_equal(*recorded_mac, callees_mac(secret, bytes))) {
        return std::nullopt;
    }
    const auto count_line = next_line(bytes);
    if (!count_line || !count_line->starts_with("count ")) {
        return std::nullopt;
    }
    // Every `fn <name>\n` line is at least 5 bytes ("fn x\n"); bound before reserving.
    const auto count = parse_u64(count_line->substr(6), bytes.size() / 5);
    if (!count) {
        return std::nullopt;
    }
    std::vector<std::string> out;
    out.reserve(static_cast<size_t>(*count));
    for (uint64_t i = 0; i < *count; ++i) {
        const auto line = next_line(bytes);
        if (!line || !line->starts_with("fn ") || line->size() == 3) {
            return std::nullopt;
        }
        const auto name = line->substr(3);
        if (!out.empty() && !(out.back() < name)) {
            return std::nullopt;
        }
        out.emplace_back(name);
    }
    if (!bytes.empty()) {
        return std::nullopt;
    }
    return out;
}

StdlibCache::StdlibCache(std::optional<fs::path> root, const Digest& secret) : secret_(secret) {
    if (!root || root->empty()) {
        return;
    }
    root_ = root->lexically_normal();
    if (!root_.has_filename() && root_.has_relative_path()) {
        root_ = root_.parent_path();
    }
    enabled_ = !root_.empty();
}

Digest StdlibCache::object_key(const Digest& secret, const Digest& cgu_key) {
    Hasher h(secret);
    h.update("crux-std-obj-key-1\n").update(cgu_key.data(), cgu_key.size());
    return h.digest();
}

Digest StdlibCache::summary_context_key(const Digest& secret, std::string_view std_context) {
    Hasher h(secret);
    h.update("crux-std-summary-ctx-1\n").update(std_context);
    return h.digest();
}

bool StdlibCache::check_dir_safe(const fs::path& leaf) const {
    if (!enabled_) {
        return false;
    }
    try {
        if (root_.is_relative()) {
            require_no_links({}, root_ / leaf, "stdlib cache");
        } else if (root_.has_relative_path()) {
            require_no_links(root_.parent_path(), root_.filename() / leaf, "stdlib cache");
        } else {
            require_no_links(root_, leaf, "stdlib cache");
        }
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

fs::path StdlibCache::object_path(const Digest& cgu_key) const {
    const std::string hex = to_hex(object_key(secret_, cgu_key));
    return root_ / "obj" / hex.substr(0, 2) / (hex + ".obj");
}

fs::path StdlibCache::object_meta_path(const Digest& cgu_key) const {
    const std::string hex = to_hex(object_key(secret_, cgu_key));
    return root_ / "obj" / hex.substr(0, 2) / (hex + ".sha");
}

fs::path StdlibCache::callees_path(const Digest& base_key) const {
    const std::string hex = to_hex(object_key(secret_, base_key));
    return root_ / "copy" / hex.substr(0, 2) / (hex + ".callees");
}

fs::path StdlibCache::summary_path(const Digest& ctx_key) const {
    return root_ / "summary" / (to_hex(ctx_key) + ".sum");
}

fs::path StdlibCache::reach_path(const Digest& ctx_key) const {
    return root_ / "summary" / (to_hex(ctx_key) + ".reach");
}

fs::path StdlibCache::snapshot_path(const Digest& ctx_key) const {
    return root_ / "snapshot" / (to_hex(ctx_key) + ".cxmod");
}

std::optional<FileDigest> StdlibCache::materialize_object(const Digest& cgu_key,
                                                          const fs::path& local_dest,
                                                          uint64_t* bytes_streamed) const {
    if (!enabled_) {
        return std::nullopt;
    }
    try {
        const std::string hex = to_hex(object_key(secret_, cgu_key));
        const fs::path shard = fs::path("obj") / hex.substr(0, 2);
        if (!check_dir_safe(shard)) {
            return std::nullopt;
        }
        const fs::path meta_file = root_ / shard / (hex + ".sha");
        const fs::path obj_file = root_ / shard / (hex + ".obj");
        std::error_code ec;
        if (!fs::is_regular_file(fs::symlink_status(meta_file, ec)) || ec) {
            return std::nullopt;
        }
        const auto meta_read = read_bounded(meta_file, std_cache_max_meta_bytes);
        if (meta_read.status != BoundedRead::Ok) {
            return std::nullopt;
        }
        const auto meta = parse_std_object_meta(secret_, meta_read.text);
        if (!meta) {
            return std::nullopt;
        }
        // Single-pass verified stream-copy into a unique staged file in `local_dest.parent_path()`,
        // eliminating both shared-inode hardlink hazards across trust boundaries and any
        // verify-then-copy TOCTOU.
        if (!fs::exists(local_dest.parent_path(), ec)) {
            ec.clear();
            fs::create_directories(local_dest.parent_path(), ec);
            if (ec) {
                return std::nullopt;
            }
        }
        const fs::path staged = local_dest.parent_path() / ("." + local_dest.filename().string() +
                                                            ".std-" + unique_temp_suffix());
        const auto hashed =
            stream_regular_file(obj_file, meta->size, &secret_, &staged, bytes_streamed);
        if (!hashed || hashed->size != meta->size || !digest_equal(hashed->raw, meta->blake3)) {
            fs::remove(staged, ec);
            return std::nullopt;
        }
        if (!atomic_publish_best_effort(staged, local_dest)) {
            // Concurrent writer may have already published the exact same content at `local_dest`.
            const auto existing =
                stream_regular_file(local_dest, meta->size, &secret_, nullptr, bytes_streamed);
            if (!existing || existing->size != meta->size ||
                !digest_equal(existing->raw, meta->blake3)) {
                return std::nullopt;
            }
        }
        // Touch only `.sha` (1 syscall instead of 2): LRU group age uses max(mtime) across files.
        touch_mtime_best_effort(meta_file);
        return FileDigest{hashed->product, meta->size};
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

void StdlibCache::publish_object(const Digest& cgu_key, const fs::path& local_object,
                                 uint64_t expected_size) const {
    if (!enabled_ || expected_size > std_cache_max_obj_bytes) {
        return;
    }
    try {
        const std::string hex = to_hex(object_key(secret_, cgu_key));
        const fs::path shard = fs::path("obj") / hex.substr(0, 2);
        if (!check_dir_safe(shard)) {
            return;
        }
        const fs::path dir = root_ / shard;
        const fs::path obj_file = dir / (hex + ".obj");
        const fs::path meta_file = dir / (hex + ".sha");
        // Skip redundant write only if an existing entry is valid AND its .obj bytes hash to
        // meta->blake3 (so a same-size corrupted .obj self-heals on rebuild!).
        std::error_code ec;
        if (fs::is_regular_file(fs::symlink_status(meta_file, ec)) && !ec &&
            fs::is_regular_file(fs::symlink_status(obj_file, ec)) && !ec &&
            fs::file_size(obj_file, ec) == expected_size && !ec) {
            const auto meta_read = read_bounded(meta_file, std_cache_max_meta_bytes);
            if (meta_read.status == BoundedRead::Ok) {
                if (const auto meta = parse_std_object_meta(secret_, meta_read.text);
                    meta && meta->size == expected_size) {
                    const auto existing = hash_regular_file(obj_file, expected_size, nullptr);
                    if (existing && existing->size == expected_size &&
                        digest_equal(existing->raw, meta->blake3)) {
                        return;
                    }
                }
            }
        }
        fs::create_directories(dir, ec);
        if (ec) {
            return;
        }
        const fs::path staged_obj = dir / ("." + hex + ".obj.tmp-" + unique_temp_suffix());
        const auto hashed = stream_regular_file(local_object, expected_size, nullptr, &staged_obj);
        if (!hashed || hashed->size != expected_size) {
            fs::remove(staged_obj, ec);
            return;
        }
        if (!atomic_publish_best_effort(staged_obj, obj_file)) {
            return;
        }
        const std::string meta_text =
            format_std_object_meta(secret_, StdObjectMeta{expected_size, hashed->raw});
        if (write_and_publish_best_effort(meta_file, meta_text)) {
            const uint64_t budget = resolve_stdlib_cache_max_bytes();
            if (budget > 0) {
                const uint64_t threshold = std::min<uint64_t>(
                    std::max<uint64_t>(budget / 4, uint64_t{64} << 10), uint64_t{4} << 20);
                const uint64_t acc =
                    written_bytes_.fetch_add(expected_size, std::memory_order_relaxed) +
                    expected_size;
                if (acc >= threshold) {
                    written_bytes_.store(0, std::memory_order_relaxed);
                    maybe_trim();
                }
            }
        }
    } catch (const std::exception&) { // NOLINT(bugprone-empty-catch): best-effort global cache
        // Best effort: never fail a build on global cache contention or permissions.
    }
}

std::optional<std::vector<std::string>> StdlibCache::get_callees(const Digest& base_key) const {
    if (!enabled_) {
        return std::nullopt;
    }
    try {
        const std::string hex = to_hex(object_key(secret_, base_key));
        const fs::path shard = fs::path("copy") / hex.substr(0, 2);
        if (!check_dir_safe(shard)) {
            return std::nullopt;
        }
        const fs::path file = root_ / shard / (hex + ".callees");
        std::error_code ec;
        if (!fs::is_regular_file(fs::symlink_status(file, ec)) || ec) {
            return std::nullopt;
        }
        const auto read = read_bounded(file, std_cache_max_callees_bytes);
        if (read.status != BoundedRead::Ok) {
            return std::nullopt;
        }
        auto parsed = parse_std_callees(secret_, read.text, std_cache_max_callees_bytes);
        if (parsed) {
            touch_mtime_best_effort(file);
        }
        return parsed;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

void StdlibCache::publish_callees(const Digest& base_key,
                                  const std::vector<std::string>& callees) const {
    if (!enabled_) {
        return;
    }
    try {
        for (size_t i = 0; i < callees.size(); ++i) {
            if (callees[i].empty() || callees[i].find('\n') != std::string::npos ||
                (i > 0 && !(callees[i - 1] < callees[i]))) {
                return;
            }
        }
        const std::string text = format_std_callees(secret_, callees);
        if (text.size() > std_cache_max_callees_bytes) {
            return;
        }
        const std::string hex = to_hex(object_key(secret_, base_key));
        const fs::path shard = fs::path("copy") / hex.substr(0, 2);
        if (!check_dir_safe(shard)) {
            return;
        }
        const fs::path file = root_ / shard / (hex + ".callees");
        std::error_code ec;
        if (fs::is_regular_file(fs::symlink_status(file, ec)) && !ec) {
            const auto existing = read_bounded(file, text.size() + 1);
            if (existing.status == BoundedRead::Ok && existing.text == text) {
                return;
            }
        }
        (void)write_and_publish_best_effort(file, text);
    } catch (const std::exception&) { // NOLINT(bugprone-empty-catch): best-effort callees cache
        // Best effort.
    }
}

std::optional<SummaryFile> StdlibCache::load_summaries(const Digest& ctx_key) const {
    if (!enabled_) {
        return std::nullopt;
    }
    try {
        if (!check_dir_safe("summary")) {
            return std::nullopt;
        }
        const fs::path file = summary_path(ctx_key);
        if (auto cached = daemon_lookup_summary_file(file, secret_)) {
            return cached;
        }
        std::error_code ec;
        if (!fs::is_regular_file(fs::symlink_status(file, ec)) || ec) {
            return std::nullopt;
        }
        const auto read = read_bounded(file, std_cache_max_summary_bytes);
        if (read.status != BoundedRead::Ok) {
            return std::nullopt;
        }
        auto parsed = parse_summaries(secret_, read.text, std_cache_max_summary_bytes);
        if (parsed) {
            touch_mtime_best_effort(file);
            daemon_store_summary_file(file, secret_, *parsed);
        }
        return parsed;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::optional<SummaryReachMap> StdlibCache::load_reach(const Digest& ctx_key) const {
    if (!enabled_) {
        return std::nullopt;
    }
    try {
        if (!check_dir_safe("summary")) {
            return std::nullopt;
        }
        const fs::path file = reach_path(ctx_key);
        if (auto cached = daemon_lookup_summary_reach(file, secret_)) {
            return cached;
        }
        std::error_code ec;
        if (!fs::is_regular_file(fs::symlink_status(file, ec)) || ec) {
            return std::nullopt;
        }
        const auto read = read_bounded(file, std_cache_max_summary_bytes);
        if (read.status != BoundedRead::Ok) {
            return std::nullopt;
        }
        auto parsed = parse_summary_reach(secret_, read.text, std_cache_max_summary_bytes);
        if (parsed) {
            touch_mtime_best_effort(file);
            daemon_store_summary_reach(file, secret_, *parsed);
        }
        return parsed;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

void StdlibCache::publish_summaries(const Digest& ctx_key, const SummaryFile& fresh_std_units,
                                    const SummaryReachMap& fresh_std_reach) const {
    if (!enabled_ || fresh_std_units.units.empty()) {
        return;
    }
    try {
        if (!check_dir_safe("summary")) {
            return;
        }
        bool updated = false;
        {
            // Serialize concurrent load-merge-write across parallel `tests/*.cx` builds so they
            // never drop each other's newly published stdlib unit summaries.
            const StdCacheLock merge_lock(root_ / "summary" / "merge.lock", 250);
            if (!merge_lock.locked()) {
                return;
            }
            SummaryFile merged;
            std::unordered_set<std::string> seen_predict, seen_source;
            for (const auto& u : fresh_std_units.units) {
                if (merged.units.size() >= std_cache_max_summary_units) {
                    break;
                }
                const std::string p = digest_bytes(u.predict);
                const std::string s = digest_bytes(u.source);
                if (seen_predict.insert(p).second && seen_source.insert(s).second) {
                    merged.units.push_back(u);
                }
            }
            if (auto existing = load_summaries(ctx_key)) {
                for (const auto& u : existing->units) {
                    if (merged.units.size() >= std_cache_max_summary_units) {
                        break;
                    }
                    const std::string p = digest_bytes(u.predict);
                    const std::string s = digest_bytes(u.source);
                    if (!seen_predict.contains(p) && !seen_source.contains(s)) {
                        seen_predict.insert(p);
                        seen_source.insert(s);
                        merged.units.push_back(u);
                    }
                }
            }
            std::sort(
                merged.units.begin(), merged.units.end(),
                [](const UnitSummary& a, const UnitSummary& b) { return a.predict < b.predict; });

            SummaryReachMap merged_reach;
            if (auto existing_reach = load_reach(ctx_key)) {
                for (auto& [k, v] : existing_reach->units) {
                    if (seen_predict.contains(k)) {
                        merged_reach.units.emplace(k, std::move(v));
                    }
                }
            }
            for (const auto& [k, v] : fresh_std_reach.units) {
                if (seen_predict.contains(k)) {
                    merged_reach.units[k] = v;
                }
            }

            const std::string sum_text = format_summaries(secret_, merged);
            const std::string reach_text = format_reach_map(secret_, merged_reach);
            if (sum_text.size() > std_cache_max_summary_bytes ||
                reach_text.size() > std_cache_max_summary_bytes) {
                return;
            }
            // Write reach before summary so a reader seeing a summary always finds its reach
            // entries.
            const fs::path rpath = reach_path(ctx_key);
            std::error_code ec;
            bool reach_same = false;
            if (fs::is_regular_file(fs::symlink_status(rpath, ec)) && !ec) {
                const auto cur_reach = read_bounded(rpath, reach_text.size() + 1);
                reach_same = cur_reach.status == BoundedRead::Ok && cur_reach.text == reach_text;
            }
            if (!reach_same) {
                updated = write_and_publish_best_effort(rpath, reach_text) || updated;
            }
            const fs::path spath = summary_path(ctx_key);
            bool sum_same = false;
            if (fs::is_regular_file(fs::symlink_status(spath, ec)) && !ec) {
                const auto cur_sum = read_bounded(spath, sum_text.size() + 1);
                sum_same = cur_sum.status == BoundedRead::Ok && cur_sum.text == sum_text;
            }
            if (!sum_same) {
                updated = write_and_publish_best_effort(spath, sum_text) || updated;
            }
            daemon_store_summary_reach(rpath, secret_, merged_reach);
            daemon_store_summary_file(spath, secret_, merged);
        }
        // Run GC trim outside `merge_lock` so sibling processes' summary merges do not stall on a
        // cache directory scan.
        if (updated) {
            maybe_trim();
        }
    } catch (const std::exception&) { // NOLINT(bugprone-empty-catch): best-effort summary publish
        // Best effort.
    }
}

static std::optional<std::string> read_regular_file_bounded(const fs::path& file, size_t limit) {
#ifdef _WIN32
    const HANDLE handle = CreateFileW(
        file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return std::nullopt;
    }
    struct Closer {
        HANDLE h;
        ~Closer() {
            if (h != INVALID_HANDLE_VALUE) {
                CloseHandle(h);
            }
        }
    } closer{handle};
    FILE_ATTRIBUTE_TAG_INFO tag{};
    if (!GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &tag, sizeof tag) ||
        (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
        ((tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 &&
         IsReparseTagNameSurrogate(tag.ReparseTag))) {
        return std::nullopt;
    }
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(handle, &size) || size.QuadPart < 0 ||
        static_cast<uint64_t>(size.QuadPart) > limit) {
        return std::nullopt;
    }
    std::string out;
    out.reserve(static_cast<size_t>(size.QuadPart));
    std::array<char, 65536> buf{};
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(handle, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr)) {
            return std::nullopt;
        }
        if (got == 0) {
            break;
        }
        if (out.size() + got > limit) {
            return std::nullopt;
        }
        out.append(buf.data(), got);
    }
    return out;
#else
    int fd = -1;
    do {
        fd = ::open(file.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        return std::nullopt;
    }
    struct FdCloser {
        int fd;
        ~FdCloser() {
            if (fd >= 0) {
                ::close(fd);
            }
        }
    } closer{fd};
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        static_cast<uint64_t>(st.st_size) > limit) {
        return std::nullopt;
    }
    std::string out;
    out.reserve(static_cast<size_t>(st.st_size));
    std::array<char, 65536> buf{};
    for (;;) {
        ssize_t got = 0;
        do {
            got = ::read(fd, buf.data(), buf.size());
        } while (got < 0 && errno == EINTR);
        if (got < 0) {
            return std::nullopt;
        }
        if (got == 0) {
            break;
        }
        if (out.size() + static_cast<size_t>(got) > limit) {
            return std::nullopt;
        }
        out.append(buf.data(), static_cast<size_t>(got));
    }
    return out;
#endif
}

std::optional<StdSnapshot> StdlibCache::load_snapshot(const Digest& ctx_key,
                                                      const Digest& expected_context_digest) const {
    if (!enabled_) {
        return std::nullopt;
    }
    try {
        if (!check_dir_safe("snapshot")) {
            return std::nullopt;
        }
        const fs::path file = snapshot_path(ctx_key);
        auto bytes = read_regular_file_bounded(file, std_snapshot_max_bytes);
        if (!bytes) {
            return std::nullopt;
        }
        auto parsed = parse_std_snapshot(secret_, expected_context_digest, std::move(*bytes),
                                         std_snapshot_max_bytes);
        if (parsed) {
            touch_mtime_best_effort(file);
        }
        return parsed;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

void StdlibCache::publish_snapshot(const Digest& ctx_key, const Digest& context_digest,
                                   const Program& program, const fs::path& std_root) const {
    if (!enabled_) {
        return;
    }
    try {
        if (!check_dir_safe("snapshot")) {
            return;
        }
        bool updated = false;
        {
            const StdCacheLock merge_lock(root_ / "snapshot" / "merge.lock", 250);
            if (!merge_lock.locked()) {
                return;
            }
            const auto existing = load_snapshot(ctx_key, context_digest);
            const auto encoded = serialize_std_snapshot(secret_, context_digest, program, std_root,
                                                        existing ? &*existing : nullptr);
            if (!encoded || encoded->size() > std_snapshot_max_bytes) {
                return;
            }
            const fs::path spath = snapshot_path(ctx_key);
            updated = write_and_publish_best_effort(spath, *encoded);
        }
        if (updated) {
            maybe_trim();
        }
    } catch (const std::exception&) { // NOLINT(bugprone-empty-catch): best-effort snapshot publish
        // Best effort.
    }
}

void StdlibCache::trim_to_budget(uint64_t max_bytes) const {
    if (!enabled_ || max_bytes == 0) {
        return;
    }
    trim_impl(max_bytes, 250);
}

void StdlibCache::maybe_trim() const {
    const uint64_t budget = resolve_stdlib_cache_max_bytes();
    if (!enabled_ || budget == 0) {
        return;
    }
    try {
        // Throttle automatic trims to at most once per 60s under production budgets (>= 16 MiB)
        // so normal builds pay zero directory-scan cost; small explicit test budgets trim right
        // away.
        if (budget >= (uint64_t{16} << 20)) {
            std::error_code ec;
            const fs::path stamp = root_ / "gc.stamp";
            if (fs::is_regular_file(fs::symlink_status(stamp, ec)) && !ec) {
                const auto mt = fs::last_write_time(stamp, ec);
                if (!ec) {
                    const auto now = fs::file_time_type::clock::now();
                    if (mt > now) {
                        // Clock stepped backward: reset future stamp instead of scanning every
                        // call.
                        touch_mtime_best_effort(stamp);
                        return;
                    }
                    if (now - mt < std::chrono::seconds(60)) {
                        return;
                    }
                }
            }
        }
        trim_impl(budget, 0);
    } catch (const std::exception&) { // NOLINT(bugprone-empty-catch): best-effort cache trim
        // Best effort.
    }
}

void StdlibCache::trim_impl(uint64_t max_bytes, unsigned lock_wait_ms) const {
    if (!enabled_ || max_bytes == 0) {
        return;
    }
    try {
        if (!check_dir_safe("obj") || !check_dir_safe("copy") || !check_dir_safe("summary") ||
            !check_dir_safe("snapshot")) {
            return;
        }
        const StdCacheLock gc_lock(root_ / "gc.lock", lock_wait_ms);
        if (!gc_lock.locked()) {
            return;
        }
        struct CacheEntry {
            std::string key;
            fs::file_time_type mtime = fs::file_time_type::min();
            std::vector<std::pair<fs::path, uint64_t>> files;
        };
        std::unordered_map<std::string, CacheEntry> groups;
        uint64_t total_bytes = 0;
        const auto now = fs::file_time_type::clock::now();
        auto scan_file = [&](const fs::path& file, const std::string& group_key) {
            std::error_code ec;
            const auto st = fs::symlink_status(file, ec);
            if (ec || !fs::is_regular_file(st)) {
                return;
            }
            const auto fname = file.filename().string();
            if (fname == "merge.lock" || fname == "gc.lock" || fname == "gc.stamp") {
                return;
            }
            const auto mt = fs::last_write_time(file, ec);
            if (ec) {
                return;
            }
            // Skip in-flight temp files unless abandoned for > 5 minutes.
            if (!fname.empty() && fname[0] == '.') {
                if (now - mt > std::chrono::minutes(5)) {
                    fs::remove(file, ec);
                }
                return;
            }
            const uint64_t sz = fs::file_size(file, ec);
            if (ec) {
                return;
            }
            auto& g = groups[group_key];
            if (g.key.empty()) {
                g.key = group_key;
            }
            if (mt > g.mtime) {
                g.mtime = mt;
            }
            g.files.emplace_back(file, sz);
            total_bytes += sz;
        };
        std::error_code ec;
        for (const char* sharded : {"obj", "copy"}) {
            const fs::path top = root_ / sharded;
            if (!fs::is_directory(fs::symlink_status(top, ec)) || ec) {
                continue;
            }
            for (const auto& shard_entry : fs::directory_iterator(top, ec)) {
                if (ec) {
                    break;
                }
                if (!fs::is_directory(fs::symlink_status(shard_entry.path(), ec)) || ec) {
                    continue;
                }
                const std::string shard_name = shard_entry.path().filename().string();
                for (const auto& f : fs::directory_iterator(shard_entry.path(), ec)) {
                    if (ec) {
                        break;
                    }
                    const std::string key =
                        std::string(sharded) + "/" + shard_name + "/" + f.path().stem().string();
                    scan_file(f.path(), key);
                }
            }
        }
        const fs::path sum_dir = root_ / "summary";
        if (fs::is_directory(fs::symlink_status(sum_dir, ec)) && !ec) {
            for (const auto& f : fs::directory_iterator(sum_dir, ec)) {
                if (ec) {
                    break;
                }
                scan_file(f.path(), "summary/" + f.path().stem().string());
            }
        }
        const fs::path snap_dir = root_ / "snapshot";
        if (fs::is_directory(fs::symlink_status(snap_dir, ec)) && !ec) {
            for (const auto& f : fs::directory_iterator(snap_dir, ec)) {
                if (ec) {
                    break;
                }
                scan_file(f.path(), "snapshot/" + f.path().stem().string());
            }
        }
        if (total_bytes > max_bytes) {
            std::vector<CacheEntry*> ordered;
            ordered.reserve(groups.size());
            for (auto& [_, entry] : groups) {
                ordered.push_back(&entry);
            }
            std::sort(ordered.begin(), ordered.end(), [](const CacheEntry* a, const CacheEntry* b) {
                if (a->mtime != b->mtime) {
                    return a->mtime < b->mtime;
                }
                return a->key < b->key;
            });
            for (const CacheEntry* entry : ordered) {
                if (total_bytes <= max_bytes) {
                    break;
                }
                for (const auto& [f, f_sz] : entry->files) {
                    ec.clear();
                    const bool removed = fs::remove(f, ec);
                    if (!ec && removed) {
                        total_bytes = total_bytes > f_sz ? total_bytes - f_sz : 0;
                    }
                }
            }
        }
        // Record last GC time in `gc.stamp` (best effort).
        const fs::path stamp = root_ / "gc.stamp";
        if (fs::is_regular_file(fs::symlink_status(stamp, ec)) && !ec) {
            touch_mtime_best_effort(stamp);
        } else {
            (void)write_and_publish_best_effort(stamp, "1\n");
        }
    } catch (const std::exception&) { // NOLINT(bugprone-empty-catch): best-effort gc stamp
        // Best effort.
    }
}

SummaryFile collect_std_summaries(const Program& program, const Partition& cgus,
                                  const std::vector<std::string>& inputs,
                                  const SummaryCopies* copies) {
    SummaryFile file;
    const auto* summaries = program.body_summaries;
    if (!summaries || summaries->std_context.empty() || inputs.size() != program.units.size() ||
        summaries->std_predict.size() != program.units.size()) {
        return file;
    }
    std::unordered_set<std::string> seen_predict, seen_source;
    for (size_t index = 0; index < program.units.size(); ++index) {
        const auto& unit_ptr = program.units[index];
        if (!unit_ptr->shipped_std || unit_ptr->snapshot_hydrated || summaries->tainted[index] ||
            inputs[index].size() != hash_size) {
            continue;
        }
        const Digest pred = summaries->std_predict[index];
        if (!seen_predict.insert(digest_bytes(pred)).second) {
            continue;
        }
        UnitSummary unit;
        unit.predict = pred;
        std::copy(inputs[index].begin(), inputs[index].end(), unit.input.begin());
        unit.source = summaries->std_source_key(*unit_ptr->source);
        if (!seen_source.insert(digest_bytes(unit.source)).second) {
            continue;
        }
        const auto& functions = unit_ptr->module.functions;
        if (functions.size() > summary_function_limit ||
            file.units.size() >= std_cache_max_summary_units) {
            continue;
        }
        bool fits = true;
        for (size_t i = 0; i < functions.size(); ++i) {
            const auto& f = functions[i];
            if (!summary_plain_function(f)) {
                continue;
            }
            if ((copies && copies->has(&f)) || (cgus.cross_unit_inline && copied_from(cgus, f))) {
                continue;
            }
            if (f.parameters.size() > summary_parameter_limit ||
                f.link_name.size() > summary_name_limit ||
                f.link_name.find('\n') != std::string::npos) {
                fits = false;
                break;
            }
            SummaryFunction function;
            function.index = static_cast<uint32_t>(i);
            function.name = f.link_name;
            if (std::find(f.replaces_parameters.begin(), f.replaces_parameters.end(), true) !=
                f.replaces_parameters.end()) {
                function.replaces = f.replaces_parameters;
            }
            Span body{};
            if (f.lazy_body.end != 0) {
                body = f.lazy_body;
            } else if (f.body_portable && f.body) {
                body = f.body->span;
            }
            if (body.start < body.end && body.end <= summary_offset_limit) {
                function.body_start = static_cast<uint32_t>(body.start);
                function.body_end = static_cast<uint32_t>(body.end);
            }
            unit.functions.push_back(std::move(function));
        }
        if (copies && index < copies->deps.size()) {
            for (const size_t dep : copies->deps[index]) {
                if (dep != index && dep < program.units.size() && program.units[dep]->shipped_std &&
                    dep < summaries->std_predict.size()) {
                    unit.deps.push_back(summaries->std_predict[dep]);
                }
            }
            std::sort(unit.deps.begin(), unit.deps.end());
            unit.deps.erase(std::unique(unit.deps.begin(), unit.deps.end()), unit.deps.end());
        }
        if (fits) {
            file.units.push_back(std::move(unit));
        }
    }
    return file;
}

SummaryReachMap collect_std_summary_reach(const Program& program, const BodySummaries& summaries,
                                          const SummaryReachMap* previous_local,
                                          const SummaryReachMap* previous_std) {
    SummaryReachMap out;
    if (summaries.std_context.empty() || summaries.std_predict.size() != program.units.size()) {
        return out;
    }
    for (size_t index = 0; index < program.units.size(); ++index) {
        if (!program.units[index]->shipped_std || program.units[index]->snapshot_hydrated ||
            summaries.tainted[index]) {
            continue;
        }
        const std::string std_pbytes = digest_bytes(summaries.std_predict[index]);
        const std::string local_pbytes = index < summaries.predict.size()
                                             ? digest_bytes(summaries.predict[index])
                                             : std::string();
        const std::unordered_map<std::string, SummaryFunctionReach>* prev_local_unit = nullptr;
        if (previous_local && !local_pbytes.empty()) {
            if (const auto it = previous_local->units.find(local_pbytes);
                it != previous_local->units.end()) {
                prev_local_unit = &it->second;
            }
        }
        const std::unordered_map<std::string, SummaryFunctionReach>* prev_std_unit = nullptr;
        if (previous_std) {
            if (const auto it = previous_std->units.find(std_pbytes);
                it != previous_std->units.end()) {
                prev_std_unit = &it->second;
            }
        }
        std::unordered_map<std::string, SummaryFunctionReach> unit_entries;
        bool ok = true;
        for (const auto& f : program.units[index]->module.functions) {
            if (!summary_plain_function(f)) {
                continue;
            }
            if (f.link_name.size() > summary_name_limit) {
                ok = false;
                break;
            }
            if (f.summary_skipped) {
                const SummaryFunctionReach* found = nullptr;
                if (prev_local_unit) {
                    if (const auto it = prev_local_unit->find(f.link_name);
                        it != prev_local_unit->end()) {
                        found = &it->second;
                    }
                }
                if (!found && prev_std_unit) {
                    if (const auto it = prev_std_unit->find(f.link_name);
                        it != prev_std_unit->end()) {
                        found = &it->second;
                    }
                }
                if (!found) {
                    ok = false;
                    break;
                }
                unit_entries.emplace(f.link_name, *found);
            } else {
                unit_entries.emplace(f.link_name, extract_function_reach(program, f));
            }
        }
        if (ok) {
            out.units.emplace(std_pbytes, std::move(unit_entries));
        }
    }
    return out;
}
} // namespace crux
