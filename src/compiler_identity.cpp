#include "compiler_identity.hpp"

#include <cstdint>
#include <string>
#include <system_error>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#elif defined(__linux__)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace crux {
#if defined(_WIN32) || defined(__linux__)
namespace {
constexpr std::string_view section_name(".cruxid\0", 8);
constexpr std::string_view signature = "CRUXID01";
constexpr size_t record_size = signature.size() + compiler_id_size + 1;

// Only the fixed header, section table, ELF section names and one record are
// needed. Reject unsupported and extended layouts instead of scanning the file.
class Image {
  public:
    explicit Image(const std::filesystem::path& path) {
#ifdef _WIN32
        // Deny writes and replacement for the lifetime of this handle.
        file_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file_ != INVALID_HANDLE_VALUE && GetFileType(file_) == FILE_TYPE_DISK &&
            GetFileInformationByHandle(file_, &initial_) &&
            !(initial_.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            size_ = (uint64_t{initial_.nFileSizeHigh} << 32U) | initial_.nFileSizeLow;
        }
#else
        file_ = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK);
        if (file_ >= 0 && ::fstat(file_, &initial_) == 0 && S_ISREG(initial_.st_mode) &&
            initial_.st_size > 0) {
            size_ = static_cast<uint64_t>(initial_.st_size);
        }
#endif
    }
    Image(const Image&) = delete;
    Image& operator=(const Image&) = delete;
    ~Image() {
#ifdef _WIN32
        if (file_ != INVALID_HANDLE_VALUE) {
            CloseHandle(file_);
        }
#else
        if (file_ >= 0) {
            ::close(file_);
        }
#endif
    }
    bool current(const std::filesystem::path& path) const {
#ifdef _WIN32
        const Image now(path);
        return size_ != 0 && size_ == now.size_ &&
               initial_.dwVolumeSerialNumber == now.initial_.dwVolumeSerialNumber &&
               initial_.nFileIndexHigh == now.initial_.nFileIndexHigh &&
               initial_.nFileIndexLow == now.initial_.nFileIndexLow;
#else
        struct stat now{};
        return ::stat(path.c_str(), &now) == 0 && initial_.st_dev == now.st_dev &&
               initial_.st_ino == now.st_ino && initial_.st_size == now.st_size &&
               initial_.st_mtim.tv_sec == now.st_mtim.tv_sec &&
               initial_.st_mtim.tv_nsec == now.st_mtim.tv_nsec &&
               initial_.st_ctim.tv_sec == now.st_ctim.tv_sec &&
               initial_.st_ctim.tv_nsec == now.st_ctim.tv_nsec;
#endif
    }
    bool contains(uint64_t offset, uint64_t count) const {
        return offset <= size_ && count <= size_ - offset;
    }
    std::string read(uint64_t offset, uint64_t count) const {
        if (!contains(offset, count) || count == 0 || count > 256ULL * 1024) {
            return {};
        }
        std::string bytes(static_cast<size_t>(count), '\0');
#ifdef _WIN32
        LARGE_INTEGER at{};
        at.QuadPart = static_cast<LONGLONG>(offset);
        DWORD got = 0;
        if (!SetFilePointerEx(file_, at, nullptr, FILE_BEGIN) ||
            !ReadFile(file_, bytes.data(), static_cast<DWORD>(count), &got, nullptr) ||
            got != count) {
            return {};
        }
#else
        if (::pread(file_, bytes.data(), bytes.size(), static_cast<off_t>(offset)) !=
            static_cast<ssize_t>(bytes.size())) {
            return {};
        }
#endif
        return bytes;
    }

  private:
    uint64_t size_ = 0;
#ifdef _WIN32
    HANDLE file_ = INVALID_HANDLE_VALUE;
    BY_HANDLE_FILE_INFORMATION initial_{};
#else
    int file_ = -1;
    struct stat initial_{};
#endif
};

// All offsets below refer to a fixed-size header or a single complete table entry.
uint64_t little(std::string_view bytes, size_t at, size_t width) {
    uint64_t result = 0;
    for (size_t i = 0; i < width; ++i) {
        result |= uint64_t{static_cast<unsigned char>(bytes[at + i])} << (8U * i);
    }
    return result;
}

#ifdef _WIN32
std::string identity_record(const Image& image) {
    const auto dos = image.read(0, 64);
    if (!dos.starts_with("MZ")) {
        return {};
    }
    const auto pe = little(dos, 60, 4);
    if (pe < 64 || pe > 1024ULL * 1024) {
        return {};
    }
    const auto header = image.read(pe, 26);
    if (!header.starts_with(std::string_view("PE\0\0", 4)) || little(header, 4, 2) != 0x8664 ||
        little(header, 24, 2) != 0x20b) {
        return {};
    }
    const auto count = little(header, 6, 2);
    const auto optional_size = little(header, 20, 2);
    if (count == 0 || count > 96 || optional_size < 112 || optional_size > 4096) {
        return {};
    }
    const auto sections = pe + 24 + optional_size;
    const auto table = image.read(sections, count * 40);
    std::string record;
    for (size_t i = 0; i < table.size(); i += 40) {
        const auto entry = std::string_view(table).substr(i, 40);
        if (!entry.starts_with(section_name)) {
            continue;
        }
        const auto raw = little(entry, 16, 4);
        const auto offset = little(entry, 20, 4);
        const auto flags = little(entry, 36, 4);
        if (!record.empty() || little(entry, 8, 4) != record_size ||
            (flags & 0xe0000040U) != 0x40000040U || offset < sections + table.size() ||
            raw < record_size || raw > 65536 || !image.contains(offset, raw)) {
            return {};
        }
        record = image.read(offset, record_size);
        if (record.empty()) {
            return {};
        }
    }
    return record;
}
#else
std::string identity_record(const Image& image) {
    const auto header = image.read(0, 64);
    // ELF64, little endian, current version, executable or PIE.
    if (!header.starts_with("\177ELF\2\1\1") || little(header, 20, 4) != 1 ||
        (little(header, 16, 2) != 2 && little(header, 16, 2) != 3) || little(header, 52, 2) != 64 ||
        little(header, 58, 2) != 64) {
        return {};
    }
    const auto sections = little(header, 40, 8);
    const auto count = little(header, 60, 2);
    const auto names_index = little(header, 62, 2);
    if (sections < 64 || count == 0 || count > 4096 || names_index == 0 || names_index >= count) {
        return {};
    }
    const auto table = image.read(sections, count * 64);
    if (table.empty()) {
        return {};
    }
    const auto names_entry = std::string_view(table).substr(names_index * 64, 64);
    if (little(names_entry, 4, 4) != 3) { // SHT_STRTAB
        return {};
    }
    const auto names = image.read(little(names_entry, 24, 8), little(names_entry, 32, 8));
    if (names.empty() || names.front() != '\0' || names.back() != '\0') {
        return {};
    }
    std::string record;
    for (size_t i = 0; i < table.size(); i += 64) {
        const auto entry = std::string_view(table).substr(i, 64);
        const auto name = little(entry, 0, 4);
        if (name >= names.size()) {
            return {};
        }
        if (!std::string_view(names).substr(name).starts_with(section_name)) {
            continue;
        }
        const auto offset = little(entry, 24, 8);
        // Some linkers keep SHF_GNU_RETAIN from the input object.
        constexpr uint64_t retain = 0x200000;
        if (!record.empty() || little(entry, 4, 4) != 1 || (little(entry, 8, 8) & ~retain) != 2 ||
            little(entry, 32, 8) != record_size || offset < 64) {
            return {};
        }
        record = image.read(offset, record_size);
        if (record.empty()) {
            return {};
        }
    }
    return record;
}
#endif
} // namespace
#endif

bool compiler_has_identity(const std::filesystem::path& path, std::string_view expected) {
#if defined(_WIN32) || defined(__linux__)
    std::error_code error;
    if (!valid_compiler_id(expected) || !std::filesystem::is_regular_file(path, error)) {
        return false;
    }
    const Image image(path);
    const auto record = identity_record(image);
    return record.size() == record_size && record.starts_with(signature) && record.back() == '\0' &&
           std::string_view(record).substr(signature.size(), compiler_id_size) == expected &&
           image.current(path);
#else
    (void)path;
    (void)expected;
    return false;
#endif
}
} // namespace crux
