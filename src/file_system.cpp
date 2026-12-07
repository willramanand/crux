// Platform file primitives: bounded reads and advisory cache locks. Kept in its own translation
// unit so the platform headers (windows.h, fcntl.h) never leak into the rest of the compiler.
#include "crux.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <climits>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace crux {
namespace {
// HX1.7: `path` (canonical) is `root` or below it, component-wise; Windows compares
// case-insensitively (the final path's case can differ from the root's spelling).
bool under_root(const std::filesystem::path& path, const std::filesystem::path& root) {
    auto r = root.begin(), p = path.begin();
    for (; r != root.end(); ++r, ++p) {
        if (p == path.end()) {
            return false;
        }
#ifdef _WIN32
        if (_wcsicmp(r->c_str(), p->c_str()) != 0) {
            return false;
        }
#else
        if (*r != *p) {
            return false;
        }
#endif
    }
    return true;
}
#ifdef _WIN32
// The handle's own path as the OS resolved it (links, junctions and swaps included); empty
// when it cannot be read.
std::filesystem::path handle_path(HANDLE file) {
    std::wstring buffer(512, L'\0');
    for (int attempt = 0; attempt < 2; ++attempt) {
        const DWORD size =
            GetFinalPathNameByHandleW(file, buffer.data(), static_cast<DWORD>(buffer.size()),
                                      FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (size == 0) {
            return {};
        }
        if (size < buffer.size()) {
            buffer.resize(size);
            if (buffer.rfind(L"\\\\?\\UNC\\", 0) == 0) {
                return L"\\\\" + buffer.substr(8);
            }
            if (buffer.rfind(L"\\\\?\\", 0) == 0) {
                return buffer.substr(4);
            }
            return buffer;
        }
        buffer.assign(size, L'\0');
    }
    return {};
}
#else
std::filesystem::path handle_path(int file) {
#if defined(__linux__)
    std::error_code error;
    auto path = std::filesystem::read_symlink("/proc/self/fd/" + std::to_string(file), error);
    return error ? std::filesystem::path() : path;
#elif defined(__APPLE__)
    char buffer[PATH_MAX];
    return ::fcntl(file, F_GETPATH, buffer) == 0 ? std::filesystem::path(buffer)
                                                 : std::filesystem::path();
#else
    (void)file;
    return {};
#endif
}
#endif

BoundedRead read_bounded_in(const std::filesystem::path& path, size_t limit,
                            const std::filesystem::path* confine) {
    BoundedRead result;
    // Stat first: refuse anything but a regular file before opening it (opening a FIFO or a
    // device can block or never end).
    std::error_code error;
    const auto status = std::filesystem::status(path, error);
    if (error || !std::filesystem::exists(status)) {
        return result;
    }
    if (!std::filesystem::is_regular_file(status)) {
        result.status = BoundedRead::NotRegular;
        return result;
    }
    // The handle is re-checked after opening, so a path swapped after the stat is still refused.
    const size_t wanted = limit == SIZE_MAX ? limit : limit + 1;
    std::string text;
#ifdef _WIN32
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return result;
    }
    BY_HANDLE_FILE_INFORMATION information{};
    if (GetFileType(file) != FILE_TYPE_DISK || !GetFileInformationByHandle(file, &information) ||
        (information.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        CloseHandle(file);
        result.status = BoundedRead::NotRegular;
        return result;
    }
    if (confine) {
        // The opened file, not the path checked earlier: a component swapped for a junction /
        // link since then shows in the handle's final path; a second name is a hard link.
        const auto opened = handle_path(file);
        const auto verdict = opened.empty() || !under_root(opened, *confine) ? BoundedRead::Outside
                             : information.nNumberOfLinks != 1               ? BoundedRead::HardLink
                                                                             : BoundedRead::Ok;
        if (verdict != BoundedRead::Ok) {
            CloseHandle(file);
            result.status = verdict;
            return result;
        }
    }
    const auto size = (uint64_t{information.nFileSizeHigh} << 32) | information.nFileSizeLow;
    if (size > limit) {
        CloseHandle(file);
        result.status = BoundedRead::TooLarge;
        return result;
    }
    text.resize(std::min<uint64_t>(size + 1, wanted));
    size_t total = 0;
    while (true) {
        if (total == text.size()) {
            if (text.size() >= wanted) {
                break;
            }
            text.resize(std::min(wanted, text.size() * 2 + 4096));
        }
        DWORD chunk = 0;
        const auto request = static_cast<DWORD>(std::min<size_t>(text.size() - total, 1u << 20));
        if (!ReadFile(file, text.data() + total, request, &chunk, nullptr)) {
            CloseHandle(file);
            return result;
        }
        if (chunk == 0) {
            break;
        }
        total += chunk;
    }
    CloseHandle(file);
#else
    int file = -1;
    do {
        // Non-blocking: a FIFO swapped in after the stat must not block the open.
        // Confined: the last component must not have become a link either.
        file = ::open(path.c_str(),
                      O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK | (confine ? O_NOFOLLOW : 0));
    } while (file < 0 && errno == EINTR);
    if (file < 0) {
        if (confine && errno == ELOOP) {
            result.status = BoundedRead::Outside;
        }
        return result;
    }
    struct stat information{};
    if (::fstat(file, &information) != 0 || !S_ISREG(information.st_mode)) {
        ::close(file);
        result.status = BoundedRead::NotRegular;
        return result;
    }
    if (confine) {
        const auto opened = handle_path(file);
        const auto verdict = opened.empty() || !under_root(opened, *confine) ? BoundedRead::Outside
                             : information.st_nlink != 1                     ? BoundedRead::HardLink
                                                                             : BoundedRead::Ok;
        if (verdict != BoundedRead::Ok) {
            ::close(file);
            result.status = verdict;
            return result;
        }
    }
    if (static_cast<uint64_t>(information.st_size) > limit) {
        ::close(file);
        result.status = BoundedRead::TooLarge;
        return result;
    }
    text.resize(std::min<uint64_t>(static_cast<uint64_t>(information.st_size) + 1, wanted));
    size_t total = 0;
    while (true) {
        if (total == text.size()) {
            if (text.size() >= wanted) {
                break;
            }
            text.resize(std::min(wanted, text.size() * 2 + 4096));
        }
        const auto chunk = ::read(file, text.data() + total, text.size() - total);
        if (chunk < 0 && errno == EINTR) {
            continue;
        }
        if (chunk < 0) {
            ::close(file);
            return result;
        }
        if (chunk == 0) {
            break;
        }
        total += static_cast<size_t>(chunk);
    }
    ::close(file);
#endif
    // A file that grew after the size check is caught here: never more than limit + 1 bytes.
    if (total > limit) {
        result.status = BoundedRead::TooLarge;
        return result;
    }
    text.resize(total);
    result.status = BoundedRead::Ok;
    result.text = std::move(text);
    return result;
}
} // namespace
BoundedRead read_bounded(const std::filesystem::path& path, size_t limit) {
    return read_bounded_in(path, limit, nullptr);
}
std::optional<FileIdentity> file_identity(const std::filesystem::path& path) {
    FileIdentity identity;
#ifdef _WIN32
    // As the MSVC STL's equivalent(): attributes-only open that follows links, FILE_ID_INFO,
    // else the volume serial + 64-bit index of BY_HANDLE_FILE_INFORMATION.
    HANDLE file = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return std::nullopt;
    }
    FILE_ID_INFO id_info{};
    bool known = false;
    if (GetFileInformationByHandleEx(file, FileIdInfo, &id_info, sizeof id_info)) {
        identity.volume = id_info.VolumeSerialNumber;
        static_assert(sizeof id_info.FileId.Identifier == sizeof identity.id);
        std::memcpy(identity.id.data(), id_info.FileId.Identifier, identity.id.size());
        known = true;
    } else if (GetLastError() == ERROR_INVALID_PARAMETER) {
        BY_HANDLE_FILE_INFORMATION information{};
        if (GetFileInformationByHandle(file, &information)) {
            identity.volume = information.dwVolumeSerialNumber;
            const uint64_t index = (static_cast<uint64_t>(information.nFileIndexHigh) << 32U) |
                                   information.nFileIndexLow;
            std::memcpy(identity.id.data(), &index, sizeof index);
            known = true;
        }
    }
    CloseHandle(file);
    if (!known) {
        return std::nullopt;
    }
#else
    struct stat information{};
    if (::stat(path.c_str(), &information) != 0) {
        return std::nullopt;
    }
    identity.volume = static_cast<uint64_t>(information.st_dev);
    const auto inode = static_cast<uint64_t>(information.st_ino);
    std::memcpy(identity.id.data(), &inode, sizeof inode);
#endif
    return identity;
}
BoundedRead read_bounded_confined(const std::filesystem::path& path, size_t limit,
                                  const std::filesystem::path& root) {
    return read_bounded_in(path, limit, &root);
}
void internal_race_hook(const char* name) {
    static std::atomic<bool> done{false};
    const auto spec = environment_value(name);
    if (!spec || done.exchange(true)) {
        return;
    }
    const auto bar = spec->find('|');
    if (bar == std::string::npos) {
        return;
    }
    const auto utf8 = [](const std::string& text) {
        return std::filesystem::path(
            std::u8string(reinterpret_cast<const char8_t*>(text.data()), text.size()));
    };
    const auto target = utf8(spec->substr(0, bar));
    std::error_code ignored;
    std::filesystem::rename(target, std::filesystem::path(target).concat(".gone"), ignored);
    std::filesystem::rename(utf8(spec->substr(bar + 1)), target, ignored);
}
std::string read_file(const std::filesystem::path& path, size_t limit) {
    auto read = read_bounded(path, limit);
    switch (read.status) {
    case BoundedRead::Ok:
        return std::move(read.text);
    case BoundedRead::TooLarge:
        throw std::runtime_error(path.string() + " exceeds the " + std::to_string(limit) +
                                 "-byte read limit");
    case BoundedRead::NotRegular:
        throw std::runtime_error(path.string() + " is not a regular file");
    case BoundedRead::Unreadable:
    case BoundedRead::Outside:
    case BoundedRead::HardLink:
        break;
    }
    throw std::runtime_error("cannot read " + path.string());
}
namespace {
enum class LockAttempt { Locked, Busy, Failed };
// Polls a non-blocking lock for about 2 s, then says on stderr that this process is waiting
// (another build holds the lock) and blocks. Returns false if locking fails outright.
template <typename Attempt> bool acquire(const std::filesystem::path& path, Attempt attempt) {
    using namespace std::chrono;
    const auto deadline = steady_clock::now() + seconds(2);
    while (true) {
        const auto result = attempt(false);
        if (result != LockAttempt::Busy) {
            return result == LockAttempt::Locked;
        }
        if (steady_clock::now() >= deadline) {
            break;
        }
        std::this_thread::sleep_for(milliseconds(20));
    }
    std::fprintf(stderr, "waiting for lock %s\n", path.string().c_str());
    std::fflush(stderr);
    return attempt(true) == LockAttempt::Locked;
}
} // namespace
void stage_file(const std::filesystem::path& staged, const std::string& text,
                [[maybe_unused]] const std::filesystem::path& like) {
    // A leftover staging entry is removed by name and never followed: writing through a planted
    // symlink or hard link would overwrite whatever it points at. A directory is left in place,
    // so the exclusive create below fails closed.
    std::error_code error;
    const auto existing = std::filesystem::symlink_status(staged, error);
    if (!error && std::filesystem::exists(existing) && !std::filesystem::is_directory(existing)) {
        std::filesystem::remove(staged, error);
    }
    const auto failed = [&](const std::string& reason) {
        return std::runtime_error("cannot stage " + staged.string() + ": " + reason);
    };
#ifdef _WIN32
    HANDLE file = CreateFileW(staged.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        throw failed("the file already exists or cannot be created");
    }
    size_t total = 0;
    bool written = true;
    while (written && total < text.size()) {
        DWORD chunk = 0;
        const auto request = static_cast<DWORD>(std::min<size_t>(text.size() - total, 1u << 20));
        written = WriteFile(file, text.data() + total, request, &chunk, nullptr) && chunk != 0;
        total += chunk;
    }
    written = CloseHandle(file) && written;
#else
    int file = -1;
    do {
        file = ::open(staged.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
    } while (file < 0 && errno == EINTR);
    if (file < 0) {
        throw failed("the file already exists or cannot be created");
    }
    bool written = true;
    // The replacement keeps the target's permission bits (a 0600 lock stays 0600).
    struct stat target{};
    if (::lstat(like.c_str(), &target) == 0 && S_ISREG(target.st_mode)) {
        written = ::fchmod(file, target.st_mode & 07777) == 0;
    }
    size_t total = 0;
    while (written && total < text.size()) {
        const auto chunk = ::write(file, text.data() + total, text.size() - total);
        if (chunk < 0 && errno == EINTR) {
            continue;
        }
        written = chunk > 0;
        total += written ? static_cast<size_t>(chunk) : 0;
    }
    written = ::close(file) == 0 && written;
#endif
    if (!written) {
        std::filesystem::remove(staged, error);
        throw failed("write failed");
    }
}
bool remove_tree_or_warn(const std::filesystem::path& path) {
    std::error_code error;
    std::filesystem::remove_all(path, error);
    if (!error) {
        return true;
    }
    std::fprintf(stderr, "warning: could not remove %s: %s\n", path.string().c_str(),
                 error.message().c_str());
    return false;
}
namespace {
enum class Entry { Missing, Plain, Link };
// The entry itself, never what it points at.
Entry inspect_entry(const std::filesystem::path& path) {
#ifdef _WIN32
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        const DWORD code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) {
            return Entry::Missing;
        }
        throw std::runtime_error("cannot inspect " + path.string() + " (error " +
                                 std::to_string(code) + ")");
    }
    if (!(attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        return Entry::Plain;
    }
    // Only name surrogates (symlinks, junctions, mount points) redirect to another path; other
    // tags (cloud-file placeholders, deduplication, WOF compression) stay where they are. A tag
    // that cannot be read counts as a link (fail closed).
    WIN32_FIND_DATAW data{};
    HANDLE find = FindFirstFileW(path.c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) {
        return Entry::Link;
    }
    FindClose(find);
    return IsReparseTagNameSurrogate(data.dwReserved0) ? Entry::Link : Entry::Plain;
#else
    struct stat entry{};
    if (::lstat(path.c_str(), &entry) != 0) {
        if (errno == ENOENT) {
            return Entry::Missing;
        }
        throw std::runtime_error("cannot inspect " + path.string() + ": " + std::strerror(errno));
    }
    return S_ISLNK(entry.st_mode) ? Entry::Link : Entry::Plain;
#endif
}
} // namespace
void require_no_links(const std::filesystem::path& base, const std::filesystem::path& relative,
                      std::string_view what) {
    auto at = base;
    for (const auto& component : relative.relative_path()) {
        if (component.empty() || component == ".") {
            continue;
        }
        at = at.empty() ? component : at / component;
        switch (inspect_entry(at)) {
        case Entry::Missing:
            return;
        case Entry::Link:
            throw std::runtime_error(
                "refusing to use " + std::string(what) + " " + (base / relative).string() + ": " +
                at.string() +
                " is a symbolic link or junction, which could redirect writes and deletions "
                "outside this directory; remove it (a build directory is always a real "
                "directory) or choose another location");
        case Entry::Plain:
            break;
        }
    }
}
FileLock::FileLock(const std::filesystem::path& path) {
    if (!path.parent_path().empty()) {
        std::filesystem::create_directories(path.parent_path());
    }
#ifdef _WIN32
    // Lock files persist: deleting one would let a waiter lock an unlinked file while a newcomer
    // locks its replacement. Sharing flags keep the file openable by every concurrent build.
    // A link planted at the lock name (it may sit in an untrusted tree's `.crux/build`) is opened
    // itself, never followed: no file is created or opened at its target.
    HANDLE file =
        CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS,
                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        throw std::runtime_error("cannot open cache lock " + path.string());
    }
    auto attempt = [&](bool wait) {
        OVERLAPPED region{};
        const DWORD flags = LOCKFILE_EXCLUSIVE_LOCK | (wait ? 0 : LOCKFILE_FAIL_IMMEDIATELY);
        if (LockFileEx(file, flags, 0, MAXDWORD, MAXDWORD, &region)) {
            return LockAttempt::Locked;
        }
        return !wait && GetLastError() == ERROR_LOCK_VIOLATION ? LockAttempt::Busy
                                                               : LockAttempt::Failed;
    };
    if (!acquire(path, attempt)) {
        CloseHandle(file);
        throw std::runtime_error("cannot lock cache " + path.string());
    }
    handle = file;
#else
    int file = -1;
    do {
        // O_NOFOLLOW: a link planted at the lock name fails closed instead of being followed.
        file = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0644);
    } while (file < 0 && errno == EINTR);
    if (file < 0) {
        throw std::runtime_error("cannot open cache lock " + path.string() +
                                 (errno == ELOOP ? " (it is a symbolic link; remove it)" : ""));
    }
    auto attempt = [&](bool wait) {
        int status = 0;
        do {
            status = ::flock(file, LOCK_EX | (wait ? 0 : LOCK_NB));
        } while (status != 0 && errno == EINTR);
        if (status == 0) {
            return LockAttempt::Locked;
        }
        return !wait && errno == EWOULDBLOCK ? LockAttempt::Busy : LockAttempt::Failed;
    };
    if (!acquire(path, attempt)) {
        ::close(file);
        throw std::runtime_error("cannot lock cache " + path.string());
    }
    handle = file;
#endif
}
FileLock::~FileLock() {
#ifdef _WIN32
    OVERLAPPED region{};
    UnlockFileEx(handle, 0, MAXDWORD, MAXDWORD, &region);
    CloseHandle(handle);
#else
    ::flock(handle, LOCK_UN);
    ::close(handle);
#endif
}

std::optional<std::string> clynx_env(const char* suffix) {
    if (!suffix || !*suffix) {
        return std::nullopt;
    }
    const std::string primary = std::string("CLYNX_") + suffix;
    if (auto value = environment_value(primary.c_str())) {
        return value;
    }
    const std::string legacy = std::string("CRUX_") + suffix;
    return environment_value(legacy.c_str());
}

namespace {
std::atomic<bool>& legacy_crux_flag() {
    static std::atomic<bool> flag{false};
    return flag;
}
std::atomic<int>& stderr_tty_override() {
    static std::atomic<int> state{-1}; // -1 = unset, 0 = false, 1 = true
    return state;
}
} // namespace

void set_invoked_program(const char* argv0) {
    if (!argv0 || !*argv0) {
        return;
    }
    std::error_code ignored;
    std::string stem = std::filesystem::path(argv0).stem().string();
    for (char& c : stem) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    legacy_crux_flag().store(stem.starts_with("crux"), std::memory_order_relaxed);
}

bool invoked_as_legacy_crux() {
    return legacy_crux_flag().load(std::memory_order_relaxed);
}

std::string_view invoked_brand_cli() {
    return invoked_as_legacy_crux() ? "crux" : "clynx";
}

std::string_view invoked_brand_compiler() {
    return invoked_as_legacy_crux() ? "cruxc" : "clynxc";
}

void set_stderr_is_terminal_override(std::optional<bool> value) {
    stderr_tty_override().store(value ? (*value ? 1 : 0) : -1, std::memory_order_release);
}

bool stderr_is_terminal() {
    const int forced = stderr_tty_override().load(std::memory_order_acquire);
    if (forced >= 0) {
        return forced != 0;
    }
#ifdef _WIN32
    const HANDLE handle = GetStdHandle(STD_ERROR_HANDLE);
    DWORD mode = 0;
    return handle && handle != INVALID_HANDLE_VALUE && GetConsoleMode(handle, &mode) != 0;
#else
    return ::isatty(2) != 0;
#endif
}

bool should_warn_legacy_binary() {
    if (!invoked_as_legacy_crux()) {
        return false;
    }
    if (const auto quiet = clynx_env("NO_DEPRECATION_WARNINGS"); quiet && *quiet == "1") {
        return false;
    }
    if (const auto forced = clynx_env("DEPRECATION_WARNINGS"); forced && *forced == "always") {
        return true;
    }
    return stderr_is_terminal();
}
} // namespace crux
