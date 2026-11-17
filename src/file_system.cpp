// Platform file primitives: bounded reads and advisory cache locks. Kept in its own translation
// unit so the platform headers (windows.h, fcntl.h) never leak into the rest of the compiler.
#include "coval.hpp"

#include <chrono>
#include <cstdio>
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
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace coval {
BoundedRead read_bounded(const std::filesystem::path& path, size_t limit) {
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
        file = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK);
    } while (file < 0 && errno == EINTR);
    if (file < 0) {
        return result;
    }
    struct stat information{};
    if (::fstat(file, &information) != 0 || !S_ISREG(information.st_mode)) {
        ::close(file);
        result.status = BoundedRead::NotRegular;
        return result;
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
FileLock::FileLock(const std::filesystem::path& path) {
    if (!path.parent_path().empty()) {
        std::filesystem::create_directories(path.parent_path());
    }
#ifdef _WIN32
    // Lock files persist: deleting one would let a waiter lock an unlinked file while a newcomer
    // locks its replacement. Sharing flags keep the file openable by every concurrent build.
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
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
        file = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    } while (file < 0 && errno == EINTR);
    if (file < 0) {
        throw std::runtime_error("cannot open cache lock " + path.string());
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
} // namespace coval
