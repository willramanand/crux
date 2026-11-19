#include "hash.hpp"

#include "crux.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// windows.h first: these use its types.
#include <aclapi.h>
#include <bcrypt.h>
#include <process.h>
#include <sddl.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace crux {
namespace fs = std::filesystem;

Hasher::Hasher() {
    blake3_hasher_init(&state_);
}
Hasher::Hasher(const Digest& key) {
    blake3_hasher_init_keyed(&state_, key.data());
}
Hasher& Hasher::update(const void* data, size_t size) {
    blake3_hasher_update(&state_, data, size);
    return *this;
}
Digest Hasher::digest() const {
    Digest out{};
    blake3_hasher_finalize(&state_, out.data(), out.size());
    return out;
}
std::string Hasher::hex_digest() const {
    return to_hex(digest());
}

Digest hash_bytes(std::string_view bytes) {
    return Hasher().update(bytes).digest();
}
Digest keyed_hash(const Digest& key, std::string_view bytes) {
    return Hasher(key).update(bytes).digest();
}
std::string to_hex(const Digest& digest) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out(digest.size() * 2, '0');
    for (size_t i = 0; i < digest.size(); ++i) {
        out[2 * i] = digits[digest[i] >> 4];
        out[2 * i + 1] = digits[digest[i] & 15];
    }
    return out;
}
std::string hash_hex(std::string_view bytes) {
    return to_hex(hash_bytes(bytes));
}

namespace {
// The secret's location split for require_no_links: `base` is trusted (the user's own cache
// root, or the test override's grandparent); every entry of `relative` below it is checked.
struct SecretLocation {
    fs::path base, relative;
};
// An environment variable as a path; empty or unset -> nullopt. Windows reads the UTF-16 value, so
// profile paths outside the ANSI code page survive.
std::optional<fs::path> environment_path(const char* name) {
#ifdef _WIN32
    const std::wstring wide(name, name + std::strlen(name));
    wchar_t* value = nullptr;
    size_t size = 0;
    const auto status = _wdupenv_s(&value, &size, wide.c_str());
    std::unique_ptr<wchar_t, decltype(&std::free)> storage(value, &std::free);
    if (status) {
        throw std::runtime_error(std::string("cannot read environment variable ") + name);
    }
    return value && *value ? std::optional<fs::path>(fs::path(value)) : std::nullopt;
#else
    const auto value = environment_value(name);
    return value && !value->empty() ? std::optional<fs::path>(fs::path(*value)) : std::nullopt;
#endif
}
SecretLocation secret_location() {
    if (const auto file = environment_path("CRUX_INTERNAL_CACHE_SECRET_FILE")) {
        const fs::path& path = *file;
        if (!path.is_absolute() || !path.has_filename()) {
            throw std::runtime_error(
                "CRUX_INTERNAL_CACHE_SECRET_FILE must be an absolute file path");
        }
        const auto parent = path.parent_path();
        return {parent.parent_path(), parent.filename() / path.filename()};
    }
#ifdef _WIN32
    const auto local = environment_path("LOCALAPPDATA");
    if (!local || !local->is_absolute()) {
        throw std::runtime_error(
            "cannot locate the cache key: LOCALAPPDATA is not an absolute path");
    }
    return {*local, fs::path("crux") / "cache-key"};
#else
    // XDG Base Directory: a relative XDG_CACHE_HOME is invalid and ignored.
    if (const auto xdg = environment_path("XDG_CACHE_HOME"); xdg && xdg->is_absolute()) {
        return {*xdg, fs::path("crux") / "cache-key"};
    }
    const auto home = environment_path("HOME");
    if (!home || !home->is_absolute()) {
        throw std::runtime_error("cannot locate the cache key: HOME is not an absolute path");
    }
    return {*home / ".cache", fs::path("crux") / "cache-key"};
#endif
}

void random_bytes(unsigned char* out, size_t size) {
#ifdef _WIN32
    if (size > ULONG_MAX || BCryptGenRandom(nullptr, out, static_cast<ULONG>(size),
                                            BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        throw std::runtime_error("cannot draw random bytes for the cache key");
    }
#else
    while (size > 0) {
#ifdef __linux__
        const ssize_t got = ::getrandom(out, size, 0);
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw std::runtime_error(std::string("cannot draw random bytes for the cache key: ") +
                                     std::strerror(errno));
        }
        out += got;
        size -= static_cast<size_t>(got);
#else
        const size_t chunk = size < 256 ? size : 256;
        if (::getentropy(out, chunk) != 0) {
            throw std::runtime_error(std::string("cannot draw random bytes for the cache key: ") +
                                     std::strerror(errno));
        }
        out += chunk;
        size -= chunk;
#endif
    }
#endif
}

void check_key_directory(const fs::path& directory);
// Missing when the key vanished (replaced concurrently: the caller re-reads); Busy when it
// cannot be inspected right now (Windows: a concurrent replace is in flight; retried, D63).
enum class OwnerCheck { Missing, Busy, Mine };
OwnerCheck check_key_owner(const fs::path& key);

// Busy = the key exists but cannot be opened right now (Windows: a concurrent replace of it is in
// flight); the caller retries, and reports it only if it lasts (D63).
enum class KeyState { Missing, WrongSize, Valid, Busy };
KeyState read_key(const fs::path& path, Digest& out) {
    check_key_directory(path.parent_path());
    std::error_code error;
    const auto status = fs::symlink_status(path, error);
    if (status.type() == fs::file_type::not_found) {
        return KeyState::Missing;
    }
    if (error) {
        throw std::runtime_error("cannot inspect cache key " + path.string() + ": " +
                                 error.message());
    }
    if (status.type() != fs::file_type::regular) {
        throw std::runtime_error("refusing to use cache key " + path.string() +
                                 ": not a regular file; remove it so a new key can be created");
    }
    switch (check_key_owner(path)) {
    case OwnerCheck::Missing:
        return KeyState::Missing;
    case OwnerCheck::Busy:
        return KeyState::Busy;
    case OwnerCheck::Mine:
        break;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        if (fs::symlink_status(path, error).type() == fs::file_type::not_found) {
            return KeyState::Missing; // replaced concurrently: retry
        }
        return KeyState::Busy;
    }
    // One byte past the key size tells an exact key from a longer file.
    std::array<char, hash_size + 1> buffer{};
    in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    if (in.bad()) {
        throw std::runtime_error("cannot read cache key " + path.string());
    }
    if (static_cast<size_t>(in.gcount()) != hash_size) {
        return KeyState::WrongSize;
    }
    std::memcpy(out.data(), buffer.data(), hash_size);
    return KeyState::Valid;
}

void create_owner_directory(const fs::path& path) {
#ifdef _WIN32
    std::error_code error;
    fs::create_directory(path, error);
    if (error) {
        throw std::runtime_error("cannot create " + path.string() + ": " + error.message());
    }
#else
    // Owner-only: other local users cannot list or plant entries next to the key.
    if (::mkdir(path.c_str(), 0700) != 0 && errno != EEXIST) {
        throw std::runtime_error("cannot create " + path.string() + ": " + std::strerror(errno));
    }
#endif
}

#ifdef _WIN32
// The process token's user: a TOKEN_USER buffer (its SID points into it).
std::vector<unsigned char> token_user() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        throw std::runtime_error("cannot open the process token for the cache key");
    }
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::vector<unsigned char> buffer(size);
    const bool have_user =
        size != 0 && GetTokenInformation(token, TokenUser, buffer.data(), size, &size);
    CloseHandle(token);
    if (!have_user) {
        throw std::runtime_error("cannot read the user of the process token");
    }
    return buffer;
}
PSID user_sid(std::vector<unsigned char>& user) {
    return reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid;
}
#else
std::string octal_mode(mode_t mode) {
    char text[8];
    std::snprintf(text, sizeof(text), "%04o", static_cast<unsigned>(mode & 07777));
    return text;
}

// How to recover from a key / key directory another user owns. Root (sudo keeping HOME) must not
// remove or take over the invoking user's cache: it gets a cache of its own instead (D62).
std::string foreign_owner_fix(const char* what) {
    if (::geteuid() == 0) {
        return std::string("; running as root: leave it in place and give root its own cache "
                           "(set XDG_CACHE_HOME, or sudo -H)");
    }
    return std::string("; remove it so a new ") + what + " can be created";
}
#endif

// D62: a key read back from disk must be the current user's alone. Another account's file, or
// on POSIX one that group / others may read or write (the key could be known, or swapped), is
// refused with how to recover, never silently used or replaced. POSIX also requires the key
// directory to be owned by the user and not group / world writable (anyone who can write there
// can swap the key between builds). Windows checks the key's owner (D58 sets it to the token
// user); its directory inherits %LOCALAPPDATA%'s ACL.
void check_key_directory([[maybe_unused]] const fs::path& directory) {
#ifndef _WIN32
    struct stat info{};
    if (::lstat(directory.c_str(), &info) != 0) {
        if (errno == ENOENT) {
            return; // created owner-only before the key is written
        }
        throw std::runtime_error("cannot inspect cache key directory " + directory.string() + ": " +
                                 std::strerror(errno));
    }
    if (info.st_uid != ::geteuid()) {
        throw std::runtime_error("refusing to use cache key directory " + directory.string() +
                                 ": owned by another user" + foreign_owner_fix("directory"));
    }
    if ((info.st_mode & 022) != 0) {
        throw std::runtime_error("refusing to use cache key directory " + directory.string() +
                                 ": writable by other users (mode " + octal_mode(info.st_mode) +
                                 "); make it owner-only (chmod 700) or remove it");
    }
#endif
}
OwnerCheck check_key_owner(const fs::path& key) {
#ifdef _WIN32
    // Before GetNamedSecurityInfoW: token_user() may throw, which must not leak `descriptor`.
    auto user = token_user();
    PSID owner = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    const DWORD status =
        GetNamedSecurityInfoW(key.c_str(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &owner,
                              nullptr, nullptr, nullptr, &descriptor);
    if (status == ERROR_FILE_NOT_FOUND) {
        return OwnerCheck::Missing;
    }
    // Like the read in read_key: a key being replaced (delete pending, or held without
    // FILE_SHARE_DELETE by the replacing process) cannot be opened for a moment.
    if (status == ERROR_ACCESS_DENIED || status == ERROR_SHARING_VIOLATION) {
        return OwnerCheck::Busy;
    }
    if (status != ERROR_SUCCESS) {
        throw std::runtime_error("cannot read the owner of cache key " + key.string() + " (error " +
                                 std::to_string(status) + ")");
    }
    const bool mine = owner != nullptr && EqualSid(owner, user_sid(user));
    LocalFree(descriptor);
    if (!mine) {
        throw std::runtime_error("refusing to use cache key " + key.string() +
                                 ": owned by another account; remove it so a new key can be "
                                 "created");
    }
    return OwnerCheck::Mine;
#else
    struct stat info{};
    if (::lstat(key.c_str(), &info) != 0) {
        if (errno == ENOENT) {
            return OwnerCheck::Missing;
        }
        throw std::runtime_error("cannot inspect cache key " + key.string() + ": " +
                                 std::strerror(errno));
    }
    if (info.st_uid != ::geteuid()) {
        throw std::runtime_error("refusing to use cache key " + key.string() +
                                 ": owned by another user" + foreign_owner_fix("key"));
    }
    if ((info.st_mode & 077) != 0) {
        throw std::runtime_error("refusing to use cache key " + key.string() +
                                 ": readable or writable by other users (mode " +
                                 octal_mode(info.st_mode) +
                                 "); remove it so a new key can be created");
    }
    return OwnerCheck::Mine;
#endif
}

#ifdef _WIN32
// SDDL for the key file: owner = the process token's user, one protected ACE (full access) for
// that user (D58).
std::wstring key_file_sddl() {
    auto user = token_user();
    LPWSTR text = nullptr;
    if (!ConvertSidToStringSidW(user_sid(user), &text)) {
        throw std::runtime_error("cannot format the user SID for the cache key");
    }
    const std::wstring sid = text;
    LocalFree(text);
    return L"O:" + sid + L"D:P(A;;FA;;;" + sid + L")";
}
#endif

// Writes `key` to a new file at `path` (which must not exist), readable and writable by its owner
// only, flushed to disk before returning.
void write_new_key_file(const fs::path& path, const Digest& key) {
#ifdef _WIN32
    // Protected DACL with one ACE: full access for the current user's SID (POSIX 0600), nothing
    // inherited. Owner and ACE name the token user explicitly: with OWNER RIGHTS (OW) an elevated
    // admin token owns the file as BUILTIN\Administrators, and a later non-elevated run of the
    // same user could not open the key.
    const std::wstring sddl = key_file_sddl();
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1,
                                                              &descriptor, nullptr)) {
        throw std::runtime_error("cannot build the cache key security descriptor");
    }
    SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor, FALSE};
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, &attributes, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    LocalFree(descriptor);
    if (file == INVALID_HANDLE_VALUE) {
        throw std::runtime_error("cannot create " + path.string());
    }
    DWORD written = 0;
    const bool ok =
        WriteFile(file, key.data(), static_cast<DWORD>(key.size()), &written, nullptr) &&
        written == key.size() && FlushFileBuffers(file);
    CloseHandle(file);
    if (!ok) {
        throw std::runtime_error("cannot write " + path.string());
    }
#else
    const int file =
        ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (file < 0) {
        throw std::runtime_error("cannot create " + path.string() + ": " + std::strerror(errno));
    }
    size_t done = 0;
    bool ok = true;
    while (ok && done < key.size()) {
        const ssize_t wrote = ::write(file, key.data() + done, key.size() - done);
        if (wrote < 0 && errno == EINTR) {
            continue;
        }
        ok = wrote > 0;
        done += ok ? static_cast<size_t>(wrote) : 0;
    }
    ok = ok && ::fsync(file) == 0;
    ok = ::close(file) == 0 && ok;
    if (!ok) {
        throw std::runtime_error("cannot write " + path.string());
    }
#endif
}

enum class Published { Done, Lost, Denied };
// Moves `temp` to `target`. `replace` = overwrite an existing (wrong-size) file; otherwise an
// existing target means another process published first (Lost). Windows refuses to replace a file
// another process has open, but also one it may never replace (read-only, denied by its ACL):
// Denied (error in `denied`); the caller re-reads and retries; only a denial that lasts to its
// last round is an error (D62).
Published publish(const fs::path& temp, const fs::path& target, bool replace,
                  [[maybe_unused]] unsigned long& denied) {
#ifdef _WIN32
    const DWORD flags = MOVEFILE_WRITE_THROUGH | (replace ? MOVEFILE_REPLACE_EXISTING : 0);
    if (MoveFileExW(temp.c_str(), target.c_str(), flags)) {
        return Published::Done;
    }
    const DWORD error = GetLastError();
    if (error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS) {
        return Published::Lost;
    }
    if (error == ERROR_ACCESS_DENIED || error == ERROR_SHARING_VIOLATION) {
        denied = error;
        return Published::Denied;
    }
    throw std::runtime_error("cannot publish cache key " + target.string() + " (error " +
                             std::to_string(error) + ")");
#else
    if (!replace) {
        // link() never replaces: EEXIST = a concurrent creator won.
        if (::link(temp.c_str(), target.c_str()) == 0) {
            return Published::Done;
        }
        if (errno == EEXIST) {
            return Published::Lost;
        }
        // File systems without hard links: fall back to rename (last writer wins; every
        // creator re-reads, so all of them continue with the key on disk).
    }
    if (::rename(temp.c_str(), target.c_str()) != 0) {
        throw std::runtime_error("cannot publish cache key " + target.string() + ": " +
                                 std::strerror(errno));
    }
    return Published::Done;
#endif
}

std::string temp_suffix() {
    std::array<unsigned char, 8> nonce{};
    random_bytes(nonce.data(), nonce.size());
    std::string text = ".tmp-";
#ifdef _WIN32
    text += std::to_string(_getpid());
#else
    text += std::to_string(::getpid());
#endif
    text += '-';
    for (auto byte : nonce) {
        static constexpr char digits[] = "0123456789abcdef";
        text += digits[byte >> 4];
        text += digits[byte & 15];
    }
    return text;
}
} // namespace

fs::path cache_secret_path() {
    auto location = secret_location();
    return location.base / location.relative;
}

Digest cache_secret() {
    const auto location = secret_location();
    const auto path = location.base / location.relative;
    // Bounded: each round either returns or publishes / loses to another creator; only a
    // pathological stream of concurrent rewrites exhausts it.
    constexpr int attempts = 16;
    unsigned long denied = 0; // error of the last round's denied replace, 0 = not denied (D62)
    bool busy = false;        // the last round could not open the key (D63)
    for (int attempt = 0; attempt < attempts; ++attempt) {
        // Checked every round: a link planted between rounds is refused, not followed.
        require_no_links(location.base, location.relative, "cache key");
        Digest key{};
        const auto state = read_key(path, key);
        if (state == KeyState::Valid) {
            return key;
        }
        busy = state == KeyState::Busy;
        if (busy) {
            denied = 0;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }
        if (state == KeyState::Missing) {
            std::error_code error;
            fs::create_directories(location.base, error);
            if (error) {
                throw std::runtime_error("cannot create " + location.base.string() + ": " +
                                         error.message());
            }
            create_owner_directory(path.parent_path());
            require_no_links(location.base, location.relative, "cache key");
            // An existing directory (mkdir EEXIST) keeps whatever mode it had.
            check_key_directory(path.parent_path());
        }
        random_bytes(key.data(), key.size());
        auto temp = path;
        temp += temp_suffix();
        Published result = Published::Lost;
        denied = 0;
        try {
            write_new_key_file(temp, key);
            result = publish(temp, path, state == KeyState::WrongSize, denied);
        } catch (...) {
            std::error_code ignored;
            fs::remove(temp, ignored);
            throw;
        }
        std::error_code ignored;
        fs::remove(temp, ignored); // still there after link() or a lost race
        // D62: a denied replace is a lost race (a reader holds the old key open without
        // FILE_SHARE_DELETE, or another process is publishing): retried like any lost race. Only
        // a denial that lasts to the last round is reported as one (read-only file, ACL).
        if (result != Published::Done) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        // Re-read: the key every process continues with is the one on disk.
    }
    if (busy) {
        throw std::runtime_error("cannot read cache key " + path.string());
    }
    if (denied != 0) {
        throw std::runtime_error("cannot replace cache key " + path.string() +
                                 ": access denied (error " + std::to_string(denied) +
                                 "); remove it so a new key can be created");
    }
    throw std::runtime_error("cannot create cache key " + path.string() +
                             ": it keeps changing (concurrent writers?)");
}

} // namespace crux
