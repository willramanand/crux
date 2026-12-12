// BLAKE3 + cache secret + deep interface hash checks (fast-builds P1c 14a). Driven by
// tests/test_hash.py, one mode per invocation:
//   vectors <test_vectors.json>   every vendored vector: hash, keyed_hash, derive_key (extended
//                                 output via the C API; 32-byte output via Hasher, one-shot and
//                                 streamed in several chunkings)
//   stream <scratch dir>          streaming == one-shot at 1023 / 1024 / 1025 bytes for every split
//                                 point; file_fingerprint == fingerprint
//   secret <scratch dir>          create / reuse / regenerate / refusals / concurrent creation
//   refused <key file>            cache_secret must refuse the (linked) location
//   deep <entry.cx>               one line per unit: `<module> <deep hash> <import>,...`; then
//                                 index independence + cycle refusal (`ok ...` lines)
//   manifest <scratch dir>        D40 manifest format / bounds / MAC, retention (D60), object
//                                 store get / put guards (P1c 14b)
// Prints "ok ..." and exits 0, or prints the failure and exits 1.
#include "hash.hpp"

#include "build_cache.hpp"
#include "codegen/fast_x64.hpp"
#include "codegen/link.hpp"
#include "codegen/pool.hpp"
#include "codegen/reachability.hpp"
#include "compiler_identity.hpp"
#include "config.hpp"
#include "crux.hpp"
#include "daemon.hpp"
#include "daemon_cache.hpp"
#include "noop.hpp"
#include "stack.hpp"
#include "std_snapshot.hpp"
#include "stdlib_cache.hpp"
#include "summary.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <future>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// windows.h first: these use its types.
#include <aclapi.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif
#ifdef __linux__
#include <sched.h>
#endif

namespace {
namespace fs = std::filesystem;
using namespace crux;

void require(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

std::string pattern(size_t size) {
    std::string out(size, '\0');
    for (size_t i = 0; i < size; ++i) {
        out[i] = static_cast<char>(i % 251);
    }
    return out;
}

std::string bytes_hex(const unsigned char* data, size_t size) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    for (size_t i = 0; i < size; ++i) {
        out += digits[data[i] >> 4];
        out += digits[data[i] & 15];
    }
    return out;
}

// Minimal scanner for the fixed upstream test_vectors.json layout: string / integer values by key,
// in document order.
struct Scanner {
    std::string text;
    size_t at = 0;
    bool next_key(const std::string& key) {
        const auto found = text.find('"' + key + "\":", at);
        if (found == std::string::npos) {
            return false;
        }
        at = found + key.size() + 3;
        return true;
    }
    std::string string_value(const std::string& key) {
        require(next_key(key), "vectors: missing " + key);
        const auto open = text.find('"', at);
        const auto close = text.find('"', open + 1);
        require(open != std::string::npos && close != std::string::npos, "vectors: bad " + key);
        at = close + 1;
        return text.substr(open + 1, close - open - 1);
    }
    size_t integer_value() {
        while (at < text.size() && text[at] == ' ') {
            ++at;
        }
        size_t value = 0, digits = 0;
        for (; at < text.size() && text[at] >= '0' && text[at] <= '9'; ++at, ++digits) {
            value = value * 10 + static_cast<size_t>(text[at] - '0');
        }
        require(digits > 0, "vectors: bad input_len");
        return value;
    }
};

std::string extended(blake3_hasher& hasher, const std::string& input, size_t out_size) {
    blake3_hasher_update(&hasher, input.data(), input.size());
    std::vector<unsigned char> out(out_size);
    blake3_hasher_finalize(&hasher, out.data(), out.size());
    return bytes_hex(out.data(), out.size());
}

Digest key_from(const std::string& text) {
    require(text.size() == hash_size, "vectors: key must be 32 bytes");
    Digest key{};
    std::memcpy(key.data(), text.data(), key.size());
    return key;
}

int vectors(const fs::path& file) {
    Scanner scan{read_file(file), 0};
    const auto key = key_from(scan.string_value("key"));
    const auto context = scan.string_value("context_string");
    size_t cases = 0;
    while (scan.next_key("input_len")) {
        const auto length = scan.integer_value();
        const auto expect_hash = scan.string_value("hash");
        const auto expect_keyed = scan.string_value("keyed_hash");
        const auto expect_derive = scan.string_value("derive_key");
        const auto input = pattern(length);
        const auto where = " (input_len " + std::to_string(length) + ")";
        blake3_hasher raw;
        blake3_hasher_init(&raw);
        require(extended(raw, input, expect_hash.size() / 2) == expect_hash, "hash" + where);
        blake3_hasher_init_keyed(&raw, key.data());
        require(extended(raw, input, expect_keyed.size() / 2) == expect_keyed,
                "keyed_hash" + where);
        blake3_hasher_init_derive_key(&raw, context.c_str());
        require(extended(raw, input, expect_derive.size() / 2) == expect_derive,
                "derive_key" + where);
        // The 32-byte API: default-length output is the extended output's prefix.
        require(hash_hex(input) == expect_hash.substr(0, 64), "hash_hex" + where);
        require(to_hex(hash_bytes(input)) == expect_hash.substr(0, 64), "hash_bytes" + where);
        require(fingerprint(input) == expect_hash.substr(0, 64), "fingerprint" + where);
        require(to_hex(keyed_hash(key, input)) == expect_keyed.substr(0, 64), "keyed" + where);
        for (size_t chunk : {size_t{1}, size_t{7}, size_t{64}, size_t{1023}, size_t{4096}}) {
            Hasher plain, keyed(key);
            for (size_t at = 0; at < input.size(); at += chunk) {
                const auto piece = std::string_view(input).substr(at, chunk);
                plain.update(piece);
                keyed.update(piece);
            }
            require(plain.hex_digest() == expect_hash.substr(0, 64), "streamed hash" + where);
            require(keyed.hex_digest() == expect_keyed.substr(0, 64), "streamed keyed" + where);
        }
        ++cases;
    }
    require(cases >= 30, "vectors: expected the full upstream case list");
    std::cout << "ok vectors " << cases << " cases (hash, keyed_hash, derive_key)\n";
    return 0;
}

int stream(const fs::path& scratch) {
    size_t checks = 0;
    const Digest key = hash_bytes("stream test key");
    for (size_t length : {size_t{1023}, size_t{1024}, size_t{1025}}) {
        const auto input = pattern(length);
        const auto plain = hash_bytes(input);
        const auto keyed = keyed_hash(key, input);
        // Every two-piece split, plus one byte at a time.
        for (size_t split = 0; split <= length; ++split) {
            const auto view = std::string_view(input);
            require(Hasher().update(view.substr(0, split)).update(view.substr(split)).digest() ==
                        plain,
                    "split " + std::to_string(split) + " of " + std::to_string(length));
            require(Hasher(key).update(view.substr(0, split)).update(view.substr(split)).digest() ==
                        keyed,
                    "keyed split " + std::to_string(split) + " of " + std::to_string(length));
            checks += 2;
        }
        Hasher bytewise;
        for (char c : input) {
            bytewise.update(&c, 1);
        }
        require(bytewise.digest() == plain, "byte-wise " + std::to_string(length));
        // digest() does not consume: more input continues the same stream.
        Hasher partial;
        partial.update(std::string_view(input).substr(0, length / 2));
        (void)partial.digest();
        partial.update(std::string_view(input).substr(length / 2));
        require(partial.digest() == plain, "digest() must not consume " + std::to_string(length));
        checks += 2;
    }
    // file_fingerprint streams 64 KiB buffers: cross a buffer boundary.
    fs::create_directories(scratch);
    const auto file = scratch / "stream.bin";
    const auto big = pattern((size_t{1} << 16) * 2 + 1025);
    {
        std::ofstream out(file, std::ios::binary);
        out.write(big.data(), static_cast<std::streamsize>(big.size()));
    }
    require(file_fingerprint(file) == fingerprint(big), "file_fingerprint != fingerprint");
    require(fingerprint(big).size() == 64, "fingerprint must be 64 hex digits");
    std::cout << "ok stream " << checks + 2 << " checks\n";
    return 0;
}

void set_secret_file(const fs::path& path) {
#ifdef _WIN32
    require(_putenv_s("CRUX_INTERNAL_CACHE_SECRET_FILE", path.string().c_str()) == 0, "putenv");
#else
    require(::setenv("CRUX_INTERNAL_CACHE_SECRET_FILE", path.c_str(), 1) == 0, "setenv");
#endif
}

std::string file_bytes(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void write_bytes(const fs::path& path, const std::string& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

bool refuses(const std::string& needle) {
    try {
        (void)cache_secret();
    } catch (const std::runtime_error& error) {
        if (std::string(error.what()).find(needle) != std::string::npos) {
            return true;
        }
        std::cout << "unexpected error: " << error.what() << '\n';
    }
    return false;
}

std::string as_bytes(const Digest& key) {
    return {reinterpret_cast<const char*>(key.data()), key.size()};
}

#ifdef _WIN32
// D58 on Windows: the key file is owned by the current user and its DACL is protected (nothing
// inherited) with exactly one allowed ACE, for that user, granting full access.
void require_owner_only(const fs::path& path, const std::string& what) {
    HANDLE token = nullptr;
    require(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) != 0, "open token");
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::vector<unsigned char> buffer(size);
    const bool have_user =
        size != 0 && GetTokenInformation(token, TokenUser, buffer.data(), size, &size);
    CloseHandle(token);
    require(have_user, "read token user");
    PSID user = reinterpret_cast<TOKEN_USER*>(buffer.data())->User.Sid;

    PSID owner = nullptr;
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    require(GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT,
                                  OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner,
                                  nullptr, &dacl, nullptr, &descriptor) == ERROR_SUCCESS,
            what + ": cannot read the security descriptor");
    std::unique_ptr<void, decltype(&LocalFree)> guard(descriptor, &LocalFree);
    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD revision = 0;
    require(GetSecurityDescriptorControl(descriptor, &control, &revision) != 0,
            what + ": cannot read the descriptor control");
    require((control & SE_DACL_PROTECTED) != 0, what + ": DACL must be protected (no inheritance)");
    require(owner != nullptr && EqualSid(owner, user), what + ": owner must be the current user");
    require(dacl != nullptr && dacl->AceCount == 1, what + ": DACL must hold exactly one ACE");
    void* raw_ace = nullptr;
    require(GetAce(dacl, 0, &raw_ace) != 0, what + ": cannot read the ACE");
    const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(raw_ace);
    require(ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE, what + ": ACE must be an allow ACE");
    require((ace->Header.AceFlags & INHERITED_ACE) == 0, what + ": ACE must not be inherited");
    require(EqualSid(const_cast<DWORD*>(&ace->SidStart), user),
            what + ": ACE must be for the current user");
    require((ace->Mask & FILE_ALL_ACCESS) == FILE_ALL_ACCESS,
            what + ": ACE must grant full access");
}
#endif

// D62: a key (or POSIX key directory) another account owns or may read / write is refused, never
// used; on Windows a replace that stays denied (read-only key) is an error, not 16 retries.
int secret_reuse_checks(const fs::path& scratch) {
    const auto dir = scratch / "reuse";
    const auto key_file = dir / "cache-key";
    set_secret_file(key_file);
    const auto key = cache_secret();
    size_t checks = 0;
#ifndef _WIN32
    for (const mode_t mode : std::initializer_list<mode_t>{0644, 0640, 0604, 0620, 0602}) {
        require(::chmod(key_file.c_str(), mode) == 0, "chmod key");
        require(refuses("readable or writable by other users"),
                "key mode " + std::to_string(mode) + " must be refused");
        require(file_bytes(key_file) == as_bytes(key), "a refused key is left in place");
        ++checks;
    }
    require(::chmod(key_file.c_str(), 0600) == 0 && cache_secret() == key, "0600 key reused");
    for (const mode_t mode : std::initializer_list<mode_t>{0770, 0707, 0730}) {
        require(::chmod(dir.c_str(), mode) == 0, "chmod dir");
        require(refuses("writable by other users"),
                "directory mode " + std::to_string(mode) + " must be refused");
        ++checks;
    }
    // Read-only for others is fine: they cannot swap the key (it stays 0600).
    require(::chmod(dir.c_str(), 0755) == 0 && cache_secret() == key, "0755 directory reused");
    require(::chmod(dir.c_str(), 0700) == 0, "chmod dir back");
    // A pre-existing group-writable directory is refused before a key is created in it.
    const auto shared = scratch / "shared";
    fs::create_directories(shared);
    require(::chmod(shared.c_str(), 0775) == 0, "chmod shared");
    set_secret_file(shared / "cache-key");
    require(refuses("writable by other users") && !fs::exists(shared / "cache-key"),
            "no key is created in a group-writable directory");
    ++checks;
    if (::geteuid() == 0) {
        // Root can plant another user's key: refused by owner.
        set_secret_file(key_file);
        require(::chown(key_file.c_str(), 1, 1) == 0, "chown key");
        require(refuses("owned by another user"), "a key owned by another user must be refused");
        // sudo keeping HOME: root must not be told to remove the user's key (D62).
        std::string message;
        try {
            (void)cache_secret();
        } catch (const std::runtime_error& error) {
            message = error.what();
        }
        require(message.find("XDG_CACHE_HOME") != std::string::npos &&
                    message.find("remove it") == std::string::npos,
                "root is pointed at a cache of its own, not at removing the key: " + message);
        require(::chown(key_file.c_str(), 0, 0) == 0, "chown key back");
        ++checks;
    }
#else
    // Lasting denial: a wrong-size key that may not be replaced (read-only).
    const auto locked = scratch / "locked" / "cache-key";
    fs::create_directories(locked.parent_path());
    write_bytes(locked, "short");
    require(SetFileAttributesW(locked.c_str(), FILE_ATTRIBUTE_READONLY) != 0, "set read-only");
    set_secret_file(locked);
    const auto started = std::chrono::steady_clock::now();
    const bool denied = refuses("access denied");
    const auto elapsed = std::chrono::steady_clock::now() - started;
    require(SetFileAttributesW(locked.c_str(), FILE_ATTRIBUTE_NORMAL) != 0, "clear read-only");
    require(denied, "a read-only wrong-size key must fail with access denied");
    require(elapsed < std::chrono::seconds(5), "a lasting denial must not be retried for long");
    require(file_bytes(locked) == "short", "the denied key is left in place");
    ++checks;
    // Owner: hand the key to BUILTIN\Administrators. Only an elevated token may (SE_GROUP_OWNER);
    // otherwise this check is reported as skipped.
    BYTE admins[SECURITY_MAX_SID_SIZE];
    DWORD admins_size = sizeof(admins);
    require(CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, admins, &admins_size) != 0,
            "administrators SID");
    std::wstring wide = key_file.wstring();
    if (SetNamedSecurityInfoW(wide.data(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, admins,
                              nullptr, nullptr, nullptr) == ERROR_SUCCESS) {
        set_secret_file(key_file);
        require(refuses("owned by another account"), "a key owned by another account");
        require(file_bytes(key_file) == as_bytes(key), "a refused key is left in place");
        ++checks;
    } else {
        std::cout << "skip secret owner (not elevated: cannot plant another owner)\n";
    }
#endif
    std::cout << "ok secret reuse checks " << checks << '\n';
    return 0;
}

int secret(const fs::path& scratch) {
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    // Create: neither the key nor its directory exists.
    const auto dir = scratch / "cache";
    const auto key_file = dir / "cache-key";
    set_secret_file(key_file);
    require(cache_secret_path() == key_file, "cache_secret_path must honour the override");
    const auto created = cache_secret();
    require(file_bytes(key_file) == as_bytes(created), "create: file must hold the returned key");
    require(created != Digest{}, "create: key must not be all zero");
#ifndef _WIN32
    struct stat info{};
    require(::stat(key_file.c_str(), &info) == 0 && (info.st_mode & 0777) == 0600,
            "create: key file mode must be 0600");
    require(::stat(dir.c_str(), &info) == 0 && (info.st_mode & 0777) == 0700,
            "create: key directory mode must be 0700");
#else
    require_owner_only(key_file, "create");
#endif
    // Reuse: same key, file untouched.
    const auto mtime = fs::last_write_time(key_file);
    require(cache_secret() == created, "reuse: key must be read back");
    require(fs::last_write_time(key_file) == mtime, "reuse: key file must not be rewritten");
    // Regenerate: any size other than 32 bytes is replaced by a fresh key.
    for (size_t size : {size_t{0}, size_t{31}, size_t{33}, size_t{4096}}) {
        const std::string wrong(size, 'x');
        write_bytes(key_file, wrong);
        const auto fresh = cache_secret();
        require(file_bytes(key_file) == as_bytes(fresh),
                "regenerate: file must hold the new key (size " + std::to_string(size) + ")");
        require(fresh != created, "regenerate: wrong-size file must yield a new key");
#ifdef _WIN32
        require_owner_only(key_file, "regenerate");
#endif
    }
    // No temp files left behind.
    size_t entries = 0;
    for (const auto& entry : fs::directory_iterator(dir)) {
        (void)entry;
        ++entries;
    }
    require(entries == 1, "temp files must not be left next to the key");
    // A directory at the key path is refused, not replaced.
    const auto odd = scratch / "odd" / "cache-key";
    fs::create_directories(odd);
    set_secret_file(odd);
    require(refuses("not a regular file"), "a directory at the key path must be refused");
    // The override must be absolute.
    set_secret_file("relative/cache-key");
    require(refuses("absolute"), "a relative override must be refused");
    // 8 threads racing for the key; returns each thread's key.
    const auto run_race = [](const fs::path& race, const std::string& label) {
        set_secret_file(race);
        std::vector<Digest> results(8);
        std::vector<std::string> errors(results.size());
        {
            std::vector<std::thread> threads;
            threads.reserve(results.size());
            for (size_t i = 0; i < results.size(); ++i) {
                threads.emplace_back([&, i] {
                    try {
                        results[i] = cache_secret();
                    } catch (const std::exception& error) {
                        errors[i] = error.what();
                    }
                });
            }
            for (auto& thread : threads) {
                thread.join();
            }
        }
        for (const auto& error : errors) {
            require(error.empty(), std::string(label).append(": ").append(error));
        }
        return results;
    };
    // Missing key: creation is create-new (first publisher wins), so every creator returns the
    // key on disk.
    const auto race = scratch / "race" / "cache-key";
    for (const auto& result : run_race(race, "race")) {
        require(as_bytes(result) == file_bytes(race),
                "race: every creator returns the key on disk");
    }
    // Wrong-size key: a replace is not compare-and-swap (D63), so racers may return different
    // keys (a divergent one costs one rebuild: its MACs fail later). Concurrent readers can also
    // make a Windows replace fail for a moment: a lost race, never "access denied" (D62).
    const auto wrong_race = scratch / "race-wrong" / "cache-key";
    set_secret_file(wrong_race);
    (void)cache_secret(); // creates the owner-only directory and a key
    write_bytes(wrong_race, "short");
    const auto results = run_race(wrong_race, "race from a wrong-size key");
    const auto on_disk = file_bytes(wrong_race);
    require(on_disk.size() == 32, "race from a wrong-size key: a 32-byte key on disk");
    bool returned = false;
    for (const auto& result : results) {
        // Digest is a fixed-size array: what can go wrong is a racer returning the zero digest
        // its slot starts with (no key read or generated), never a short key.
        require(result != Digest{}, "race from a wrong-size key: every racer returns a key");
        returned = returned || as_bytes(result) == on_disk;
    }
    require(returned, "race from a wrong-size key: the key on disk is one a racer returned");
    require(as_bytes(cache_secret()) == on_disk && as_bytes(cache_secret()) == on_disk,
            "race from a wrong-size key: later calls return the key on disk");
    std::cout << "ok secret create/reuse/regenerate/refuse/race\n";
    return secret_reuse_checks(scratch);
}

int refused(const fs::path& key_file) {
    set_secret_file(key_file);
    require(refuses("symbolic link or junction"), "a linked key location must be refused");
    std::cout << "ok refused\n";
    return 0;
}

std::map<std::string, std::string> deep_by_name(const Program& program) {
    program.deep_interface_hashes.reset();
    std::map<std::string, std::string> hashes;
    for (size_t i = 0; i < program.units.size(); ++i) {
        hashes[program.units[i]->module.name] = deep_interface_hash(program, i);
    }
    return hashes;
}
// Unit indices are load order: adding or removing an unrelated module shifts them. Swapping two
// imports of one unit (indices remapped everywhere) must keep every deep hash (P1c 14b: imports
// fold in module order, not index order).
void index_independent(Program& program) {
    const auto before = deep_by_name(program);
    size_t importer = program.units.size();
    for (size_t i = 0; i < program.units.size() && importer == program.units.size(); ++i) {
        if (deep_import_order(program, i).size() >= 2) {
            importer = i;
        }
    }
    require(importer < program.units.size(), "index: no unit with two imports");
    const auto imports = deep_import_order(program, importer);
    const size_t a = std::min(imports[0], imports[1]), b = std::max(imports[0], imports[1]);
    std::swap(program.units[a], program.units[b]);
    const auto remap = [&](size_t index) { return index == a ? b : index == b ? a : index; };
    for (auto& unit : program.units) {
        for (auto& [name, index] : unit->imports) {
            (void)name;
            index = remap(index);
        }
        for (auto& [name, index] : unit->import_paths) {
            (void)name;
            index = remap(index);
        }
    }
    require(deep_by_name(program) == before, "deep hashes must not depend on unit indices");
    std::cout << "ok deep index: swapped units " << a << " / " << b << ", " << before.size()
              << " hashes kept\n";
}
// A cycle (load_program rejects them before any hash) throws instead of looping forever.
void cycle_refused(Program& program) {
    for (size_t i = 0; i < program.units.size(); ++i) {
        const auto imports = deep_import_order(program, i);
        if (imports.empty()) {
            continue;
        }
        program.units[imports[0]]->imports["crux_cycle_test"] = i;
        program.deep_interface_hashes.reset();
        bool refused = false;
        try {
            (void)deep_interface_hash(program, i);
        } catch (const std::logic_error& error) {
            refused = std::string(error.what()).find("import cycle") != std::string::npos;
        }
        require(refused, "an import cycle must throw");
        program.units[imports[0]]->imports.erase("crux_cycle_test");
        program.deep_interface_hashes.reset();
        std::cout << "ok deep cycle refused\n";
        return;
    }
    require(false, "cycle: no unit with an import");
}

// D40 manifest + object store (P1c 14b). 14c widens these into the audit's per-row tests.
Digest test_key(unsigned char seed) {
    Digest key{};
    for (size_t i = 0; i < key.size(); ++i) {
        key[i] = static_cast<unsigned char>(seed + i * 7);
    }
    return key;
}
// A body MAC'd under `secret` exactly as format_manifest does, so grammar checks run past the MAC.
std::string signed_manifest(const Digest& secret, const std::string& body) {
    Hasher mac(secret);
    mac.update("crux-cgu-manifest-mac-1\n").update(body);
    return "crux-cgu-manifest 4\nmac " + mac.hex_digest() + '\n' + body;
}
void manifest_format(const Digest& secret) {
    Manifest written;
    for (unsigned char i = 0; i < 3; ++i) {
        written.cgus.push_back(
            {test_key(i), test_key(static_cast<unsigned char>(100 + i)), uint64_t{1000} + i});
    }
    written.cgus.push_back({test_key(50), test_key(51), object_size_limit});
    written.cgus.push_back({test_key(60), test_key(61), 0});
    written.executable = test_key(200);
    const auto text = format_manifest(secret, written).value();
    const auto read = parse_manifest(secret, text);
    require(read && read->cgus.size() == written.cgus.size(), "manifest round trip");
    for (size_t i = 0; i < written.cgus.size(); ++i) {
        require(read->cgus[i].key == written.cgus[i].key &&
                    read->cgus[i].digest == written.cgus[i].digest &&
                    read->cgus[i].size == written.cgus[i].size,
                "manifest entry round trip");
    }
    require(read->executable == written.executable, "manifest exe round trip");
    require(parse_manifest(secret, signed_manifest(secret, "exe " + to_hex(test_key(9)) + "\n"))
                .has_value(),
            "a manifest without CGUs is valid");
    require(!parse_manifest(test_key(77), text), "another secret's manifest must be refused");
    // Every single-byte change (MAC, header or body) is refused.
    for (size_t at = 0; at < text.size(); ++at) {
        auto damaged = text;
        damaged[at] = static_cast<char>(damaged[at] ^ 0x01);
        require(!parse_manifest(secret, damaged), "flipped byte " + std::to_string(at));
    }
    require(!parse_manifest(secret, text + "x"), "trailing byte");
    require(!parse_manifest(secret, text.substr(0, text.size() - 1)), "truncated");
    require(!parse_manifest(secret, ""), "empty");
    const auto key = to_hex(test_key(1)), digest = to_hex(test_key(2));
    const auto exe = "exe " + to_hex(test_key(3)) + "\n";
    const auto line = [&](const std::string& k, const std::string& d, const std::string& size) {
        return "cgu " + k + ' ' + d + ' ' + size + '\n';
    };
    std::string upper = key;
    upper[0] = 'A';
    // Correctly MAC'd, grammatically wrong: refused after authentication.
    const std::vector<std::pair<std::string, std::string>> grammar{
        {"upper-case hex", line(upper, digest, "1") + exe},
        {"short key", line(key.substr(1), digest, "1") + exe},
        {"leading zero", line(key, digest, "01") + exe},
        {"size over 2^40", line(key, digest, std::to_string(object_size_limit + 1)) + exe},
        {"negative size", line(key, digest, "-1") + exe},
        {"empty size", line(key, digest, "") + exe},
        {"duplicate key", line(key, digest, "1") + line(key, to_hex(test_key(4)), "2") + exe},
        {"missing exe", line(key, digest, "1")},
        {"cgu after exe", exe + line(key, digest, "1")},
        {"path in a field", line("../" + key.substr(3), digest, "1") + exe},
        {"blank line", line(key, digest, "1") + "\n" + exe},
        {"carriage return", "cgu " + key + ' ' + digest + " 1\r\n" + exe},
        {"unknown record", "obj " + key + "\n" + exe},
        {"no final newline", exe.substr(0, exe.size() - 1)},
    };
    for (const auto& [name, body] : grammar) {
        require(!parse_manifest(secret, signed_manifest(secret, body)), "grammar: " + name);
    }
    // Over the read bound: refused before the MAC is computed.
    std::string padded = text;
    padded.resize(manifest_size_bound(manifest_entry_limit) + 1, 'x');
    require(!parse_manifest(secret, padded), "oversized manifest");
    // D61: the byte bound follows the entry bound the reader passes.
    require(parse_manifest(secret, text, 5) && !parse_manifest(secret, text, 4),
            "entry bound: 5 entries read with a bound of 5, refused with 4");
    padded = text;
    padded.resize(manifest_size_bound(5) + 1, 'x');
    require(!parse_manifest(secret, padded, 5), "oversized for its entry bound");
    // 13 shortest entries fit the byte bound of 12: the entry count alone refuses them.
    std::string thirteen;
    for (unsigned char i = 0; i < 13; ++i) {
        thirteen += line(to_hex(test_key(static_cast<unsigned char>(120 + i))), digest, "1");
    }
    const auto counted = signed_manifest(secret, thirteen + exe);
    require(counted.size() <= manifest_size_bound(12), "13 short entries fit 12 entries' bytes");
    require(parse_manifest(secret, counted, 13) && !parse_manifest(secret, counted, 12),
            "entry bound: 13 entries refused with a bound of 12");
    require(manifest_read_entries(0) == manifest_retention_ceiling &&
                manifest_read_entries(60000) == 120000 &&
                manifest_read_entries(manifest_entry_limit / 2) == manifest_entry_limit &&
                manifest_read_entries(manifest_entry_limit + 5) == manifest_entry_limit,
            "read entries: max(2 x CGUs, ceiling), at most the entry limit");
    require(manifest_size_bound(manifest_read_entries(1)) <= size_t{16} << 20,
            "a small program reads at most 16 MiB of manifest");
    // Over the entry limit nothing is formatted (the parser would refuse it).
    Manifest huge;
    huge.cgus.resize(manifest_entry_limit + 1);
    require(!format_manifest(secret, huge), "a manifest over the entry limit is not written");
    std::cout << "ok manifest format: " << text.size() << " bytes, " << grammar.size()
              << " grammar cases\n";
}
// A copies body MAC'd under `secret` exactly as format_copies does.
std::string signed_copies(const Digest& secret, const std::string& body) {
    Hasher mac(secret);
    mac.update("crux-cgu-copies-mac-1\n").update(body);
    return "crux-cgu-copies 1\nmac " + mac.hex_digest() + '\n' + body;
}
// P2 a4 (D-P2.31): copy records only steer which key a build tries; still MAC'd + bounded.
void copies_format(const Digest& secret, const fs::path& directory) {
    const std::vector<CopyRecord> written{
        {test_key(1), {"engine.big", "engine.small"}}, {test_key(2), {}}, {test_key(3), {"x"}}};
    const auto text = format_copies(secret, written);
    const auto bound = copies_size_bound(3);
    const auto read = parse_copies(secret, text, bound);
    require(read && read->size() == written.size(), "copies round trip");
    for (size_t i = 0; i < written.size(); ++i) {
        require((*read)[i].base == written[i].base && (*read)[i].callees == written[i].callees,
                "copies record round trip");
    }
    require(parse_copies(secret, signed_copies(secret, ""), bound).has_value(),
            "no records is valid");
    require(!parse_copies(test_key(77), text, bound), "another secret's copies must be refused");
    for (size_t at = 0; at < text.size(); ++at) {
        auto damaged = text;
        damaged[at] = static_cast<char>(damaged[at] ^ 0x01);
        require(!parse_copies(secret, damaged, bound), "copies flipped byte " + std::to_string(at));
    }
    require(!parse_copies(secret, text + "x", bound), "copies trailing byte");
    require(!parse_copies(secret, text.substr(0, text.size() - 1), bound), "copies truncated");
    require(!parse_copies(secret, "", bound), "copies empty");
    require(!parse_copies(secret, text, text.size() - 1), "copies over the read bound");
    const auto base = [](unsigned char seed, const std::string& count) {
        return "base " + to_hex(test_key(seed)) + ' ' + count + '\n';
    };
    std::string upper = base(1, "0");
    upper[5] = 'A';
    const std::vector<std::pair<std::string, std::string>> grammar{
        {"duplicate base", base(1, "0") + base(1, "0")},
        {"unsorted names", base(1, "2") + "fn b\nfn a\n"},
        {"repeated name", base(1, "2") + "fn a\nfn a\n"},
        {"empty name", base(1, "1") + "fn \n"},
        {"count past the file", base(1, "3") + "fn a\n"},
        {"huge count", base(1, "18446744073709551615") + "fn a\n"},
        {"leading zero", base(1, "01") + "fn a\n"},
        {"empty count", base(1, "")},
        {"upper-case hex", upper},
        {"short base", "base " + to_hex(test_key(1)).substr(1) + " 0\n"},
        {"unknown record", "obj " + to_hex(test_key(1)) + " 0\n"},
        {"fn outside a record", "fn a\n"},
        {"no final newline", base(1, "1") + "fn a"},
        {"carriage return", base(1, "1\r") + "fn a\n"},
    };
    for (const auto& [name, body] : grammar) {
        require(!parse_copies(secret, signed_copies(secret, body), bound),
                "copies grammar: " + name);
    }
    require(copies_size_bound(0) == size_t{16} << 20 &&
                copies_size_bound(1000) == size_t{1000} << 16 &&
                copies_size_bound(std::numeric_limits<size_t>::max()) > (size_t{16} << 20),
            "copies bound: max(16 MiB, 64 KiB x CGUs), no overflow");
    // The writer keeps current records first, skips ones the grammar cannot hold, and retains
    // previous records of other bases only.
    const std::vector<CopyRecord> current{{test_key(1), {"a"}},
                                          {test_key(2), {"b", "a"}}, // unsorted: dropped
                                          {test_key(1), {"c"}}};     // repeated base: dropped
    const std::vector<CopyRecord> previous{{test_key(1), {"old"}}, {test_key(4), {"kept"}}};
    const auto next = next_copies(current, &previous, 3).value();
    require(next.size() == 2 && next[0].base == test_key(1) && next[0].callees[0] == "a" &&
                next[1].base == test_key(4),
            "next copies: current first, malformed dropped, previous of other bases kept");
    const std::vector<CopyRecord> oversized{{test_key(1), {std::string(size_t{17} << 20, 'n')}}};
    require(!next_copies(oversized, nullptr, 1), "copies over the bound are not written");
    // read_copies: a file round trips; missing, directory and oversized files are nothing.
    fs::create_directories(directory);
    const auto file = directory / "copies";
    write_bytes(file, text);
    require(read_copies(secret, file, bound).has_value(), "copies file round trip");
    require(!read_copies(secret, file, text.size() - 1), "copies file over the bound");
    require(!read_copies(secret, directory / "missing", bound), "missing copies file");
    require(!read_copies(secret, directory, bound), "copies path is a directory");
    std::cout << "ok copies format: " << text.size() << " bytes, " << grammar.size()
              << " grammar cases\n";
}
void manifest_retention_order() {
    Manifest previous;
    for (unsigned char i = 0; i < 6; ++i) {
        previous.cgus.push_back({test_key(i), test_key(i), i});
    }
    // Current: key 3 (also in previous) and a new key 9.
    const std::vector<ManifestEntry> current{{test_key(3), test_key(33), 3}, {test_key(9), {}, 9}};
    const auto next = next_manifest(current, test_key(99), &previous);
    std::vector<Digest> order;
    order.reserve(next.cgus.size());
    for (const auto& entry : next.cgus) {
        order.push_back(entry.key);
    }
    const std::vector<Digest> expected{test_key(3), test_key(9), test_key(0), test_key(1),
                                       test_key(2), test_key(4), test_key(5)};
    require(order == expected, "retention: current first, then earlier entries in order");
    require(next.cgus[0].digest == test_key(33), "retention: the current entry wins");
    Manifest many;
    for (size_t i = 0; i < 10000; ++i) {
        Digest k{};
        k[0] = static_cast<unsigned char>(i & 0xff);
        k[1] = static_cast<unsigned char>(i >> 8);
        k[2] = 1;
        many.cgus.push_back({k, k, 1});
    }
    const auto capped = next_manifest(current, test_key(99), &many);
    require(capped.cgus.size() == manifest_retention(2) && manifest_retention(2) == 4096,
            "retention: capped at 4096 for a small build");
    require(manifest_retention(30000) == 100000 && manifest_retention(size_t{1} << 40) == 100000,
            "retention ceiling");
    require(next_manifest({{test_key(1), {}, 1}, {test_key(1), {}, 2}}, {}, nullptr).cgus.size() ==
                1,
            "retention: a repeated current key is written once");
    std::cout << "ok manifest retention\n";
}
void object_store(const fs::path& directory, const Digest& secret) {
    fs::remove_all(directory);
    fs::create_directories(directory / "objects");
    fs::create_directories(directory / "staging");
    const ObjectStore store(directory / "objects", secret);
    const std::string object(5000, 'o');
    const auto digest = product_digest(secret, object);
    const auto key = test_key(42);
    const auto staged = directory / "staging" / "cgu-0.o";
    write_bytes(staged, object);
    require(!store.get(key, digest, object.size()), "store: empty store misses");
    require(store.put(key, staged, digest, object.size()) == store.path(key) && !fs::exists(staged),
            "store: put renames the staged object into the store");
    require(store.get(key, digest, object.size()), "store: get after put");
    require(store.path(key).filename() == to_hex(key) + ".o", "store: name = key hex");
    // Size guard: a grown or truncated object is refused, even when its first `size` bytes are
    // intact (an appended tail would otherwise be linked).
    write_bytes(store.path(key), object + "tail");
    require(!store.get(key, digest, object.size()), "store: appended bytes must be refused");
    write_bytes(store.path(key), object.substr(0, object.size() - 1));
    ObjectReads reads;
    require(!store.get(key, digest, object.size(), nullptr, &reads),
            "store: truncated object must be refused");
    require(!reads.digest_hit && reads.bytes_streamed == object.size() - 1,
            "store: count the truncated payload, not the expected size");
    // Digest guard: same size, one byte changed.
    auto flipped = object;
    flipped[2500] = 'x';
    write_bytes(store.path(key), flipped);
    require(!store.get(key, digest, object.size()), "store: changed content must be refused");
    require(!store.get(key, digest, object.size() + 1), "store: wrong recorded size");
    // A damaged entry is replaced by put; a verified one is kept (staged stays in place).
    write_bytes(staged, object);
    require(store.put(key, staged, digest, object.size()) == store.path(key),
            "store: put replaces a damaged entry");
    require(store.get(key, digest, object.size()), "store: replaced entry verifies");
    write_bytes(staged, object);
    require(store.put(key, staged, digest, object.size()) == staged && fs::exists(staged),
            "store: put keeps a verified entry");
    // A link at the name is a miss even when its target is the right object (symlink_status):
    // a planted link could later be pointed anywhere between verify and link.
    const auto elsewhere = directory / "elsewhere.o";
    write_bytes(elsewhere, object);
    fs::remove(store.path(key));
    std::error_code link_error;
    fs::create_symlink(elsewhere, store.path(key), link_error);
    if (!link_error) {
        require(!store.get(key, digest, object.size()), "store: a symlink at the name misses");
        fs::remove(store.path(key));
    } else {
        std::cout << "skip store symlink (" << link_error.message() << ")\n";
    }
    // Not a regular file at the name: a miss, never read through.
    fs::remove(store.path(key));
    fs::create_directories(store.path(key));
    require(!store.get(key, digest, object.size()), "store: a directory at the name misses");
    require(store.put(key, staged, digest, object.size()) == staged,
            "store: put over a directory leaves the object staged");
    fs::remove_all(directory);
    std::cout << "ok object store\n";
}
// P1c 15: the input manifest MAC'd under `secret` exactly as format_input_manifest does.
std::string signed_input(const Digest& secret, const std::string& body) {
    Hasher mac(secret);
    mac.update("crux-input-manifest-mac-1\n").update(body);
    return "crux-input-manifest 1\nmac " + mac.hex_digest() + '\n' + body;
}
InputManifest sample_input() {
    InputManifest m;
    m.context = test_key(1);
    m.output = "C:/out dir/app.exe";
    m.cgu_manifest = test_key(2);
    m.cgu_count = 7;
    m.executable = test_key(3);
    m.files.push_back({"main.cx", 120, test_key(4)});
    m.files.push_back({std::string("dir/with\nnewline 3:x.cx"), 0, test_key(5)});
    m.files.push_back({"big.cx", object_size_limit, test_key(6)});
    m.probes.push_back({InputProbe::Exists, "dep.crn", "", "0"});
    m.probes.push_back({InputProbe::Canonical, "a/../b.cx", "", "C:/b.cx"});
    m.probes.push_back({InputProbe::Equivalent, "x", "y", "1"});
    m.probes.push_back({InputProbe::WeaklyCanonical, "", "", "!"});
    return m;
}
void input_manifest_format(const Digest& secret, const fs::path& directory) {
    const auto written = sample_input();
    const auto bound = input_manifest_size_bound();
    const auto text = format_input_manifest(secret, written, bound).value();
    const auto read = parse_input_manifest(secret, text, bound);
    require(read && read->context == written.context && read->output == written.output &&
                read->cgu_manifest == written.cgu_manifest &&
                read->cgu_count == written.cgu_count && read->executable == written.executable,
            "input manifest header round trip");
    require(read->files.size() == written.files.size() && read->probes == written.probes,
            "input manifest records round trip");
    for (size_t i = 0; i < written.files.size(); ++i) {
        require(read->files[i].path == written.files[i].path &&
                    read->files[i].size == written.files[i].size &&
                    read->files[i].digest == written.files[i].digest,
                "input file round trip (length-prefixed paths carry any byte)");
    }
    require(!parse_input_manifest(test_key(77), text, bound),
            "another secret's input manifest must be refused");
    for (size_t at = 0; at < text.size(); ++at) {
        auto damaged = text;
        damaged[at] = static_cast<char>(damaged[at] ^ 0x01);
        require(!parse_input_manifest(secret, damaged, bound),
                "input manifest flipped byte " + std::to_string(at));
    }
    require(!parse_input_manifest(secret, text + "x", bound), "input: trailing byte");
    require(!parse_input_manifest(secret, text.substr(0, text.size() - 1), bound),
            "input: truncated");
    require(!parse_input_manifest(secret, "", bound), "input: empty");
    // The CGU manifest's MAC domain must not authenticate an input manifest body.
    const auto body = text.substr(text.find('\n', 22) + 1);
    {
        Hasher mac(secret);
        mac.update("crux-cgu-manifest-mac-1\n").update(body);
        require(!parse_input_manifest(
                    secret, "crux-input-manifest 1\nmac " + mac.hex_digest() + '\n' + body, bound),
                "input: a CGU-manifest MAC does not authenticate an input manifest");
    }
    // Correctly MAC'd, grammatically wrong.
    const auto hex = [](unsigned char i) { return to_hex(test_key(i)); };
    const std::string head =
        "context " + hex(1) + "\noutput 3:abc\ncgus " + hex(2) + " 1\nexe " + hex(3) + '\n';
    const std::string file = "file " + hex(4) + " 5 7:main.cx\n";
    std::string upper = hex(4);
    upper[0] = 'A';
    const std::vector<std::pair<std::string, std::string>> grammar{
        {"no files", head + "end\n"},
        {"no end", head + file},
        {"end twice", head + file + "end\nend\n"},
        {"field longer than the rest", head + "file " + hex(4) + " 5 999:main.cx\nend\n"},
        {"field shorter than its bytes", head + "file " + hex(4) + " 5 6:main.cx\nend\n"},
        {"leading zero size", head + "file " + hex(4) + " 05 7:main.cx\nend\n"},
        {"negative size", head + "file " + hex(4) + " -5 7:main.cx\nend\n"},
        {"size over 2^40", head + "file " + hex(4) + ' ' + std::to_string(object_size_limit + 1) +
                               " 7:main.cx\nend\n"},
        {"field length over 2^40",
         head + "file " + hex(4) + " 5 " + std::to_string(object_size_limit + 1) + ":x\nend\n"},
        {"upper-case hex", head + "file " + upper + " 5 7:main.cx\nend\n"},
        {"cgu count over the entry limit", "context " + hex(1) + "\noutput 0:\ncgus " + hex(2) +
                                               ' ' + std::to_string(manifest_entry_limit + 1) +
                                               "\nexe " + hex(3) + '\n' + file + "end\n"},
        {"probe before file", head + "probe e 1:a 0: 1:0\n" + file + "end\n"},
        {"file after probe", head + file + "probe e 1:a 0: 1:0\n" + file + "end\n"},
        {"unknown probe kind", head + file + "probe z 1:a 0: 1:0\nend\n"},
        {"probe missing field", head + file + "probe e 1:a 0:\nend\n"},
        {"carriage return", head + "file " + hex(4) + " 5 7:main.cx\r\nend\n"},
        {"unknown record", head + file + "obj 1:a\nend\n"},
        {"missing exe",
         "context " + hex(1) + "\noutput 0:\ncgus " + hex(2) + " 1\n" + file + "end\n"},
        {"output unprefixed", "context " + hex(1) + "\noutput abc\ncgus " + hex(2) + " 1\nexe " +
                                  hex(3) + '\n' + file + "end\n"},
    };
    require(parse_input_manifest(secret, signed_input(secret, head + file + "end\n"), bound)
                .has_value(),
            "the grammar baseline parses");
    for (const auto& [name, case_body] : grammar) {
        require(!parse_input_manifest(secret, signed_input(secret, case_body), bound),
                "input grammar: " + name);
    }
    // Bounds: refused before the MAC over max_bytes; nothing over the bound is written.
    require(!parse_input_manifest(secret, text, text.size() - 1) &&
                parse_input_manifest(secret, text, text.size()),
            "input: the byte bound is exact");
    require(!format_input_manifest(secret, written, text.size() - 1) &&
                format_input_manifest(secret, written, text.size()),
            "input: nothing over the bound is formatted");
    auto unwritable = written;
    unwritable.files.clear();
    require(!format_input_manifest(secret, unwritable, bound), "input: no files, not written");
    unwritable = written;
    unwritable.files[0].size = object_size_limit + 1;
    require(!format_input_manifest(secret, unwritable, bound),
            "input: file over 2^40, not written");
    unwritable = written;
    unwritable.cgu_count = manifest_entry_limit + 1;
    require(!format_input_manifest(secret, unwritable, bound),
            "input: CGU count over the entry limit, not written");
    // read_input_manifest: bounded, regular files only, never throws.
    fs::remove_all(directory);
    fs::create_directories(directory / "dir");
    const auto file_path = directory / "input-manifest";
    write_bytes(file_path, text);
    require(read_input_manifest(secret, file_path, bound).has_value(), "input: read back");
    require(!read_input_manifest(secret, file_path, text.size() - 1), "input: read over bound");
    require(!read_input_manifest(secret, directory / "dir", bound), "input: directory refused");
    require(!read_input_manifest(secret, directory / "missing", bound), "input: missing");
    // Probe replay answers what the loader recorded.
    write_bytes(directory / "a.cx", "x");
    const auto bytes = [](const fs::path& p) { return probe_path_bytes(p); };
    require(evaluate_probe({InputProbe::Exists, bytes(directory / "a.cx"), "", ""}) == "1" &&
                evaluate_probe({InputProbe::Exists, bytes(directory / "b.cx"), "", ""}) == "0" &&
                evaluate_probe({InputProbe::Regular, bytes(directory / "dir"), "", ""}) == "0" &&
                evaluate_probe({InputProbe::Directory, bytes(directory / "dir"), "", ""}) == "1" &&
                evaluate_probe({InputProbe::Equivalent, bytes(directory / "a.cx"),
                                bytes(directory / "dir/../a.cx"), ""}) == "1" &&
                evaluate_probe({InputProbe::Canonical, bytes(directory / "dir/../a.cx"), "", ""}) ==
                    bytes(fs::canonical(directory / "a.cx")) &&
                evaluate_probe({InputProbe::Canonical, bytes(directory / "b.cx"), "", ""}) == "!",
            "probe replay");
    fs::remove_all(directory);
    std::cout << "ok input manifest format: " << text.size() << " bytes, " << grammar.size()
              << " grammar cases\n";
}
std::string signed_summary(const Digest& secret, const std::string& body) {
    Hasher mac(secret);
    mac.update("crux-summary-mac-3\n").update(body);
    return "crux-summary-3\nmac " + mac.hex_digest() + '\n' + body;
}

// P2 b4 slice 2: the size sidecar bounds the pre-load read; it is MAC'd like the file.
void summary_size_format(const Digest& secret, const fs::path& directory) {
    const auto text = format_summary_size(secret, 12345);
    require(parse_summary_size(secret, text) == uint64_t{12345}, "size round trip");
    require(!parse_summary_size(test_key(77), text), "foreign secret's size refused");
    for (size_t at = 0; at < text.size(); ++at) {
        auto damaged = text;
        damaged[at] = static_cast<char>(damaged[at] ^ 0x01);
        require(!parse_summary_size(secret, damaged), "forged size byte " + std::to_string(at));
    }
    for (size_t keep = 0; keep < text.size(); ++keep) {
        require(!parse_summary_size(secret, text.substr(0, keep)),
                "size truncated to " + std::to_string(keep));
    }
    require(!parse_summary_size(secret, format_summary_size(secret, 0) + "x"), "trailing byte");
    // The file read must be exactly the recorded size (a grown or shrunk file is refused).
    fs::remove_all(directory);
    fs::create_directories(directory);
    SummaryFile one;
    one.units.push_back({test_key(1), test_key(2), test_key(3), {}, {}});
    const auto body = format_summaries(secret, one);
    const auto write = [&](const fs::path& path, const std::string& bytes) {
        std::ofstream(path, std::ios::binary) << bytes;
    };
    write(directory / "s", body);
    write(directory / "s.size", format_summary_size(secret, body.size()));
    require(read_summaries(secret, directory / "s", directory / "s.size").has_value(),
            "sized read");
    write(directory / "s.size", format_summary_size(secret, body.size() - 1));
    require(!read_summaries(secret, directory / "s", directory / "s.size"), "file over size");
    write(directory / "s.size", format_summary_size(secret, body.size() + 1));
    require(!read_summaries(secret, directory / "s", directory / "s.size"), "file under size");
    fs::remove(directory / "s.size");
    require(!read_summaries(secret, directory / "s", directory / "s.size"), "no sidecar");
    fs::remove_all(directory);
}

// P2 b4: the module summary file is untrusted input (security review points b4).
void summary_format(const Digest& secret) {
    SummaryFile written;
    SummaryFunction lazy{3, "b c:d", {true, false}};
    lazy.body_start = 7;
    lazy.body_end = 19;
    written.units.push_back({test_key(1), test_key(2), test_key(8), {{0, "a", {}}, lazy}, {}});
    written.units.push_back(
        {test_key(3), test_key(4), test_key(9), {}, {test_key(1), test_key(5)}});
    const auto text = format_summaries(secret, written);
    const auto read = parse_summaries(secret, text, text.size());
    require(read && read->units.size() == 2 && read->units[0].predict == test_key(1) &&
                read->units[0].input == test_key(2) && read->units[0].source == test_key(8) &&
                read->units[0].functions.size() == 2 && read->units[0].functions[0].body_end == 0 &&
                read->units[0].functions[1].index == 3 &&
                read->units[0].functions[1].name == "b c:d" &&
                read->units[0].functions[1].replaces == std::vector<bool>{true, false} &&
                read->units[0].functions[1].body_start == 7 &&
                read->units[0].functions[1].body_end == 19 && read->units[1].functions.empty() &&
                read->units[0].deps.empty() &&
                read->units[1].deps == std::vector<Digest>{test_key(1), test_key(5)},
            "summary round trip");
    require(!parse_summaries(test_key(77), text, text.size()), "foreign secret's summary refused");
    for (size_t at = 0; at < text.size(); ++at) {
        auto damaged = text;
        damaged[at] = static_cast<char>(damaged[at] ^ 0x01);
        require(!parse_summaries(secret, damaged, text.size()),
                "forged byte " + std::to_string(at));
    }
    for (size_t keep = 0; keep < text.size(); ++keep) {
        require(!parse_summaries(secret, text.substr(0, keep), text.size()),
                "truncated to " + std::to_string(keep));
    }
    require(!parse_summaries(secret, text, text.size() - 1), "over the read bound");
    require(parse_summaries(secret, signed_summary(secret, ""), 1024).has_value(),
            "empty body is valid");
    // Authenticated but malformed: the grammar is strict even under a valid MAC.
    const auto p = to_hex(test_key(5)), i = to_hex(test_key(6)) + ' ' + to_hex(test_key(7));
    const auto q = to_hex(test_key(10)), j = to_hex(test_key(6)) + ' ' + to_hex(test_key(12));
    require(parse_summaries(secret,
                            signed_summary(secret, "unit " + p + ' ' + i +
                                                       " 1\nfn 0 - 0:4294967295 1:a\nunit " + q +
                                                       ' ' + j + " 0\n"),
                            1 << 20)
                .has_value(),
            "span at the offset limit, shared input digest");
    const std::map<std::string, std::string> bad = {
        {"unknown line", "junk\n"},
        {"missing newline", "unit " + p + ' ' + i + " 0"},
        {"count over", "unit " + p + ' ' + i + " 1\n"},
        {"leading zero", "unit " + p + ' ' + i + " 01\nfn 0 - - 1:a\n"},
        {"upper hex", "unit " + to_hex(test_key(5)).replace(0, 1, "A") + ' ' + i + " 0\n"},
        {"missing source", "unit " + p + ' ' + to_hex(test_key(6)) + " 0\n"},
        {"duplicate predict", "unit " + p + ' ' + i + " 0\nunit " + p + ' ' + j + " 0\n"},
        {"duplicate source", "unit " + p + ' ' + i + " 0\nunit " + q + ' ' + i + " 0\n"},
        {"index order", "unit " + p + ' ' + i + " 2\nfn 1 - - 1:a\nfn 1 - - 1:b\n"},
        {"bad bit", "unit " + p + ' ' + i + " 1\nfn 0 012 - 1:a\n"},
        {"name length", "unit " + p + ' ' + i + " 1\nfn 0 - - 2:a\n"},
        {"missing span", "unit " + p + ' ' + i + " 1\nfn 0 - 1:a\n"},
        {"empty span", "unit " + p + ' ' + i + " 1\nfn 0 - 4:4 1:a\n"},
        {"reversed span", "unit " + p + ' ' + i + " 1\nfn 0 - 5:4 1:a\n"},
        {"span over limit", "unit " + p + ' ' + i + " 1\nfn 0 - 0:4294967296 1:a\n"},
        {"span leading zero", "unit " + p + ' ' + i + " 1\nfn 0 - 01:4 1:a\n"},
        {"span no colon", "unit " + p + ' ' + i + " 1\nfn 0 - 14 1:a\n"},
        {"function count bound",
         "unit " + p + ' ' + i + ' ' + std::to_string(summary_function_limit + 1) + "\n"},
        // P2 a4b: copy deps follow the unit's fn lines, strictly ascending, lower-case hex.
        {"dep before fn", "unit " + p + ' ' + i + " 1\ndep " + q + "\nfn 0 - - 1:a\n"},
        {"dep repeated", "unit " + p + ' ' + i + " 0\ndep " + q + "\ndep " + q + '\n'},
        // P2 a7: a unit never copies from itself.
        {"dep self", "unit " + p + ' ' + i + " 0\ndep " + p + '\n'},
        {"dep self after another", "unit " + q + ' ' + j + " 0\ndep " + p + "\ndep " + q + '\n'},
        {"dep descending", "unit " + p + ' ' + i + " 0\ndep " + q + "\ndep " + p + '\n'},
        {"dep short", "unit " + p + ' ' + i + " 0\ndep " + p.substr(1) + '\n'},
        {"dep upper hex",
         "unit " + p + ' ' + i + " 0\ndep " + to_hex(test_key(5)).replace(0, 1, "A") + '\n'},
        {"dep no unit", "dep " + p + '\n'},
        {"dep missing newline", "unit " + p + ' ' + i + " 0\ndep " + p},
    };
    require(
        parse_summaries(secret,
                        signed_summary(secret, "unit " + p + ' ' + i + " 1\nfn 0 - - 1:a\ndep " +
                                                   q + "\ndep " + to_hex(test_key(13)) + '\n'),
                        1 << 20)
            .has_value(),
        "copy deps after the fn lines");
    for (const auto& [name, body] : bad) {
        require(!parse_summaries(secret, signed_summary(secret, body), 1 << 20),
                "summary grammar: " + name);
    }
    std::printf("ok summary format: %zu bytes, %zu grammar cases\n", text.size(), bad.size());
}

void summary_reach_format(const Digest& secret, const fs::path& directory) {
    fs::create_directories(directory);
    auto signed_reach = [&](const std::string& body) {
        Hasher hasher(secret);
        hasher.update("crux-summary-reach-mac-1\n").update(body);
        return "crux-summary-reach-1\nmac " + to_hex(hasher.digest()) + '\n' + body;
    };
    const auto p = to_hex(test_key(5));
    const std::string valid = signed_reach("unit " + p + " 1\nfn 3:foo 1 1\nc 3:bar\nt 3:Baz\n");
    const auto parsed = parse_summary_reach(secret, valid, valid.size());
    const std::string pbytes(reinterpret_cast<const char*>(test_key(5).data()), test_key(5).size());
    require(parsed && parsed->units.size() == 1 &&
                parsed->units.at(pbytes).at("foo").callees == std::vector<std::string>{"bar"} &&
                parsed->units.at(pbytes).at("foo").nominal_types == std::vector<std::string>{"Baz"},
            "summary_reach round trip");
    // 1. Tampered MAC / wrong secret / single flipped byte.
    require(!parse_summary_reach(test_key(77), valid, valid.size()),
            "foreign secret summary_reach refused");
    for (size_t at = 0; at < valid.size(); ++at) {
        auto damaged = valid;
        damaged[at] = static_cast<char>(damaged[at] ^ 0x01);
        require(!parse_summary_reach(secret, damaged, valid.size()),
                "forged summary_reach byte " + std::to_string(at));
    }
    // 2. Truncated file / payload.
    for (size_t keep = 0; keep < valid.size(); ++keep) {
        require(!parse_summary_reach(secret, valid.substr(0, keep), valid.size()),
                "truncated summary_reach to " + std::to_string(keep));
    }
    // 3. Corrupted / oversized counts under a valid MAC (must clamp/reject without huge reserve).
    const std::vector<std::pair<std::string, std::string>> bad_counts = {
        {"fn_count exceeds remaining bytes", "unit " + p + " 100000\n"},
        {"c_count exceeds remaining bytes", "unit " + p + " 1\nfn 1:a 5000000 0\n"},
        {"t_count exceeds remaining bytes", "unit " + p + " 1\nfn 1:a 0 5000000\n"},
        {"c_count + t_count exceeds remaining bytes", "unit " + p + " 1\nfn 1:a 2 2\nc 1:x\n"},
    };
    for (const auto& [name, body] : bad_counts) {
        require(!parse_summary_reach(secret, signed_reach(body), 1 << 20),
                "summary_reach bounds: " + name);
    }
    // 4. Oversize payload & file on disk exceeding max_bytes.
    require(!parse_summary_reach(secret, valid, valid.size() - 1),
            "summary_reach over memory bound");
    const auto reach_path = directory / "summaries.reach";
    {
        std::ofstream out(reach_path, std::ios::binary);
        out << valid;
    }
    require(read_summary_reach(secret, reach_path, valid.size()).has_value(),
            "read_summary_reach valid");
    require(!read_summary_reach(secret, reach_path, valid.size() - 1),
            "read_summary_reach oversize file refused");
    fs::remove_all(directory);
    std::printf("ok summary_reach format\n");
}

int manifest(const fs::path& directory) {
    const auto secret = test_key(11);
    summary_format(secret);
    summary_size_format(secret, directory / "summary-size");
    summary_reach_format(secret, directory / "summary-reach");
    manifest_format(secret);
    copies_format(secret, directory / "copies");
    manifest_retention_order();
    input_manifest_format(secret, directory / "input");
    object_store(directory, secret);
    return 0;
}

int deep(const fs::path& entry_path) {
    Source source;
    source.path = entry_path.string();
    source.text = read_file(entry_path);
    try {
        source.validate();
        auto tokens = lex(source);
        auto module = parse(source, tokens);
        auto program = load_program(source, std::move(module), entry_path.parent_path());
        check(program, true);
        for (size_t i = 0; i < program.units.size(); ++i) {
            const auto& unit = *program.units[i];
            std::cout << unit.module.name << ' ' << deep_interface_hash(program, i) << ' ';
            std::set<std::string> names;
            for (const auto& [name, index] : unit.imports) {
                (void)name;
                names.insert(program.units[index]->module.name);
            }
            bool first = true;
            for (const auto& name : names) {
                std::cout << (first ? "" : ",") << name;
                first = false;
            }
            std::cout << '\n';
        }
        // Memoized: the same reference, unchanged.
        const auto* before = &deep_interface_hash(program, 0);
        require(before == &deep_interface_hash(program, 0), "deep hash must be memoized");
        index_independent(program);
        cycle_refused(program);
    } catch (const Stop&) {
        for (const auto& diagnostic : source.diagnostics) {
            std::cout << diagnostic.code << ": " << diagnostic.message << '\n';
        }
        return 1;
    }
    require(source.diagnostics.empty(), "deep: diagnostics reported");
    return 0;
}
// default_workers / default_codegen_workers follow process CPU affinity (taskset / start /affinity)
// and leave headroom on high-core hosts: pinned to one CPU, the default is one worker.
int workers(const fs::path& /*unused*/) {
    require(crux::available_cpus() >= 1, "workers: available_cpus() is 0");
    require(crux::physical_cpus() >= 1, "workers: physical_cpus() is 0");
    const size_t def = crux::default_workers(1u << 20);
    require(def >= 1 && def <= crux::available_cpus(),
            "workers: default_workers(huge) out of [1, available_cpus()]");
    const size_t cg0 = crux::default_codegen_workers(1u << 20, 0);
    const size_t cg2 = crux::default_codegen_workers(1u << 20, 2);
    require(cg0 >= 1 && cg0 <= crux::available_cpus(),
            "workers: default_codegen_workers(O0) out of range");
    require(cg2 >= 1 && cg2 <= crux::available_cpus(),
            "workers: default_codegen_workers(O2) out of range");
    require(crux::default_codegen_workers(64, 0, 5) == 5,
            "workers: explicit_jobs override ignored");
    require(crux::default_workers(0) == 1, "workers: default_workers(0) != 1");
#ifdef _WIN32
    require(SetProcessAffinityMask(GetCurrentProcess(), 1) != 0, "workers: SetProcessAffinityMask");
#elif defined(__linux__)
    cpu_set_t one;
    CPU_ZERO(&one);
    cpu_set_t current;
    require(sched_getaffinity(0, sizeof current, &current) == 0, "workers: sched_getaffinity");
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (CPU_ISSET(cpu, &current)) {
            CPU_SET(cpu, &one);
            break;
        }
    }
    require(sched_setaffinity(0, sizeof one, &one) == 0, "workers: sched_setaffinity");
#else
    std::printf("ok workers (no affinity API checked)\n");
    return 0;
#endif
    require(crux::available_cpus() == 1, "workers: pinned to one CPU, available_cpus() != 1");
    require(crux::default_workers(64) == 1, "workers: pinned to one CPU, default_workers(64) != 1");
    require(crux::default_codegen_workers(64, 0) == 1,
            "workers: pinned to one CPU, default_codegen_workers(64, 0) != 1");
    std::printf("ok workers\n");
    return 0;
}

int pool(const fs::path& /*unused*/) {
    // 1. Multiple persistent waves reuse workers cleanly, preserving results and budgets.
    for (int wave = 0; wave < 4; ++wave) {
        constexpr size_t count = 16;
        std::vector<size_t> values(count, 0);
        std::vector<size_t> budgets(count, 0);
        const auto errors = crux::run_pool(4, count, [&](size_t i) {
            values[i] = (i + 1) * 3;
            budgets[i] = crux::current_stack_budget();
            return true;
        });
        for (size_t i = 0; i < count; ++i) {
            require(!errors[i], "pool: unexpected exception in standard wave");
            require(values[i] == (i + 1) * 3, "pool: wrong standard wave result");
            require(budgets[i] <= crux::main_thread_stack_size,
                    "pool: standard worker exceeded main_thread_stack_size budget");
        }
    }
    // 2. Frontend deep-stack pool preserves frontend_stack_size budget.
    {
        constexpr size_t count = 6;
        std::vector<size_t> budgets(count, 0);
        const auto errors = crux::run_frontend_pool(4, count, [&](size_t i) {
            budgets[i] = crux::current_stack_budget();
            return true;
        });
        for (size_t i = 0; i < count; ++i) {
            require(!errors[i], "pool: unexpected exception in frontend wave");
            require(budgets[i] == crux::frontend_stack_size,
                    "pool: frontend worker did not have frontend_stack_size budget");
        }
    }
    // 3. Re-entrant run_pool and run_frontend_pool inside a pool worker must never deadlock.
    {
        std::atomic<int> nested_sum{0};
        const auto outer_errors = crux::run_pool(4, 4, [&](size_t i) {
            const auto inner_errors = crux::run_pool(4, 3, [&](size_t j) {
                nested_sum.fetch_add(static_cast<int>(i * 10 + j + 1), std::memory_order_relaxed);
                return true;
            });
            for (const auto& err : inner_errors) {
                require(!err, "pool: unexpected inner exception");
            }
            return true;
        });
        for (const auto& err : outer_errors) {
            require(!err, "pool: unexpected outer exception");
        }
        // Sum over i=0..3, j=0..2 of (10i + j + 1) = 4*(1+2+3) + 3*(0+10+20+30) = 24 + 180 = 204
        require(nested_sum.load() == 204, "pool: nested run_pool sum mismatch");
    }
    // 4. Exception propagation & early failure stop.
    {
        std::vector<int> ran(8, 0);
        const auto errors = crux::run_pool(4, 8, [&](size_t i) {
            ran[i] = 1;
            if (i == 2) {
                throw std::runtime_error("boom-2");
            }
            return i != 5;
        });
        require(errors[2] != nullptr, "pool: missing exception at index 2");
        try {
            std::rethrow_exception(errors[2]);
        } catch (const std::runtime_error& e) {
            require(std::string(e.what()) == "boom-2", "pool: wrong exception message");
        }
        require(ran[0] == 1 && ran[1] == 1 && ran[2] == 1,
                "pool: indexes below lowest failure did not run");
    }
    std::printf("ok pool\n");
    return 0;
}

int jobserver_leak(const fs::path& path) {
    // Intentionally leak held JobserverSlot locks by terminating without running destructors:
    // the OS kernel must immediately reclaim every LockFileEx / flock lock.
    auto* server = new crux::Jobserver(path, 3);
    require(server->enabled(), "jobserver-leak: server not enabled");
    auto* slots = new crux::JobserverSlot(*server, 3);
    require(slots->count() == 3, "jobserver-leak: failed to acquire all 3 slots");
#ifdef _WIN32
    TerminateProcess(GetCurrentProcess(), 0);
#endif
    _exit(0);
}

int jobserver(const fs::path& path) {
    // 1. All 3 slots must be available immediately even after jobserver-leak terminated abruptly.
    crux::Jobserver server(path, 3);
    require(server.enabled(), "jobserver: server not enabled");
    {
        crux::JobserverSlot s1(server, 2);
        require(s1.count() == 2, "jobserver: expected 2 slots for s1");
        crux::JobserverSlot s2(server, 4);
        require(s2.count() == 1, "jobserver: expected only 1 remaining slot for s2");
        crux::JobserverSlot s3(server, 2);
        require(s3.count() == 0, "jobserver: expected 0 remaining slots for s3");
    }
    // 2. Concurrent intra-process threads must never oversubscribe total held slots > 3.
    {
        std::atomic<size_t> live{0};
        std::atomic<size_t> peak{0};
        std::atomic<size_t> total_acquired{0};
        std::vector<std::thread> threads;
        threads.reserve(8);
        for (int t = 0; t < 8; ++t) {
            threads.emplace_back([&] {
                for (int round = 0; round < 32; ++round) {
                    crux::JobserverSlot slot(server, 2);
                    const size_t n = slot.count();
                    total_acquired.fetch_add(n, std::memory_order_relaxed);
                    const size_t cur = live.fetch_add(n, std::memory_order_acq_rel) + n;
                    size_t seen = peak.load(std::memory_order_relaxed);
                    while (cur > seen && !peak.compare_exchange_weak(seen, cur)) {}
                    std::this_thread::yield();
                    live.fetch_sub(n, std::memory_order_acq_rel);
                }
            });
        }
        for (auto& th : threads) {
            th.join();
        }
        require(peak.load() <= 3, "jobserver: intra-process oversubscription detected");
        require(total_acquired.load() > 0, "jobserver: threads failed to acquire any slots");
    }
    // 3. After all threads release, full capacity (3) is restored.
    {
        crux::JobserverSlot all(server, 3);
        require(all.count() == 3, "jobserver: full capacity not restored after release");
    }
    // 4. Dynamic try_acquire_one / release_one matches remaining capacity.
    {
        crux::JobserverSlot held(server, 2);
        require(held.count() == 2, "jobserver: expected 2 slots held");
        auto s1 = server.try_acquire_one();
        require(s1.has_value(), "jobserver: expected 1 remaining slot via try_acquire_one");
        auto s2 = server.try_acquire_one();
        require(!s2.has_value(), "jobserver: expected no remaining slot via try_acquire_one");
        server.release_one(*s1);
        auto s3 = server.try_acquire_one();
        require(s3.has_value(), "jobserver: expected released slot to be re-acquirable");
        server.release_one(*s3);
    }
    std::printf("ok jobserver\n");
    return 0;
}

int jobserver_hold(const fs::path& path) {
    crux::Jobserver server(path, 3);
    require(server.enabled(), "jobserver-hold: server not enabled");
    crux::JobserverSlot slots(server, 3);
    require(slots.count() == 3, "jobserver-hold: failed to acquire all 3 slots");
    std::printf("held\n");
    std::fflush(stdout);
    // Hold all 3 slots until the test driver closes stdin (deterministic handshake).
    (void)std::getchar();
    return 0;
}

int jobserver_dynamic(const fs::path& sig_dir) {
    // Runs under CRUX_INTERNAL_JOBSERVER_DIR=<dyn_dir> and CRUX_MAX_GLOBAL_JOBS=3 while a sibling
    // process (`jobserver-hold`) holds all 3 slots. Task 0 sleeps 80 ms while slots are held,
    // snapshots `tids_before_release` *before* creating `sig_dir/snapped`, and then waits for
    // `sig_dir/release` (written only after `jobserver-hold` exits). While slots are held, only
    // 1 thread may run; after release, waiting workers must scale up mid-batch.
    fs::create_directories(sig_dir);
    std::mutex tids_mutex;
    std::set<std::thread::id> tids;
    std::atomic<int> first{0};
    size_t tids_before_release = 0;
    const auto errors = crux::run_pool(4, 12, [&](size_t) {
        {
            std::lock_guard lock(tids_mutex);
            tids.insert(std::this_thread::get_id());
        }
        if (first.exchange(1, std::memory_order_acq_rel) == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(80));
            {
                std::lock_guard lock(tids_mutex);
                tids_before_release = tids.size();
            }
            {
                std::ofstream out(sig_dir / "snapped", std::ios::binary);
                out << "1\n";
            }
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (!fs::exists(sig_dir / "release")) {
                if (std::chrono::steady_clock::now() >= deadline) {
                    require(false, "jobserver-dynamic: timed out waiting for release signal");
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
        }
        return true;
    });
    for (const auto& err : errors) {
        require(!err, "jobserver-dynamic: unexpected pool exception");
    }
    require(tids_before_release == 1,
            "jobserver-dynamic: extra workers ran while all jobserver slots were held");
    require(tids.size() >= 2,
            "jobserver-dynamic: batch stayed serialized instead of scaling up when slots freed");
    std::printf("ok jobserver-dynamic (%zu threads)\n", tids.size());
    return 0;
}

void set_env_var(const char* name, const char* value) {
#ifdef _WIN32
    require(_putenv_s(name, value ? value : "") == 0, std::string("putenv ") + name);
#else
    if (!value || *value == '\0') {
        require(::unsetenv(name) == 0, std::string("unsetenv ") + name);
    } else {
        require(::setenv(name, value, 1) == 0, std::string("setenv ") + name);
    }
#endif
}

void backdate_mtime_and_ctime(const fs::path& path, int seconds_ago) {
    const auto old_time = fs::file_time_type::clock::now() - std::chrono::seconds(seconds_ago);
    fs::last_write_time(path, old_time);
#ifdef _WIN32
    const HANDLE h = CreateFileW(path.c_str(), FILE_WRITE_ATTRIBUTES,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    require(h != INVALID_HANDLE_VALUE, "backdate: CreateFileW failed");
    FILE_BASIC_INFO info{};
    const BOOL got = GetFileInformationByHandleEx(h, FileBasicInfo, &info, sizeof(info));
    if (got) {
        const LONGLONG delta = static_cast<LONGLONG>(seconds_ago) * 10'000'000LL;
        info.LastWriteTime.QuadPart -= delta;
        info.ChangeTime.QuadPart -= delta;
        require(SetFileInformationByHandle(h, FileBasicInfo, &info, sizeof(info)) != 0,
                "backdate: SetFileInformationByHandle failed");
    }
    CloseHandle(h);
    require(got != 0, "backdate: GetFileInformationByHandleEx failed");
#else
    // POSIX st_ctim cannot be backdated without root; wait past the 2-second racily-clean window.
    std::this_thread::sleep_for(std::chrono::milliseconds(2150));
#endif
}

int stat_index_tests(const fs::path& scratch) {
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    const Digest secret = hash_bytes("stat-index-unit-test-secret");
    // 1. Format / parse round-trip and untrusted-input mitigations.
    const StatIndexEntry sample{
        "/tmp/sample.cx",
        FileStatMeta{42, 1001, 0, 123, 1700000000000000000LL, 1700000000000000123LL},
        hash_bytes("abc"), product_digest(secret, "abc")};
    const auto formatted = format_stat_index(secret, {sample});
    require(formatted.has_value(), "stat-index: format failed");
    const auto parsed = parse_stat_index(secret, *formatted);
    require(parsed.has_value() && parsed->size() == 1 && (*parsed)[0] == sample,
            "stat-index: round-trip mismatch");
    // Tampered MAC.
    {
        std::string bad = *formatted;
        const auto pos = bad.find("mac ");
        require(pos != std::string::npos, "stat-index: missing mac line");
        bad[pos + 4] = bad[pos + 4] == '0' ? '1' : '0';
        require(!parse_stat_index(secret, bad).has_value(), "stat-index: tampered MAC accepted");
    }
    // Wrong secret.
    require(!parse_stat_index(hash_bytes("wrong-secret"), *formatted).has_value(),
            "stat-index: wrong secret accepted");
    // Truncated payload.
    require(!parse_stat_index(secret, std::string_view(*formatted).substr(0, formatted->size() / 2))
                 .has_value(),
            "stat-index: truncated payload accepted");
    // Oversized file limit.
    require(!parse_stat_index(secret, *formatted, formatted->size() - 1).has_value(),
            "stat-index: oversized file accepted");
    // Forged huge count (valid MAC, count exceeds remaining bytes -> rejected before reserve).
    {
        const std::string body = "count 999999999\n";
        Hasher mac(secret);
        mac.update("crux-stat-index-mac-2\n").update(body);
        const std::string forged = "crux-stat-index-2\nmac " + mac.hex_digest() + '\n' + body;
        require(!parse_stat_index(secret, forged).has_value(),
                "stat-index: forged huge count accepted");
    }
    // 2. Live StatIndex: racily-clean guard, persisted hit, same-size modification invalidation,
    //    and bypass mode.
    const fs::path target = scratch / "input.cx";
    const fs::path index_file = scratch / "stat-index.v1";
    write_bytes(target, "hello");
    {
        StatIndex idx(secret, index_file, false);
        bool hit = true;
        const auto d1 = idx.product_digest_of(target, 1024, &hit);
        require(d1.has_value() && !hit && digest_equal(d1->digest, product_digest(secret, "hello")),
                "stat-index: fresh file must miss and hash accurately");
        // Racily-clean file (< 2s old) must NOT be persisted or trusted on immediate re-check.
        write_bytes(target, "world"); // exact same size, within racily-clean window!
        const auto d2 = idx.product_digest_of(target, 1024, &hit);
        require(d2.has_value() && !hit && digest_equal(d2->digest, product_digest(secret, "world")),
                "stat-index: racily-clean same-size edit must invalidate");
    }
    // Backdating ONLY mtime leaves ctime fresh -> racily-clean guard (`max(mtime, ctime)`) MUST
    // still refuse to persist/hit on immediate re-check.
    const auto old_time = fs::file_time_type::clock::now() - std::chrono::seconds(30);
    fs::last_write_time(target, old_time);
    {
        StatIndex idx(secret, index_file, false);
        bool hit = true;
        const auto d_fresh_ctime = idx.product_digest_of(target, 1024, &hit);
        require(d_fresh_ctime.has_value() && !hit,
                "stat-index: fresh ctime with backdated mtime must miss");
        idx.save();
    }
    {
        StatIndex idx(secret, index_file, false);
        bool hit = true;
        const auto d_still_racy = idx.product_digest_of(target, 1024, &hit);
        require(d_still_racy.has_value() && !hit,
                "stat-index: entry with fresh ctime must not be trusted across reload");
    }
    // Backdate BOTH mtime and ctime by 30 seconds so the file is cleanly outside the 2s window.
    backdate_mtime_and_ctime(target, 30);
    {
        StatIndex idx(secret, index_file, false);
        bool hit = true;
        const auto d1 = idx.product_digest_of(target, 1024, &hit);
        require(d1.has_value() && !hit && digest_equal(d1->digest, product_digest(secret, "world")),
                "stat-index: first lookup of clean file should miss and record");
        idx.save();
    }
    require(fs::is_regular_file(index_file), "stat-index: stat-index.v1 not persisted");
    // Reload from disk: clean unchanged file MUST hit!
    {
        StatIndex idx(secret, index_file, false);
        bool hit = false;
        const auto d1 = idx.product_digest_of(target, 1024, &hit);
        require(d1.has_value() && hit && digest_equal(d1->digest, product_digest(secret, "world")),
                "stat-index: persisted clean file must hit");
        bool raw_hit = false;
        const auto r1 = idx.raw_fingerprint_of(target, 1024, &raw_hit);
        require(r1.has_value() && raw_hit && *r1 == hash_hex("world"),
                "stat-index: raw_fingerprint_of must hit");
        // Modify in-place with same size -> mtime/ctime update to now -> must miss & re-hash!
        write_bytes(target, "WORLD");
        const auto d2 = idx.product_digest_of(target, 1024, &hit);
        require(d2.has_value() && !hit && digest_equal(d2->digest, product_digest(secret, "WORLD")),
                "stat-index: edited file must invalidate cached stat entry");
    }
    // Bypass mode must never trust persisted entries.
    backdate_mtime_and_ctime(target, 30);
    {
        StatIndex idx(secret, index_file, false);
        (void)idx.product_digest_of(target, 1024);
        idx.save();
    }
    {
        StatIndex bypassed_idx(secret, index_file, true);
        bool hit = true;
        const auto d = bypassed_idx.product_digest_of(target, 1024, &hit);
        require(d.has_value() && !hit && digest_equal(d->digest, product_digest(secret, "WORLD")),
                "stat-index: bypassed index must never hit");
    }
    std::printf("ok stat-index\n");
    return 0;
}

int stdlib_cache_tests(const fs::path& scratch) {
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    const Digest secret = hash_bytes("stdlib-cache-unit-test-secret");
    // 1. Metadata & callees parser mitigations.
    const StdObjectMeta meta{4096, hash_bytes("object-bytes")};
    const std::string meta_text = format_std_object_meta(secret, meta);
    const auto parsed_meta = parse_std_object_meta(secret, meta_text);
    require(parsed_meta.has_value() && parsed_meta->size == meta.size &&
                digest_equal(parsed_meta->blake3, meta.blake3),
            "stdlib-cache: meta round-trip failed");
    {
        std::string bad = meta_text;
        const auto pos = bad.find("mac ");
        bad[pos + 4] = bad[pos + 4] == 'a' ? 'b' : 'a';
        require(!parse_std_object_meta(secret, bad).has_value(),
                "stdlib-cache: tampered meta MAC accepted");
    }
    require(!parse_std_object_meta(secret, std::string_view(meta_text).substr(0, 20)).has_value(),
            "stdlib-cache: truncated meta accepted");
    {
        const std::string over = meta_text + std::string(std_cache_max_meta_bytes + 10, ' ');
        require(!parse_std_object_meta(secret, over).has_value(),
                "stdlib-cache: oversized meta accepted");
    }
    // Callees format / parse + forged count mitigation.
    const std::vector<std::string> callees{"a::f", "b::g", "c::h"};
    const std::string cal_text = format_std_callees(secret, callees);
    const auto parsed_cal = parse_std_callees(secret, cal_text);
    require(parsed_cal.has_value() && *parsed_cal == callees,
            "stdlib-cache: callees round-trip failed");
    {
        const std::string body = "count 999999999\n";
        Hasher mac(secret);
        mac.update("crux-std-callees-mac-1\n").update(body);
        const std::string forged = "crux-std-callees-1\nmac " + mac.hex_digest() + '\n' + body;
        require(!parse_std_callees(secret, forged).has_value(),
                "stdlib-cache: forged huge callees count accepted");
    }
    // 2. Live StdlibCache publish, materialize, and corruption fallback.
    const fs::path cache_root = scratch / "std-cache";
    const StdlibCache cache(cache_root, secret);
    require(cache.enabled(), "stdlib-cache: expected enabled");
    const Digest cgu_key = hash_bytes("std-json-cgu-key");
    const fs::path src_obj = scratch / "local.o";
    const std::string payload = "fake-coff-object-bytes-for-std-json-1234567890";
    write_bytes(src_obj, payload);
    cache.publish_object(cgu_key, src_obj, payload.size());
    const fs::path dest_obj = scratch / "new-project" / "objects" / "out.o";
    const auto mat = cache.materialize_object(cgu_key, dest_obj);
    require(mat.has_value() && mat->size == payload.size() &&
                digest_equal(mat->digest, product_digest(secret, payload)) &&
                file_bytes(dest_obj) == payload,
            "stdlib-cache: materialize failed on valid object");
    // Materialized file must be an independent copy, never hardlinked to the global cache.
    const fs::path cached_obj = cache.object_path(cgu_key);
    {
        write_bytes(dest_obj, "mutated-local-copy-must-not-affect-global-cache");
        require(file_bytes(cached_obj) == payload,
                "stdlib-cache: mutating materialized local copy altered global cached object");
    }
    // Tamper 1 byte in cached .obj (same size!) -> must reject, AND re-publishing must self-heal.
    {
        std::string tampered = payload;
        tampered[0] ^= 0x01;
        write_bytes(cached_obj, tampered);
        require(!cache.materialize_object(cgu_key, scratch / "dest_bad1.o").has_value(),
                "stdlib-cache: tampered .obj accepted");
        cache.publish_object(cgu_key, src_obj, payload.size());
        const auto healed = cache.materialize_object(cgu_key, scratch / "dest_healed.o");
        require(healed.has_value() && file_bytes(scratch / "dest_healed.o") == payload,
                "stdlib-cache: publish_object failed to self-heal same-size corrupted .obj");
    }
    // Truncate cached .obj -> must reject!
    {
        write_bytes(cached_obj, payload.substr(0, 10));
        require(!cache.materialize_object(cgu_key, scratch / "dest_bad2.o").has_value(),
                "stdlib-cache: truncated .obj accepted");
    }
    // Restore valid .obj, then tamper .sha -> must reject!
    write_bytes(cached_obj, payload);
    const fs::path cached_meta = cache.object_meta_path(cgu_key);
    {
        std::string bad_meta = file_bytes(cached_meta);
        bad_meta[bad_meta.size() - 2] = bad_meta[bad_meta.size() - 2] == '0' ? '1' : '0';
        write_bytes(cached_meta, bad_meta);
        require(!cache.materialize_object(cgu_key, scratch / "dest_bad3.o").has_value(),
                "stdlib-cache: tampered .sha accepted");
    }
    // 3. Env & flag disabling + CLYNX_STD_CACHE_MAX_MIB parsing (0, invalid, valid, > 1 TiB).
    require(!resolve_stdlib_cache_dir(true, false).has_value(),
            "stdlib-cache: must disable under --no-incremental");
    require(!resolve_stdlib_cache_dir(false, true).has_value(),
            "stdlib-cache: must disable under --verify-incremental");
    {
        const auto saved_clynx = environment_value("CLYNX_STD_CACHE_MAX_MIB");
        const auto saved_crux = environment_value("CRUX_STD_CACHE_MAX_MIB");
        set_env_var("CRUX_STD_CACHE_MAX_MIB", nullptr);
        set_env_var("CLYNX_STD_CACHE_MAX_MIB", nullptr);
        require(resolve_stdlib_cache_max_bytes() == std_cache_default_max_bytes,
                "stdlib-cache: unset MAX_MIB must return default");
        set_env_var("CLYNX_STD_CACHE_MAX_MIB", "0");
        require(resolve_stdlib_cache_max_bytes() == 0,
                "stdlib-cache: MAX_MIB=0 must disable cap (unlimited)");
        set_env_var("CLYNX_STD_CACHE_MAX_MIB", "16");
        require(resolve_stdlib_cache_max_bytes() == (uint64_t{16} << 20),
                "stdlib-cache: MAX_MIB=16 must return 16 MiB");
        set_env_var("CLYNX_STD_CACHE_MAX_MIB", "1048576"); // exactly 1 TiB (allowed upper bound)
        require(resolve_stdlib_cache_max_bytes() == (uint64_t{1048576} << 20),
                "stdlib-cache: MAX_MIB=1048576 (1 TiB) must succeed");
        for (const char* bad : {"abc", "-5", "1048577", "99999999999999999999", "016"}) {
            set_env_var("CLYNX_STD_CACHE_MAX_MIB", bad);
            require(resolve_stdlib_cache_max_bytes() == std_cache_default_max_bytes,
                    std::string("stdlib-cache: invalid/over-1TiB MAX_MIB '") + bad +
                        "' must fall back to default");
        }
        set_env_var("CLYNX_STD_CACHE_MAX_MIB", saved_clynx ? saved_clynx->c_str() : nullptr);
        set_env_var("CRUX_STD_CACHE_MAX_MIB", saved_crux ? saved_crux->c_str() : nullptr);
    }
    // 3b. Phase 4B stdlib bundle metadata MAC & key checks.
    {
        const FileDigest fd{product_digest(secret, "bundle-payload"), 4096};
        const std::string bmeta = format_std_bundle_meta(secret, fd);
        const auto parsed_bmeta = parse_std_bundle_meta(secret, bmeta);
        require(parsed_bmeta.has_value() && parsed_bmeta->size == fd.size &&
                    digest_equal(parsed_bmeta->digest, fd.digest),
                "std-bundle: meta round-trip failed");
        std::string bad_bmeta = bmeta;
        const auto pos = bad_bmeta.find("mac ");
        bad_bmeta[pos + 4] = bad_bmeta[pos + 4] == 'a' ? 'b' : 'a';
        require(!parse_std_bundle_meta(secret, bad_bmeta).has_value(),
                "std-bundle: tampered meta MAC accepted");
        require(!parse_std_bundle_meta(secret, std::string_view(bmeta).substr(0, 20)).has_value(),
                "std-bundle: truncated meta accepted");
        const std::vector<StdBundleMember> m1{
            {hash_bytes("k1"), hash_bytes("d1"), scratch / "1.o"},
            {hash_bytes("k2"), hash_bytes("d2"), scratch / "2.o"},
        };
        const Digest bk1 = std_bundle_key(secret, "x86_64-pc-windows-msvc", "x86_64", m1);
        const Digest bk2 = std_bundle_key(secret, "x86_64-unknown-linux-gnu", "x86_64", m1);
        require(!digest_equal(bk1, bk2), "std-bundle: triple must differentiate bundle key");

        // Member product_digest mismatch on disk must be refused before bundling/caching.
        std::vector<StdBundleMember> bad_members;
        for (size_t i = 0; i < std_bundle_min_objects; ++i) {
            const fs::path obj = scratch / ("bundle_m" + std::to_string(i) + ".o");
            const std::string data = "dummy-obj-payload-" + std::to_string(i);
            write_bytes(obj, data);
            Digest pd = product_digest(secret, data);
            if (i == 1) {
                pd[0] ^= 0xFFu; // Tampered expected digest vs disk bytes.
            }
            bad_members.push_back(StdBundleMember{hash_bytes("bk" + std::to_string(i)), pd, obj});
        }
        const auto rejected =
            prepare_std_bundle(secret, "x86_64-unknown-linux-gnu", "x86_64", bad_members,
                               scratch / "bundle-cache-reject", scratch / "bundle-stage-reject.a",
                               nullptr, /*coff_indexed=*/false);
        require(!rejected.has_value(), "std-bundle: prepare_std_bundle must refuse member whose "
                                       "on-disk bytes do not match product_digest");
    }
    // 3c. Phase 8B: COFF code-vs-data symbol classification, sound Windows partitioning fixpoint,
    // and dev-deps MAC sidecar / Bloom fast-index mitigations.
    {
        auto push_le16 = [](std::string& s, uint16_t v) {
            s.push_back(static_cast<char>(v & 0xFFU));
            s.push_back(static_cast<char>((v >> 8U) & 0xFFU));
        };
        auto push_le32 = [](std::string& s, uint32_t v) {
            s.push_back(static_cast<char>(v & 0xFFU));
            s.push_back(static_cast<char>((v >> 8U) & 0xFFU));
            s.push_back(static_cast<char>((v >> 16U) & 0xFFU));
            s.push_back(static_cast<char>((v >> 24U) & 0xFFU));
        };
        struct SynthSec {
            std::string name;
            uint32_t chars;
        };
        struct SynthSym {
            std::string name;
            uint32_t value;
            int16_t sec_num;
            uint8_t sclass;
        };
        auto make_coff = [&](const std::vector<SynthSec>& secs,
                             const std::vector<SynthSym>& syms) -> std::string {
            std::string strtab(4, '\0');
            auto add_str = [&](const std::string& n) -> uint32_t {
                const uint32_t off = static_cast<uint32_t>(strtab.size());
                strtab += n;
                strtab.push_back('\0');
                return off;
            };
            const uint32_t sym_off = 20U + static_cast<uint32_t>(secs.size()) * 40U;
            std::string obj;
            push_le16(obj, 0x8664U); // AMD64
            push_le16(obj, static_cast<uint16_t>(secs.size()));
            push_le32(obj, 0);
            push_le32(obj, sym_off);
            push_le32(obj, static_cast<uint32_t>(syms.size()));
            push_le16(obj, 0);
            push_le16(obj, 0);
            for (const auto& sec : secs) {
                char nm[8]{};
                // NOLINTNEXTLINE(bugprone-not-null-terminated-result): COFF section name field
                std::memcpy(nm, sec.name.data(), std::min<size_t>(8, sec.name.size()));
                obj.append(nm, 8);
                for (int k = 0; k < 7; ++k) {
                    push_le32(obj, 0);
                }
                push_le32(obj, sec.chars);
            }
            for (const auto& sym : syms) {
                if (sym.name.size() <= 8) {
                    char nm[8]{};
                    // NOLINTNEXTLINE(bugprone-not-null-terminated-result): COFF symbol name field
                    std::memcpy(nm, sym.name.data(), sym.name.size());
                    obj.append(nm, 8);
                } else {
                    push_le32(obj, 0);
                    push_le32(obj, add_str(sym.name));
                }
                push_le32(obj, sym.value);
                push_le16(obj, static_cast<uint16_t>(sym.sec_num));
                push_le16(obj, 0);
                obj.push_back(static_cast<char>(sym.sclass));
                obj.push_back('\0');
            }
            const uint32_t str_sz = static_cast<uint32_t>(strtab.size());
            strtab[0] = static_cast<char>(str_sz & 0xFFU);
            strtab[1] = static_cast<char>((str_sz >> 8U) & 0xFFU);
            strtab[2] = static_cast<char>((str_sz >> 16U) & 0xFFU);
            strtab[3] = static_cast<char>((str_sz >> 24U) & 0xFFU);
            obj += strtab;
            return obj;
        };
        auto make_ar = [&](const std::vector<std::pair<std::string, std::string>>& members) {
            std::string ar = "!<arch>\n";
            for (const auto& [name, body] : members) {
                char hdr[60];
                std::memset(hdr, ' ', sizeof(hdr));
                // NOLINTNEXTLINE(bugprone-not-null-terminated-result): ar 16-byte name field
                std::memcpy(hdr, name.data(), std::min<size_t>(16, name.size()));
                hdr[16] = '0';
                hdr[28] = '0';
                hdr[34] = '0';
                // NOLINTNEXTLINE(bugprone-not-null-terminated-result): ar 8-byte mode field
                std::memcpy(hdr + 40, "100644", 6);
                const std::string sz = std::to_string(body.size());
                // NOLINTNEXTLINE(bugprone-not-null-terminated-result): ar 10-byte size field
                std::memcpy(hdr + 48, sz.data(), std::min<size_t>(10, sz.size()));
                hdr[58] = '`';
                hdr[59] = '\n';
                ar.append(hdr, sizeof(hdr));
                ar += body;
                if ((body.size() & 1U) != 0U) {
                    ar.push_back('\n');
                }
            }
            return ar;
        };

        // 1. Single COFF object code vs data + undef classification.
        const std::string obj1 = make_coff({{".text", 0x60000020U}, {".data", 0xC0000040U}},
                                           {{"my_long_function_name", 0, 1, 2},
                                            {"my_long_global_data", 0, 2, 2},
                                            {"ext_dep_fn", 0, 0, 2}});
        CoffSymbolSummary s1;
        require(inspect_coff_object(obj1, s1),
                "dev-deps: inspect_coff_object failed on valid COFF");
        require(s1.defined_code == std::vector<std::string>{"my_long_function_name"},
                "dev-deps: code symbol misclassified");
        require(s1.defined_data == std::vector<std::string>{"my_long_global_data"},
                "dev-deps: data symbol misclassified");
        require(s1.undefined == std::vector<std::string>{"ext_dep_fn"},
                "dev-deps: undefined symbol missing");
        require(!s1.has_crt_section && !s1.has_drectve && !s1.has_weak_external,
                "dev-deps: unexpected special flags");

        // Special sections (.CRT$ / .drectve) and BigObj rejection.
        const std::string obj_crt =
            make_coff({{".CRT$XCU", 0x40000040U}, {".drectve", 0x00100A00U}}, {});
        CoffSymbolSummary s_crt;
        require(inspect_coff_object(obj_crt, s_crt) && s_crt.has_crt_section && s_crt.has_drectve,
                "dev-deps: failed to flag .CRT$ and .drectve");
        std::string bigobj(56, '\0');
        bigobj[2] = '\xFF';
        bigobj[3] = '\xFF';
        CoffSymbolSummary s_big;
        require(!inspect_coff_object(bigobj, s_big), "dev-deps: BigObj must be rejected");
        // Unknown COFF machine value must be rejected.
        std::string bad_mach = obj1;
        bad_mach[0] = '\x34';
        bad_mach[1] = '\x12';
        CoffSymbolSummary s_badm;
        require(!inspect_coff_object(bad_mach, s_badm),
                "dev-deps: unknown COFF machine must be rejected");
        // BSD `#1/` extended archive member name must be rejected.
        CoffSymbolSummary s_bsd;
        require(!inspect_coff_archive(make_ar({{"#1/12", obj1}}), s_bsd),
                "dev-deps: BSD #1/ archive member must be rejected");

        // 2. Archive inspection merges members and strips intra-archive definitions from undefs.
        const std::string m_a =
            make_coff({{".text", 0x60000020U}}, {{"fn_a", 0, 1, 2}, {"internal_tbl", 0, 0, 2}});
        const std::string m_b =
            make_coff({{".text", 0x60000020U}, {".rdata", 0x40000040U}},
                      {{"fn_b", 0, 1, 2}, {"internal_tbl", 0, 2, 2}, {"outside_fn", 0, 0, 2}});
        CoffSymbolSummary ar_sum;
        require(inspect_coff_archive(make_ar({{"a.o/", m_a}, {"b.o/", m_b}}), ar_sum),
                "dev-deps: inspect_coff_archive failed");
        require(ar_sum.defined_code == (std::vector<std::string>{"fn_a", "fn_b"}),
                "dev-deps: archive defined_code mismatch");
        require(ar_sum.defined_data == (std::vector<std::string>{"internal_tbl"}),
                "dev-deps: archive defined_data mismatch");
        require(ar_sum.undefined == (std::vector<std::string>{"outside_fn"}),
                "dev-deps: archive should strip intra-archive def from undefined");

        // 3. Export symbol filter.
        require(is_exportable_dev_deps_symbol("std$io$println"), "dev-deps: crux sym must pass");
        require(is_exportable_dev_deps_symbol("crux_sqlite_3_54_sqlite3_open"),
                "dev-deps: vendor C sym must pass");
        require(!is_exportable_dev_deps_symbol("main") &&
                    !is_exportable_dev_deps_symbol("DllMain") &&
                    !is_exportable_dev_deps_symbol("__local_stdio_printf_options") &&
                    !is_exportable_dev_deps_symbol("?foo@@YAXH@Z") &&
                    !is_exportable_dev_deps_symbol("__real@4000") &&
                    !is_exportable_dev_deps_symbol(".text"),
                "dev-deps: blocked/internal symbols must not be exportable");

        // 4. Sound partitioning fixpoint: EXE->DATA kickout + transitive DLL->EXE kickout,
        // while internal-only DLL data stays safely inside the DLL.
        CoffSymbolSummary exe_obj;
        exe_obj.defined_code = {"main"};
        exe_obj.undefined = {"data_sym_0", "fn_safe_2", "fn_internal_holder"};
        std::vector<DevDepsCandidate> cands;
        // cand 0: defines data_sym_0 (referenced by EXE -> must move to EXE!)
        cands.push_back(
            {DevDepsCandidate::Kind::StdCgu, {{"fn_from_0"}, {"data_sym_0"}, {}}, true});
        // cand 1: calls fn_from_0 (now in EXE -> must transitively move to EXE!)
        cands.push_back({DevDepsCandidate::Kind::StdCgu, {{"fn_from_1"}, {}, {"fn_from_0"}}, true});
        // cand 2..5: clean std CGUs + one with internal-only data NOT referenced by EXE
        cands.push_back(
            {DevDepsCandidate::Kind::StdCgu, {{"fn_safe_2"}, {"internal_only_static"}, {}}, true});
        cands.push_back({DevDepsCandidate::Kind::StdCgu,
                         {{"fn_internal_holder"}, {}, {"internal_only_static"}},
                         true});
        cands.push_back({DevDepsCandidate::Kind::StdCgu, {{"fn_safe_4"}, {}, {}}, true});
        cands.push_back({DevDepsCandidate::Kind::StdCgu, {{"fn_safe_5"}, {}, {}}, true});
        cands.push_back({DevDepsCandidate::Kind::Runtime, {{"crux_allocate"}, {}, {}}, true});
        const auto mask = partition_dev_deps_windows({exe_obj}, cands);
        require(mask.size() == cands.size(), "dev-deps: partition unexpectedly failed");
        require(!mask[0] && !mask[1],
                "dev-deps: data-exporting cand 0 and its caller cand 1 must stay in EXE");
        require(mask[2] && mask[3] && mask[4] && mask[5] && mask[6],
                "dev-deps: internal-data & clean std CGUs + runtime must stay in DLL");

        // 4b. Weak externals in a VendorArchive must keep that archive out of the DLL.
        {
            CoffSymbolSummary weak_v;
            weak_v.defined_code = {"vendor_weak_fn"};
            weak_v.has_weak_external = true;
            std::vector<DevDepsCandidate> wc = cands;
            wc.push_back({DevDepsCandidate::Kind::VendorArchive, weak_v, true});
            const auto wmask = partition_dev_deps_windows({exe_obj}, wc);
            require(wmask.size() == wc.size() && !wmask.back(),
                    "dev-deps: vendor archive with weak externals must stay out of DLL");
        }

        // 4b2 (M2). Duplicate symbol definition between EXE and DLL candidate MUST kick the DLL
        // candidate (and any DLL candidate depending on it) back to EXE!
        {
            CoffSymbolSummary dup_exe = exe_obj;
            dup_exe.defined_code.push_back("fn_safe_2"); // collides with cand 2's defined_code
            std::vector<DevDepsCandidate> dc = cands;
            // Add 2 extra clean std CGUs so kicking cand 2 + cand 3 + fn_caller_of_2 still leaves
            // >= std_bundle_min_objects (4) clean std CGUs in the DLL.
            dc.push_back({DevDepsCandidate::Kind::StdCgu, {{"fn_safe_6"}, {}, {}}, true});
            dc.push_back({DevDepsCandidate::Kind::StdCgu, {{"fn_safe_7"}, {}, {}}, true});
            // Add a candidate that calls `fn_safe_2` so we also test cascading fixpoint kick-out.
            dc.push_back(
                {DevDepsCandidate::Kind::StdCgu, {{"fn_caller_of_2"}, {}, {"fn_safe_2"}}, true});
            const auto dmask = partition_dev_deps_windows({dup_exe}, dc);
            require(dmask.size() == dc.size() && !dmask[2] && !dmask[3] && !dmask.back(),
                    "dev-deps: duplicate EXE+DLL code symbol must kick cand & dependents to EXE");
            // Duplicate defined_data must also kick the DLL candidate back to EXE!
            CoffSymbolSummary dup_data_exe = exe_obj;
            dup_data_exe.defined_data.push_back("internal_only_static");
            const auto ddmask = partition_dev_deps_windows({dup_data_exe}, dc);
            require(ddmask.size() == dc.size() && !ddmask[2] && !ddmask[3] && !ddmask.back(),
                    "dev-deps: duplicate EXE+DLL data symbol must kick cand & dependents to EXE");
        }

        // 4c. Authenticated dev-deps-sidecar round-trip and tamper/path-traversal rejection.
        {
            const FileDigest rfd{product_digest(secret, "runtime-dll"), 12345};
            const std::string sc_ok = format_dev_deps_sidecar(
                secret, "dev-deps-0123456789abcdef0123456789abcdef.dll", rfd);
            const auto parsed_sc = parse_dev_deps_sidecar(secret, sc_ok);
            require(parsed_sc.has_value() && parsed_sc->has_runtime &&
                        parsed_sc->filename == "dev-deps-0123456789abcdef0123456789abcdef.dll" &&
                        parsed_sc->digest.size == rfd.size &&
                        digest_equal(parsed_sc->digest.digest, rfd.digest),
                    "dev-deps-sidecar: valid sidecar round-trip failed");
            const std::string sc_none = format_dev_deps_sidecar_none(secret);
            const auto parsed_none = parse_dev_deps_sidecar(secret, sc_none);
            require(parsed_none.has_value() && !parsed_none->has_runtime,
                    "dev-deps-sidecar: none sidecar round-trip failed");
            std::string sc_bad_mac = sc_ok;
            const auto mp = sc_bad_mac.find("mac ");
            sc_bad_mac[mp + 4] = sc_bad_mac[mp + 4] == 'a' ? 'b' : 'a';
            require(!parse_dev_deps_sidecar(secret, sc_bad_mac).has_value(),
                    "dev-deps-sidecar: tampered MAC must be rejected");
            for (const char* bad_name : {".", "..", "a/b.dll", "a\\b.dll", "C:x.dll"}) {
                const std::string forged = format_dev_deps_sidecar(secret, bad_name, rfd);
                require(!parse_dev_deps_sidecar(secret, forged).has_value(),
                        std::string("dev-deps-sidecar: unsafe filename must be rejected: ") +
                            bad_name);
            }
        }

        // 5. DevDeps MAC sidecar & key differentiation + Bloom fast-index rejection tests.
        const DevDepsMeta dm{FileDigest{product_digest(secret, "dll-bytes"), 65536},
                             FileDigest{product_digest(secret, "lib-bytes"), 8192}};
        const std::string dmeta = format_dev_deps_meta(secret, dm);
        const auto parsed_dm = parse_dev_deps_meta(secret, dmeta);
        require(parsed_dm.has_value() && parsed_dm->dll.size == dm.dll.size &&
                    parsed_dm->implib.size == dm.implib.size &&
                    digest_equal(parsed_dm->dll.digest, dm.dll.digest) &&
                    digest_equal(parsed_dm->implib.digest, dm.implib.digest),
                "dev-deps: meta round-trip failed");
        std::string bad_dm = dmeta;
        const auto mpos = bad_dm.find("mac ");
        bad_dm[mpos + 4] = bad_dm[mpos + 4] == 'a' ? 'b' : 'a';
        require(!parse_dev_deps_meta(secret, bad_dm).has_value(),
                "dev-deps: tampered meta MAC accepted");
        require(!parse_dev_deps_meta(secret, std::string_view(dmeta).substr(0, 30)).has_value(),
                "dev-deps: truncated meta accepted");

        DevDepsKeyInput ki1;
        ki1.triple = "x86_64-pc-windows-msvc";
        ki1.arch = "x86_64";
        ki1.debug_name = "none";
        ki1.linker_identity = "lld-link";
        ki1.runtime_fp = "rt1";
        ki1.int128_fp = "i128";
        ki1.include_runtime = true;
        ki1.vendor_members.push_back({"sqlite.a", "deadbeef", scratch / "sqlite.a"});
        DevDepsKeyInput ki2 = ki1;
        ki2.debug_name = "lines";
        require(!digest_equal(dev_deps_key(secret, ki1), dev_deps_key(secret, ki2)),
                "dev-deps: debug level must differentiate key");

        // Bloom fast-index: EXE referencing DLL data symbol must miss fast-hit; tampered idx MAC
        // must also miss fast-hit.
        const fs::path dd_cache = scratch / "dev-deps-bloom";
        fs::create_directories(dd_cache / "dev-deps");
        write_dev_deps_fast_index_windows(secret, ki1, cands, dd_cache);
        const std::string ki1_hex = to_hex(dev_deps_key(secret, ki1)).substr(0, 32);
        const fs::path idx_file = dd_cache / "dev-deps" / ("idx-" + ki1_hex + ".idx");
        require(fs::is_regular_file(idx_file), "dev-deps: fast index file was not written");
        // Write valid dummy dll/lib/sha so ONLY Bloom or MAC can reject.
        const std::string dummy_dll = "dummy-dll-payload";
        const std::string dummy_lib = "dummy-lib-payload";
        write_bytes(dd_cache / "dev-deps" / ("dev-deps-" + ki1_hex + ".dll"), dummy_dll);
        write_bytes(dd_cache / "dev-deps" / ("dev-deps-" + ki1_hex + ".lib"), dummy_lib);
        write_bytes(
            dd_cache / "dev-deps" / (ki1_hex + ".sha"),
            format_dev_deps_meta(
                secret,
                DevDepsMeta{FileDigest{product_digest(secret, dummy_dll), dummy_dll.size()},
                            FileDigest{product_digest(secret, dummy_lib), dummy_lib.size()}}));
        // Clean EXE (references only code symbol) hits fast path!
        CoffSymbolSummary clean_exe;
        clean_exe.defined_code = {"main"};
        clean_exe.undefined = {"fn_safe_2"};
        if (shared_link_available()) {
            const auto fast_ok =
                try_dev_deps_fast_hit_windows(secret, ki1, {clean_exe}, dd_cache, nullptr);
            require(fast_ok.has_value() && fast_ok->cache_hit,
                    "dev-deps: clean EXE must hit Bloom fast-path");
        }
        // EXE referencing `data_sym_0` (in Bloom filter) MUST miss fast path!
        const auto fast_data_miss =
            try_dev_deps_fast_hit_windows(secret, ki1, {exe_obj}, dd_cache, nullptr);
        require(!fast_data_miss.has_value(),
                "dev-deps: EXE referencing DLL DATA symbol must miss Bloom fast-path");
        // M2: EXE defining a code or data symbol present in DLL MUST miss fast path!
        {
            CoffSymbolSummary dup_code_exe;
            dup_code_exe.defined_code = {"fn_safe_2"};
            require(!try_dev_deps_fast_hit_windows(secret, ki1, {dup_code_exe}, dd_cache, nullptr)
                         .has_value(),
                    "dev-deps: EXE defining DLL code symbol must miss Bloom fast-path");
            CoffSymbolSummary dup_data_exe;
            dup_data_exe.defined_data = {"data_sym_0"};
            require(!try_dev_deps_fast_hit_windows(secret, ki1, {dup_data_exe}, dd_cache, nullptr)
                         .has_value(),
                    "dev-deps: EXE defining DLL data symbol must miss Bloom fast-path");
        }
        // Tampering idx MAC MUST miss fast path!
        auto idx_bytes = read_bounded(idx_file, 1U << 20U).text;
        idx_bytes[24] = static_cast<char>(static_cast<unsigned char>(idx_bytes[24]) ^ 0xFFU);
        write_bytes(idx_file, idx_bytes);
        const auto fast_tampered =
            try_dev_deps_fast_hit_windows(secret, ki1, {clean_exe}, dd_cache, nullptr);
        require(!fast_tampered.has_value(), "dev-deps: tampered fast-index MAC must be rejected");
    }
    // 4. Size-cap LRU eviction: evicts oldest untouched entry while preserving recently hit entry.
    {
        const fs::path lru_root = scratch / "std-lru";
        const StdlibCache lru(lru_root, secret);
        const Digest k1 = hash_bytes("lru-key-1");
        const Digest k2 = hash_bytes("lru-key-2");
        const Digest k3 = hash_bytes("lru-key-3");
        const std::string blob1(2048, 'A');
        const std::string blob2(2048, 'B');
        const std::string blob3(2048, 'C');
        const fs::path f1 = scratch / "lru1.o";
        const fs::path f2 = scratch / "lru2.o";
        const fs::path f3 = scratch / "lru3.o";
        write_bytes(f1, blob1);
        write_bytes(f2, blob2);
        write_bytes(f3, blob3);
        lru.publish_object(k1, f1, blob1.size());
        lru.publish_object(k2, f2, blob2.size());
        lru.publish_object(k3, f3, blob3.size());
        // Age k1 (oldest), k2 (middle), k3 (newest).
        const auto now = fs::file_time_type::clock::now();
        fs::last_write_time(lru.object_path(k1), now - std::chrono::seconds(300));
        fs::last_write_time(lru.object_meta_path(k1), now - std::chrono::seconds(300));
        fs::last_write_time(lru.object_path(k2), now - std::chrono::seconds(200));
        fs::last_write_time(lru.object_meta_path(k2), now - std::chrono::seconds(200));
        fs::last_write_time(lru.object_path(k3), now - std::chrono::seconds(100));
        fs::last_write_time(lru.object_meta_path(k3), now - std::chrono::seconds(100));
        // Touch k1 via a cache hit so k2 becomes the oldest entry!
        require(lru.materialize_object(k1, scratch / "lru_hit1.o").has_value(),
                "stdlib-cache: LRU hit on k1 failed");
        // Each entry is ~2048 + ~190 bytes (~2240 B); budget 5000 B fits 2 entries, must evict k2.
        lru.trim_to_budget(5000);
        require(!fs::exists(lru.object_path(k2)) && !fs::exists(lru.object_meta_path(k2)),
                "stdlib-cache: LRU eviction must remove oldest untouched entry k2");
        require(lru.materialize_object(k1, scratch / "lru_after1.o").has_value(),
                "stdlib-cache: recently used entry k1 must survive LRU trim");
        require(lru.materialize_object(k3, scratch / "lru_after3.o").has_value(),
                "stdlib-cache: newest entry k3 must survive LRU trim");
    }
    std::printf("ok stdlib-cache\n");
    return 0;
}

void compiler_identity_tests(const fs::path& scratch) {
#if defined(_WIN32) || defined(__linux__)
    fs::create_directories(scratch);
    const auto file = scratch / "compiler.bin";
    const auto id = fingerprint("compiler A");
    const auto other = fingerprint("compiler B");
    auto put = [](std::string& data, size_t at, uint64_t value, size_t width) {
        for (size_t i = 0; i < width; ++i) {
            data.at(at + i) = static_cast<char>((value >> (i * 8)) & 255);
        }
    };
    std::string valid(1024, '\0');
    valid.replace(512, 72, "CRUXID01" + id);
#ifdef _WIN32
    valid.replace(0, 2, "MZ");
    put(valid, 60, 64, 4);
    valid.replace(64, 2, "PE");
    put(valid, 68, 0x8664, 2);
    put(valid, 70, 2, 2);
    put(valid, 84, 240, 2);
    put(valid, 88, 0x20b, 2);
    constexpr size_t entry = 64 + 24 + 240;
    constexpr size_t stride = 40;
    valid.replace(entry, 7, ".cruxid");
    put(valid, entry + 8, 73, 4);
    put(valid, entry + 16, 512, 4);
    put(valid, entry + 20, 512, 4);
    put(valid, entry + 36, 0x40000040U, 4);
#else
    valid.replace(0, 7, "\177ELF\2\1\1");
    put(valid, 16, 3, 2);
    put(valid, 18, 62, 2);
    put(valid, 20, 1, 4);
    put(valid, 40, 64, 8);
    put(valid, 52, 64, 2);
    put(valid, 58, 64, 2);
    put(valid, 60, 4, 2);
    put(valid, 62, 1, 2);
    put(valid, 128 + 4, 3, 4); // SHT_STRTAB
    put(valid, 128 + 24, 384, 8);
    put(valid, 128 + 32, 9, 8);
    valid.replace(385, 7, ".cruxid");
    constexpr size_t entry = 192;
    constexpr size_t stride = 64;
    put(valid, entry, 1, 4);
    put(valid, entry + 4, 1, 4);
    put(valid, entry + 8, 2, 8);
    put(valid, entry + 24, 512, 8);
    put(valid, entry + 32, 73, 8);
#endif
    write_bytes(file, valid);
    require(compiler_has_identity(file, id), "identity: valid record");
    require(!compiler_has_identity(file, other), "identity: mismatched build");
    const auto stamp = fs::last_write_time(file);
    const auto original = noop_toolchain(file, id);
    auto changed = valid;
    changed.replace(520, 64, other);
    write_bytes(file, changed);
    fs::last_write_time(file, stamp);
    const auto replacement = noop_toolchain(file, other);
    require(!compiler_has_identity(file, id) && compiler_has_identity(file, other) &&
                original.compiler == replacement.compiler &&
                original.identity() != replacement.identity(),
            "identity: stale verdict or no-op key on equal metadata");

    const auto reject = [&](const std::string& data) {
        write_bytes(file, data);
        require(!compiler_has_identity(file, id), "identity: accepted malformed image");
    };
    const auto corrupt = [&](size_t at, uint64_t value, size_t width) {
        auto bad = valid;
        put(bad, at, value, width);
        reject(bad);
    };
    for (const size_t length : {0U, 63U, 91U, 247U, 384U, 512U, 584U}) {
        reject(valid.substr(0, length));
    }
    reject(std::string(valid).replace(entry + stride, stride, valid, entry, stride));
    corrupt(0, 0, 1);
    corrupt(entry, 0, 1);
    corrupt(519, '2', 1);
    corrupt(584, 'X', 1);
#ifdef _WIN32
    corrupt(60, UINT32_MAX, 4);
    corrupt(70, UINT16_MAX, 2);
    corrupt(84, UINT16_MAX, 2);
    corrupt(entry + 8, 74, 4);
    corrupt(entry + 16, 513, 4);
    corrupt(entry + 20, UINT32_MAX, 4);
    corrupt(entry + 36, 0xc0000040U, 4);
#else
    corrupt(40, UINT64_MAX, 8);
    corrupt(60, UINT16_MAX, 2);
    corrupt(62, 4, 2);
    corrupt(128 + 32, UINT64_MAX, 8);
    corrupt(128 + 24, UINT64_MAX, 8);
    corrupt(entry, UINT32_MAX, 4);
    corrupt(entry + 8, 3, 8);
    corrupt(entry + 24, UINT64_MAX, 8);
    corrupt(entry + 32, 74, 8);
#endif
#else
    (void)scratch;
#endif
}

int daemon_tests(const fs::path& scratch) {
    compiler_identity_tests(scratch);
    auto push_u32 = [](std::string& out, uint32_t v) {
        out.push_back(static_cast<char>(v & 0xFFu));
        out.push_back(static_cast<char>((v >> 8) & 0xFFu));
        out.push_back(static_cast<char>((v >> 16) & 0xFFu));
        out.push_back(static_cast<char>((v >> 24) & 0xFFu));
    };

    // 1. Wire framing round-trip for StatusResp, StopResp, CompileReq, CompileResp.
    {
        DaemonStatus st_in;
        st_in.pid = 4242;
        st_in.uptime_secs = 123;
        st_in.requests_served = 7;
        st_in.rss_mib = 99;
        st_in.cache_entries = 128;
        st_in.build_id = "build-abc-123";
        st_in.endpoint = "\\\\.\\pipe\\clynx-daemon-test";

        const auto encoded_payload = encode_status_resp(st_in);
        require(encoded_payload.has_value(), "daemon: encode StatusResp payload");
        const auto frame_bytes = encode_daemon_frame(DaemonMsgType::StatusResp, *encoded_payload);
        require(frame_bytes.has_value(), "daemon: encode StatusResp frame failed");

        DaemonFrame decoded_frame;
        require(decode_daemon_frame(*frame_bytes, decoded_frame),
                "daemon: decode StatusResp frame");
        require(decoded_frame.type == DaemonMsgType::StatusResp, "daemon: StatusResp type");

        DaemonStatus st_out;
        require(decode_status_resp(decoded_frame.payload, st_out), "daemon: decode StatusResp");
        require(st_out.pid == st_in.pid && st_out.uptime_secs == st_in.uptime_secs &&
                    st_out.requests_served == st_in.requests_served &&
                    st_out.rss_mib == st_in.rss_mib &&
                    st_out.cache_entries == st_in.cache_entries &&
                    st_out.build_id == st_in.build_id && st_out.endpoint == st_in.endpoint,
                "daemon: StatusResp round-trip mismatch");
    }
    {
        const auto payload = encode_stop_resp(true);
        require(payload.has_value(), "daemon: encode StopResp payload");
        const auto frame_bytes = encode_daemon_frame(DaemonMsgType::StopResp, *payload);
        require(frame_bytes.has_value(), "daemon: encode StopResp frame");
        DaemonFrame decoded;
        require(decode_daemon_frame(*frame_bytes, decoded) &&
                    decoded.type == DaemonMsgType::StopResp,
                "daemon: decode StopResp frame");
        bool ok = false;
        require(decode_stop_resp(decoded.payload, ok) && ok, "daemon: decode StopResp payload");
    }
    {
        DaemonCompileReq req_in;
        req_in.build_id = fingerprint("compile-request");
        req_in.stdin_tty = true;
        req_in.stdout_tty = false;
        req_in.stderr_tty = true;
        req_in.cwd = "C:/work/proj";
        req_in.argv = {"cruxc", "build", "main.cx", "-o", "app.exe"};
        req_in.env = {{"PATH", "/usr/bin"}, {"CLYNX_STD_CACHE", "1"}};

        const auto payload = encode_compile_req(req_in);
        require(payload.has_value(), "daemon: encode CompileReq payload");
        const auto frame_bytes = encode_daemon_frame(DaemonMsgType::CompileReq, *payload);
        require(frame_bytes.has_value(), "daemon: encode CompileReq frame");
        DaemonFrame decoded;
        require(decode_daemon_frame(*frame_bytes, decoded) &&
                    decoded.type == DaemonMsgType::CompileReq,
                "daemon: decode CompileReq frame");

        DaemonCompileReq req_out;
        require(decode_compile_req(decoded.payload, req_out), "daemon: decode CompileReq");
        require(req_out.stdin_tty == req_in.stdin_tty && req_out.stdout_tty == req_in.stdout_tty &&
                    req_out.stderr_tty == req_in.stderr_tty && req_out.cwd == req_in.cwd &&
                    req_out.argv == req_in.argv && req_out.env == req_in.env &&
                    req_out.build_id == req_in.build_id,
                "daemon: CompileReq round-trip mismatch");
        auto old = *frame_bytes;
        old[8] = 1;
        require(!decode_daemon_frame(old, decoded), "daemon: reject v1 compile frame");
        for (const auto& malformed :
             {std::string(63, 'a'), std::string(65, 'a'), std::string(64, 'A'),
              std::string(64, 'g'), std::string(64, '\0')}) {
            req_in.build_id = malformed;
            require(!encode_compile_req(req_in) &&
                        !decode_compile_req(malformed + payload->substr(64), req_out),
                    "daemon: malformed build ID");
        }
    }
    {
        DaemonCompileResp resp_in;
        resp_in.exit_code = 1;
        resp_in.daemon_hit = true;
        resp_in.rss_mib = 256;
        resp_in.requests_served = 42;
        resp_in.cache_entries = 199;
        resp_in.stdout_bytes = "Built app.exe\n";
        resp_in.stderr_bytes = "warning: unused variable\n";

        const auto payload = encode_compile_resp(resp_in);
        require(payload.has_value(), "daemon: encode CompileResp payload");
        const auto frame_bytes = encode_daemon_frame(DaemonMsgType::CompileResp, *payload);
        require(frame_bytes.has_value(), "daemon: encode CompileResp frame");
        DaemonFrame decoded;
        require(decode_daemon_frame(*frame_bytes, decoded) &&
                    decoded.type == DaemonMsgType::CompileResp,
                "daemon: decode CompileResp frame");

        DaemonCompileResp resp_out;
        require(decode_compile_resp(decoded.payload, resp_out), "daemon: decode CompileResp");
        require(resp_out.exit_code == resp_in.exit_code &&
                    resp_out.daemon_hit == resp_in.daemon_hit &&
                    resp_out.rss_mib == resp_in.rss_mib &&
                    resp_out.requests_served == resp_in.requests_served &&
                    resp_out.cache_entries == resp_in.cache_entries &&
                    resp_out.stdout_bytes == resp_in.stdout_bytes &&
                    resp_out.stderr_bytes == resp_in.stderr_bytes,
                "daemon: CompileResp round-trip mismatch");
    }

    // 2. Oversized & malformed frame rejection.
    {
        const std::string huge(daemon_max_frame_bytes + 1, 'x');
        require(!encode_daemon_frame(DaemonMsgType::CompileReq, huge).has_value(),
                "daemon: encode must reject > 4 MiB payload");

        DaemonFrame out;
        // Truncated header
        require(!decode_daemon_frame("CLXD01", out), "daemon: reject truncated header");
        // Bad magic
        std::string bad_magic = "BADMAGIC";
        push_u32(bad_magic, daemon_protocol_version);
        push_u32(bad_magic, 1u);
        push_u32(bad_magic, 0u);
        require(!decode_daemon_frame(bad_magic, out), "daemon: reject bad magic");
        // Bad version
        std::string bad_ver(daemon_magic, 8);
        push_u32(bad_ver, 99u);
        push_u32(bad_ver, 1u);
        push_u32(bad_ver, 0u);
        require(!decode_daemon_frame(bad_ver, out), "daemon: reject bad version");
        // Unknown message type
        std::string bad_type(daemon_magic, 8);
        push_u32(bad_type, daemon_protocol_version);
        push_u32(bad_type, 0xFFu);
        push_u32(bad_type, 0u);
        require(!decode_daemon_frame(bad_type, out), "daemon: reject unknown type");
        // Oversized length field in header (> 4 MiB)
        std::string oversize_hdr(daemon_magic, 8);
        push_u32(oversize_hdr, daemon_protocol_version);
        push_u32(oversize_hdr, 1u);
        push_u32(oversize_hdr, static_cast<uint32_t>(daemon_max_frame_bytes + 1));
        require(!decode_daemon_frame(oversize_hdr, out), "daemon: reject oversized header length");
        // Trailing bytes
        auto valid = encode_daemon_frame(DaemonMsgType::StatusReq, {});
        require(valid.has_value(), "daemon: encode StatusReq");
        valid->push_back('Z');
        require(!decode_daemon_frame(*valid, out), "daemon: reject trailing bytes");
    }

    // 3. Count clamping BEFORE .reserve(...) (forged counts must fail cleanly without OOM).
    // Wire layout of CompileReq: build ID (64 hex bytes), cwd(str), argc(u32), argv[argc](str),
    // envc(u32), env[envc](str,str), stdin_tty(u8), stdout_tty(u8), stderr_tty(u8).
    {
        DaemonCompileReq req;
        // Forged cwd_len = 0xFFFFFFFF
        std::string bad_cwd(64, 'b');
        push_u32(bad_cwd, 0xFFFFFFFFu);
        require(!decode_compile_req(bad_cwd, req), "daemon: reject forged cwd_len");

        // Forged argc = 0xFFFFFFFF
        std::string bad_argc_max(64, 'b');
        push_u32(bad_argc_max, 0u);          // cwd_len = 0
        push_u32(bad_argc_max, 0xFFFFFFFFu); // argc
        require(!decode_compile_req(bad_argc_max, req), "daemon: reject argc=0xFFFFFFFF");

        // Forged argc > daemon_max_argv_count (even with plenty of trailing bytes)
        std::string bad_argc_cap(64, 'b');
        push_u32(bad_argc_cap, 0u); // cwd_len = 0
        push_u32(bad_argc_cap, daemon_max_argv_count + 1);
        bad_argc_cap.append((static_cast<size_t>(daemon_max_argv_count) + 2U) * 4U, '\0');
        require(!decode_compile_req(bad_argc_cap, req), "daemon: reject argc > cap");

        // Forged argc > remaining / 4 (e.g. argc=100 with only 20 bytes left)
        std::string bad_argc_rem(64, 'b');
        push_u32(bad_argc_rem, 0u); // cwd_len = 0
        push_u32(bad_argc_rem, 100u);
        bad_argc_rem.append(20, '\0');
        require(!decode_compile_req(bad_argc_rem, req), "daemon: reject argc > remaining/4");

        // Forged envc = 0xFFFFFFFF
        std::string bad_envc_max(64, 'b');
        push_u32(bad_envc_max, 0u);          // cwd_len = 0
        push_u32(bad_envc_max, 0u);          // argc = 0
        push_u32(bad_envc_max, 0xFFFFFFFFu); // envc
        require(!decode_compile_req(bad_envc_max, req), "daemon: reject envc=0xFFFFFFFF");

        // Forged envc > daemon_max_env_count (even with plenty of trailing bytes)
        std::string bad_envc_cap(64, 'b');
        push_u32(bad_envc_cap, 0u); // cwd_len = 0
        push_u32(bad_envc_cap, 0u); // argc = 0
        push_u32(bad_envc_cap, daemon_max_env_count + 1);
        bad_envc_cap.append((static_cast<size_t>(daemon_max_env_count) + 2U) * 8U, '\0');
        require(!decode_compile_req(bad_envc_cap, req), "daemon: reject envc > cap");

        // Forged envc > remaining / 8
        std::string bad_envc_rem(64, 'b');
        push_u32(bad_envc_rem, 0u); // cwd_len = 0
        push_u32(bad_envc_rem, 0u); // argc = 0
        push_u32(bad_envc_rem, 100u);
        bad_envc_rem.append(40, '\0');
        require(!decode_compile_req(bad_envc_rem, req), "daemon: reject envc > remaining/8");

        // Forged CompileResp stdout_len = 0xFFFFFFFF (after 4-byte exit_code)
        DaemonCompileResp resp;
        std::string bad_resp;
        push_u32(bad_resp, 0u); // exit_code
        push_u32(bad_resp, 0xFFFFFFFFu);
        require(!decode_compile_resp(bad_resp, resp), "daemon: reject forged CompileResp len");

        // Oversized StatusResp rejected before .reserve(...) and on decode
        DaemonStatus huge_st;
        huge_st.build_id.assign(daemon_max_frame_bytes, 'a');
        require(!encode_status_resp(huge_st).has_value(),
                "daemon: encode_status_resp must reject oversized fields");
        DaemonStatus parsed_st;
        std::string huge_st_payload(daemon_max_frame_bytes + 1, '\0');
        require(!decode_status_resp(huge_st_payload, parsed_st),
                "daemon: decode_status_resp must reject > 4 MiB payload");
    }

    // 4. Endpoint key isolation & safe address (never in %TEMP% / $TMPDIR).
    {
        const fs::path fake_exe = fs::current_path() / "cruxc";
        const std::string k1 = daemon_endpoint_key("build-id-1", fake_exe);
        const std::string k2 = daemon_endpoint_key("build-id-2", fake_exe);
        require(k1.size() == 32 && k2.size() == 32 && k1 != k2,
                "daemon: endpoint key must change when build_id changes");
        // UAC / Integrity-Level boundary: medium vs high integrity and non-elevated vs elevated
        // must never share a daemon endpoint key.
        const std::string k_med =
            daemon_endpoint_key_for_identity("build-id-1", fake_exe, "S-1-5-21-1000", 8192, false);
        const std::string k_high =
            daemon_endpoint_key_for_identity("build-id-1", fake_exe, "S-1-5-21-1000", 12288, false);
        const std::string k_elev =
            daemon_endpoint_key_for_identity("build-id-1", fake_exe, "S-1-5-21-1000", 12288, true);
        require(k_med != k_high && k_high != k_elev && k_med != k_elev,
                "daemon: endpoint key must separate integrity RIDs and UAC elevation");
        const std::string addr = daemon_endpoint_address("build-id-1", fake_exe);
        require(!addr.empty(), "daemon: endpoint address non-empty");
#ifdef _WIN32
        require(addr.rfind("\\\\.\\pipe\\clynx-daemon-", 0) == 0,
                "daemon: Windows endpoint must be a named pipe under \\\\.\\pipe\\clynx-daemon-");
#else
        require(addr.find("daemon-") != std::string::npos && addr.ends_with(".sock"),
                "daemon: POSIX endpoint must end with .sock");
#endif
    }

    // 5. Bypass policy checks.
    {
        auto bypassed = [](std::initializer_list<const char*> args) {
            std::vector<const char*> vec(args);
            return daemon_should_bypass(static_cast<int>(vec.size()), vec.data());
        };
        require(!bypassed({"cruxc", "build", "main.cx", "-o", "app.exe"}),
                "daemon: normal build must not bypass");
        require(!bypassed({"cruxc", "check", "main.cx"}), "daemon: normal check must not bypass");
        require(bypassed({"cruxc", "build", "main.cx", "--no-daemon"}),
                "daemon: --no-daemon must bypass");
        require(bypassed({"cruxc", "build", "main.cx", "--no-incremental"}),
                "daemon: --no-incremental must bypass");
        require(bypassed({"cruxc", "build", "main.cx", "--verify-incremental"}),
                "daemon: --verify-incremental must bypass");
        require(bypassed({"cruxc", "build", "main.cx", "--emit-llvm"}),
                "daemon: --emit-llvm must bypass");
        require(bypassed({"cruxc", "build", "main.cx", "--dump-ast"}),
                "daemon: --dump-* must bypass");
        require(bypassed({"cruxc", "--daemon-serve"}), "daemon: --daemon-serve must bypass");
        require(bypassed({"cruxc", "--daemon-status"}), "daemon: --daemon-status must bypass");
        require(bypassed({"cruxc", "--daemon-stop"}), "daemon: --daemon-stop must bypass");
        require(bypassed({"cruxc", "--help"}), "daemon: --help must bypass");
        require(bypassed({"cruxc", "--version"}), "daemon: --version must bypass");
        require(bypassed({"cruxc", "--lsp"}), "daemon: --lsp must bypass");
        require(bypassed({"cruxc", "run", "main.cx"}), "daemon: run must bypass");
        require(bypassed({"cruxc", "check", "-"}), "daemon: stdin - must bypass");
    }

    // 6. DaemonLru entry-count & byte-budget eviction + MRU promotion.
    {
        DaemonLru<std::string, std::string> lru(3, 100);
        lru.put("a", "111", 30);
        lru.put("b", "222", 30);
        lru.put("c", "333", 30);
        require(lru.size() == 3 && lru.total_bytes() == 90, "daemon-lru: initial 3 entries");
        // Promote "a" to MRU so "b" is LRU.
        auto* got_a = lru.get("a");
        require(got_a != nullptr && *got_a == "111", "daemon-lru: get(a) promotes MRU");
        // Insert "d" (30 bytes) -> exceeds entry cap (3) and byte cap (100), evicts "b" (and "c"
        // for bytes).
        lru.put("d", "444", 30);
        require(lru.get("b") == nullptr, "daemon-lru: LRU entry b must be evicted");
        require(lru.get("a") != nullptr && lru.get("d") != nullptr,
                "daemon-lru: MRU entries a and d must survive");
        require(lru.size() <= 3 && lru.total_bytes() <= 100, "daemon-lru: caps respected");
        // Oversized single item (> max_bytes) must not be inserted.
        lru.put("huge", "xxx", 101);
        require(lru.get("huge") == nullptr, "daemon-lru: item > max_bytes rejected");
        // Update existing key adjusts byte budget.
        const size_t before_bytes = lru.total_bytes();
        lru.put("d", "4444", 40);
        require(lru.total_bytes() == before_bytes + 10, "daemon-lru: replace updates byte count");
        // take() removes and adjusts byte count.
        auto taken = lru.take("d");
        require(taken.has_value() && *taken == "4444" && lru.get("d") == nullptr,
                "daemon-lru: take removes entry");
        lru.clear();
        require(lru.size() == 0 && lru.total_bytes() == 0, "daemon-lru: clear empties cache");
    }

    // 7. Mid-build edit race guard (B1): daemon_capture_warm_non_root_stamps must refuse to store
    //    if a non-root file changed on disk between read and store, even when mtime is backdated
    //    outside the racy window with identical byte length.
    {
        fs::create_directories(scratch);
        const fs::path dep_path = scratch / "midbuild_dep.cx";
        const std::string orig_text = "module dep;\npub fn val(): i32 { return 11; }\n";
        const std::string race_text = "module dep;\npub fn val(): i32 { return 99; }\n";
        require(orig_text.size() == race_text.size(), "daemon-b1: same-size fixture");
        write_bytes(dep_path, orig_text);
        const auto old_time = fs::file_time_type::clock::now() - std::chrono::seconds(10);
        fs::last_write_time(dep_path, old_time);
        const auto stat_at_read = query_file_stat(dep_path);
        require(stat_at_read.has_value(), "daemon-b1: initial stat failed");

        Program prog;
        Source root_src;
        root_src.path = (scratch / "midbuild_main.cx").string();
        auto root = std::make_unique<Unit>();
        root->source = &root_src;
        root->module.name = "app";
        prog.units.push_back(std::move(root));

        Source dep_src;
        dep_src.path = dep_path.string();
        dep_src.text = orig_text;
        auto dep = std::make_unique<Unit>();
        dep->source = &dep_src;
        dep->module.name = "dep";
        dep->read_stat = stat_at_read;
        prog.units.push_back(std::move(dep));

        std::vector<WarmUnitStamp> stamps;
        // Before any mid-build edit: capture AND warm-program validation must both succeed.
        require(daemon_capture_warm_non_root_stamps(prog, size_t{1024} * 1024, stamps),
                "daemon-b1: clean capture must succeed");
        require(stamps.size() == 1 &&
                    digest_equal(stamps[0].compiled_raw_digest, hash_bytes(orig_text)),
                "daemon-b1: captured stamp must record compiled raw digest");

        WarmProgramEntry entry;
        entry.program = std::make_unique<Program>(std::move(prog));
        entry.non_root_stamps = stamps;
        require(daemon_validate_warm_program(entry, size_t{1024} * 1024, 1),
                "daemon-b1: daemon_validate_warm_program must accept unchanged non-root file");

        // Simulate mid-build edit + backdate mtime > 10s into the past.
        write_bytes(dep_path, race_text);
        fs::last_write_time(dep_path, old_time);
        std::vector<WarmUnitStamp> stamps_after;
        require(
            !daemon_capture_warm_non_root_stamps(*entry.program, size_t{1024} * 1024, stamps_after),
            "daemon-b1: mid-build edit (even backdated with same size) must refuse warm cache "
            "store");

        // Also verify daemon_validate_warm_program rejects the populated entry now that
        // dep.cx has changed on disk (ctime/digest drift).
        require(!daemon_validate_warm_program(entry, size_t{1024} * 1024, 1),
                "daemon-b1: daemon_validate_warm_program must reject drifted non-root file");

        // Phase 7A: daemon_diff_warm_program classifies edited user non-root units as dirty
        // while keeping usable=true, and forces full miss (usable=false) on shipped_std drift.
        {
            Source root_check;
            root_check.path = root_src.path;
            root_check.text = "module app;\nimport dep;\nfn main(): i32 { return dep::val(); }\n";
            entry.root_source = std::make_unique<Source>(root_check);
            WarmProgramDiff diff;
            require(daemon_diff_warm_program(entry, root_check, size_t{1024} * 1024, 1, diff),
                    "daemon-p7a: user non-root edit must stay usable");
            require(diff.usable && !diff.root_dirty && diff.dirty_non_root.size() == 1 &&
                        diff.dirty_non_root[0].unit_index == 1 &&
                        diff.dirty_non_root[0].source_text == race_text,
                    "daemon-p7a: must classify unit 1 as dirty with freshly read text");

            // Shipped std edit must force full miss (`usable == false`).
            entry.program->units[1]->shipped_std = true;
            WarmProgramDiff std_diff;
            require(
                !daemon_diff_warm_program(entry, root_check, size_t{1024} * 1024, 1, std_diff) &&
                    !std_diff.usable,
                "daemon-p7a: shipped_std edit must force full miss");
            entry.program->units[1]->shipped_std = false;

            // Root stubbed flag forces root_dirty = true even when root text matches.
            entry.root_stubbed = true;
            WarmProgramDiff stub_diff;
            require(
                daemon_diff_warm_program(entry, root_check, size_t{1024} * 1024, 1, stub_diff) &&
                    stub_diff.root_dirty,
                "daemon-p7a: root_stubbed must force root_dirty=true");
        }
    }

    // 8. Phase 6B: Pool slot isolation, env-override request building, and non-blocking STATUS
    //    while a CompileReq is actively blocked inside daemon_serve.
    {
        const fs::path fake_exe = fs::current_path() / "cruxc";
        const std::string k0_default = daemon_endpoint_key("build-id-p6b", fake_exe);
        const std::string k0 = daemon_endpoint_key("build-id-p6b", fake_exe, 0);
        const std::string k1 = daemon_endpoint_key("build-id-p6b", fake_exe, 1);
        const std::string k2 = daemon_endpoint_key("build-id-p6b", fake_exe, 2);
        const std::string k3 = daemon_endpoint_key("build-id-p6b", fake_exe, 3);
        require(k0_default == k0, "daemon-p6b: slot 0 must match default primary key");
        require(k0 != k1 && k0 != k2 && k0 != k3 && k1 != k2 && k1 != k3 && k2 != k3,
                "daemon-p6b: pool slots 0..3 must have distinct endpoint keys");

        const auto req_merged =
            build_daemon_compile_req({"cruxc", "build", "main.cx", "--daemon", "-o", "app.exe"},
                                     {{"CRUX_INTERNAL_NOOP_CHECKED", "miss"},
                                      {"CLYNX_COLOR", "never"},
                                      {"CLYNX_DAEMON", "1"}},
                                     true);
        require(!req_merged.stdin_tty && !req_merged.stdout_tty && !req_merged.stderr_tty,
                "daemon-p6b: capture_stdio must clear tty flags");
        require(std::find(req_merged.argv.begin(), req_merged.argv.end(), "--daemon") ==
                    req_merged.argv.end(),
                "daemon-p6b: --daemon must be stripped from request argv");
        bool saw_noop = false, saw_color = false, saw_daemon = false;
        for (const auto& [ek, ev] : req_merged.env) {
            if (ek == "CRUX_INTERNAL_NOOP_CHECKED" && ev == "miss") {
                saw_noop = true;
            }
            if (ek == "CLYNX_COLOR" && ev == "never") {
                saw_color = true;
            }
            if (ek == "CLYNX_DAEMON") {
                saw_daemon = true;
            }
        }
        require(saw_noop && saw_color && !saw_daemon,
                "daemon-p6b: env overrides must merge forwarded keys and filter CLYNX_DAEMON");

        // Non-blocking STATUS test against a live in-process daemon_serve server.
        const std::string unique_bid = fingerprint(
            "p6b-nonblock-" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::promise<void> compile_started;
        std::promise<void> release_compile;
        std::shared_future<void> release_future = release_compile.get_future().share();
        std::atomic<bool> started_once{false};

        DaemonServeOptions opts;
        opts.idle_timeout_secs = 30;
        opts.max_rss_mib = 0; // disable RSS eviction in unit test
        opts.pool_slot = 0;
        opts.build_id = unique_bid;
        opts.compiler_exe = fake_exe;

        std::thread server_thread([&]() {
            (void)daemon_serve(
                opts,
                [&](const DaemonCompileReq&) -> DaemonCompileResp {
                    if (!started_once.exchange(true)) {
                        compile_started.set_value();
                    }
                    (void)release_future.wait_for(std::chrono::seconds(10));
                    DaemonCompileResp r;
                    r.exit_code = 0;
                    r.stdout_bytes = "compiled-ok\n";
                    return r;
                },
                nullptr, []() -> uint64_t { return 7; });
        });

        // Wait for server to bind and answer initial STATUS.
        bool ready = false;
        const auto bind_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (std::chrono::steady_clock::now() < bind_deadline) {
            if (daemon_query_status(unique_bid, fake_exe)) {
                ready = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        require(ready, "daemon-p6b: in-process daemon_serve did not become ready");

        DaemonCompileResp compile_resp;
        std::atomic<bool> compile_ok{false};
        std::thread client_thread([&]() {
            DaemonCompileReq creq;
            creq.argv = {"cruxc", "check", "main.cx"};
            compile_ok.store(
                daemon_try_compile(unique_bid, fake_exe, creq, compile_resp, false, 0));
        });

        // Wait until handler is actively executing and blocked.
        require(compile_started.get_future().wait_for(std::chrono::seconds(3)) ==
                    std::future_status::ready,
                "daemon-p6b: compile handler did not start");

        // Query STATUS while the compile is blocked: must answer immediately (< 1000ms).
        const auto st_start = std::chrono::steady_clock::now();
        const auto mid_status = daemon_query_status(unique_bid, fake_exe);
        const auto st_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - st_start)
                               .count();
        release_compile.set_value();
        client_thread.join();

        require(mid_status.has_value(),
                "daemon-p6b: STATUS must succeed while CompileReq is active");
        require(st_ms < 1000, "daemon-p6b: STATUS blocked behind active CompileReq");
        require(mid_status->cache_entries == 7, "daemon-p6b: STATUS cache_entries mismatch");
        require(compile_ok.load() && compile_resp.exit_code == 0 &&
                    compile_resp.stdout_bytes == "compiled-ok\n" &&
                    compile_resp.requests_served == 1,
                "daemon-p6b: blocked CompileReq must complete cleanly after release");

        const auto after_status = daemon_query_status(unique_bid, fake_exe);
        require(after_status.has_value() && after_status->requests_served == 1,
                "daemon-p6b: requests_served must increment after compile");
        require(daemon_request_stop(unique_bid, fake_exe),
                "daemon-p6b: daemon_request_stop must succeed");
        server_thread.join();
    }

    std::printf("ok daemon\n");
    return 0;
}

int fast_x64_tests(const fs::path&) {
    const auto a = fast_x64_selftest_objects();
    const auto b = fast_x64_selftest_objects();
    require(!a.coff_bytes.empty() && a.coff_bytes == b.coff_bytes,
            "fast_x64 COFF output must be 100% deterministic");
    require(!a.elf_bytes.empty() && a.elf_bytes == b.elf_bytes,
            "fast_x64 ELF64 output must be 100% deterministic");

    auto rd16 = [](const std::string& s, size_t o) -> uint16_t {
        return static_cast<uint16_t>(static_cast<uint8_t>(s[o]) |
                                     (static_cast<uint8_t>(s[o + 1]) << 8U));
    };
    auto rd32 = [](const std::string& s, size_t o) -> uint32_t {
        return static_cast<uint32_t>(static_cast<uint8_t>(s[o])) |
               (static_cast<uint32_t>(static_cast<uint8_t>(s[o + 1])) << 8U) |
               (static_cast<uint32_t>(static_cast<uint8_t>(s[o + 2])) << 16U) |
               (static_cast<uint32_t>(static_cast<uint8_t>(s[o + 3])) << 24U);
    };
    auto rd64 = [&](const std::string& s, size_t o) -> uint64_t {
        return static_cast<uint64_t>(rd32(s, o)) | (static_cast<uint64_t>(rd32(s, o + 4)) << 32U);
    };

    // Validate COFF header, sections, relocations, symbol table, string table, and timestamp==0.
    require(a.coff_bytes.size() >= 20, "COFF header size");
    require(rd16(a.coff_bytes, 0) == 0x8664U, "COFF machine AMD64");
    const uint16_t coff_secs = rd16(a.coff_bytes, 2);
    require(coff_secs == 6,
            "COFF expected 6 sections (.text, .rdata, .rdata$vtab, .data, .bss, COMDAT)");
    require(rd32(a.coff_bytes, 4) == 0U, "COFF TimeDateStamp must be 0");
    const uint32_t coff_sym_off = rd32(a.coff_bytes, 8);
    const uint32_t coff_num_syms = rd32(a.coff_bytes, 12);
    require(coff_sym_off > 20U + coff_secs * 40U && coff_num_syms >= 10,
            "COFF symbol table offset & count");
    const size_t strtab_off = coff_sym_off + static_cast<size_t>(coff_num_syms) * 18U;
    require(strtab_off + 4 <= a.coff_bytes.size(), "COFF string table present");
    require(strtab_off + rd32(a.coff_bytes, strtab_off) == a.coff_bytes.size(),
            "COFF string table exact end");
    // Verify COMDAT section flag on section 5 (.text$comdat_fn)
    const uint32_t comdat_flags = rd32(a.coff_bytes, 20U + 5U * 40U + 36U);
    require((comdat_flags & 0x00001000U) != 0, "COFF COMDAT section flag set");

    // Validate ELF64 header, section headers, .rodata vs .data.rel.ro (SHF_WRITE),
    // R_X86_64_REX_GOTPCRELX, SHT_GROUP, SHT_RELA, .note.GNU-stack, .symtab.
    require(a.elf_bytes.size() >= 64, "ELF64 header size");
    require(a.elf_bytes[0] == 0x7F && a.elf_bytes[1] == 'E' && a.elf_bytes[2] == 'L' &&
                a.elf_bytes[3] == 'F',
            "ELF64 magic");
    require(static_cast<uint8_t>(a.elf_bytes[4]) == 2U, "ELFCLASS64");
    require(static_cast<uint8_t>(a.elf_bytes[5]) == 1U, "ELFDATA2LSB");
    require(rd16(a.elf_bytes, 16) == 1U, "ET_REL");
    require(rd16(a.elf_bytes, 18) == 62U, "EM_X86_64");
    const uint64_t shoff = rd64(a.elf_bytes, 40);
    const uint16_t shnum = rd16(a.elf_bytes, 60);
    const uint16_t shstrndx = rd16(a.elf_bytes, 62);
    require(shnum >= 11 && shstrndx < shnum, "ELF64 section count & shstrndx");
    require(shoff + static_cast<uint64_t>(shnum) * 64U == a.elf_bytes.size(),
            "ELF64 section headers exact end");
    const size_t shstr_hdr = static_cast<size_t>(shoff) + static_cast<size_t>(shstrndx) * 64U;
    const uint64_t shstr_off = rd64(a.elf_bytes, shstr_hdr + 24);
    const uint64_t shstr_sz = rd64(a.elf_bytes, shstr_hdr + 32);
    auto sec_name = [&](uint32_t name_off) -> std::string {
        if (name_off >= shstr_sz) {
            return {};
        }
        std::string out;
        for (size_t k = static_cast<size_t>(shstr_off + name_off);
             k < static_cast<size_t>(shstr_off + shstr_sz) && a.elf_bytes[k] != '\0'; ++k) {
            out.push_back(a.elf_bytes[k]);
        }
        return out;
    };
    bool saw_group = false, saw_symtab = false, saw_rela = false;
    bool saw_rodata = false, saw_relro = false, saw_gotpcrelx = false;
    bool saw_eh_frame = false, saw_rela_eh_frame = false;
    uint32_t comdat_rela_idx = 0;
    std::vector<uint32_t> group_members;
    for (uint16_t i = 0; i < shnum; ++i) {
        const size_t off = static_cast<size_t>(shoff) + static_cast<size_t>(i) * 64U;
        const std::string nm = sec_name(rd32(a.elf_bytes, off + 0));
        const uint32_t shtype = rd32(a.elf_bytes, off + 4);
        const uint64_t shflags = rd64(a.elf_bytes, off + 8);
        const uint64_t foff = rd64(a.elf_bytes, off + 24);
        const uint64_t fsz = rd64(a.elf_bytes, off + 32);
        if (nm == ".rodata") {
            saw_rodata = true;
            require((shflags & 0x3U) == 0x2U, "ELF64 .rodata must be SHF_ALLOC without SHF_WRITE");
        } else if (nm == ".data.rel.ro.vtab") {
            saw_relro = true;
            require((shflags & 0x3U) == 0x3U,
                    "ELF64 relocated RData must map to .data.rel.ro.* with SHF_ALLOC|SHF_WRITE");
        } else if (nm == ".eh_frame") {
            saw_eh_frame = true;
            require(shtype == 1U && (shflags & 0x2U) == 0x2U && fsz >= 24 + 32,
                    "ELF64 .eh_frame must have CIE (24B) + FDEs (32B each)");
            require(rd32(a.elf_bytes, static_cast<size_t>(foff)) == 20U &&
                        rd32(a.elf_bytes, static_cast<size_t>(foff + 4)) == 0U,
                    "ELF64 .eh_frame CIE header valid");
        } else if (nm == ".rela.eh_frame") {
            saw_rela_eh_frame = true;
            require(shtype == 4U && fsz >= 48U, "ELF64 .rela.eh_frame has FDE relocations");
            for (uint64_t p = 0; p + 24 <= fsz; p += 24) {
                const uint32_t rtype = static_cast<uint32_t>(
                    rd64(a.elf_bytes, static_cast<size_t>(foff + p + 8)) & 0xFFFFFFFFULL);
                require(rtype == 2U, "ELF64 .rela.eh_frame entries must be R_X86_64_PC32");
            }
        } else if (nm == ".rela.text.comdat_fn") {
            comdat_rela_idx = i;
            require((shflags & 0x200U) != 0, "ELF64 COMDAT .rela section must have SHF_GROUP");
        }
        if (shtype == 17U) {
            saw_group = true;
            for (uint64_t p = 4; p + 4 <= fsz; p += 4) {
                group_members.push_back(rd32(a.elf_bytes, static_cast<size_t>(foff + p)));
            }
        } else if (shtype == 2U) {
            saw_symtab = true;
            const uint32_t first_global = rd32(a.elf_bytes, off + 44);
            require(first_global >= 1, "ELF64 .symtab sh_info >= 1");
        } else if (shtype == 4U) {
            saw_rela = true;
            for (uint64_t p = 0; p + 24 <= fsz; p += 24) {
                const uint32_t rtype = static_cast<uint32_t>(
                    rd64(a.elf_bytes, static_cast<size_t>(foff + p + 8)) & 0xFFFFFFFFULL);
                if (rtype == 42U) { // R_X86_64_REX_GOTPCRELX
                    saw_gotpcrelx = true;
                }
            }
        }
    }
    require(saw_group && saw_symtab && saw_rela, "ELF64 has SHT_GROUP, SHT_SYMTAB, SHT_RELA");
    require(saw_rodata && saw_relro && saw_gotpcrelx,
            "ELF64 has .rodata (RO), .data.rel.ro.vtab (SHF_WRITE), and R_X86_64_REX_GOTPCRELX");
    require(saw_eh_frame && saw_rela_eh_frame, "ELF64 has .eh_frame and .rela.eh_frame");
    require(comdat_rela_idx != 0 && std::find(group_members.begin(), group_members.end(),
                                              comdat_rela_idx) != group_members.end(),
            "ELF64 COMDAT .rela.text.comdat_fn is a member of SHT_GROUP");

    // Validate ELF64 PIC visibility policy via FastX64Sink: default-visibility defined symbol
    // (`ext_def_g`) uses R_X86_64_REX_GOTPCRELX (42), while local defined symbol (`loc_def_g`)
    // uses R_X86_64_PC32 (2).
    require(a.pic_vis_elf == b.pic_vis_elf && a.pic_vis_elf.size() >= 64,
            "PIC visibility ELF64 deterministic");
    {
        const auto& elf = a.pic_vis_elf;
        const uint64_t p_shoff = rd64(elf, 40);
        const uint16_t p_shnum = rd16(elf, 60);
        const uint16_t p_shstrndx = rd16(elf, 62);
        const size_t p_shstr_hdr =
            static_cast<size_t>(p_shoff) + static_cast<size_t>(p_shstrndx) * 64U;
        const uint64_t p_shstr_off = rd64(elf, p_shstr_hdr + 24);
        const uint64_t p_shstr_sz = rd64(elf, p_shstr_hdr + 32);
        auto p_str = [&](uint64_t tbl_off, uint64_t tbl_sz, uint32_t idx) -> std::string {
            if (idx >= tbl_sz) {
                return {};
            }
            std::string out;
            for (size_t k = static_cast<size_t>(tbl_off + idx);
                 k < static_cast<size_t>(tbl_off + tbl_sz) && elf[k] != '\0'; ++k) {
                out.push_back(elf[k]);
            }
            return out;
        };
        uint64_t sym_off = 0, sym_sz = 0, str_off = 0, str_sz = 0, rela_off = 0, rela_sz = 0;
        for (uint16_t i = 0; i < p_shnum; ++i) {
            const size_t o = static_cast<size_t>(p_shoff) + static_cast<size_t>(i) * 64U;
            const std::string nm = p_str(p_shstr_off, p_shstr_sz, rd32(elf, o));
            if (nm == ".symtab") {
                sym_off = rd64(elf, o + 24);
                sym_sz = rd64(elf, o + 32);
            } else if (nm == ".strtab") {
                str_off = rd64(elf, o + 24);
                str_sz = rd64(elf, o + 32);
            } else if (nm == ".rela.text") {
                rela_off = rd64(elf, o + 24);
                rela_sz = rd64(elf, o + 32);
            }
        }
        require(sym_sz > 0 && str_sz > 0 && rela_sz >= 48, "PIC vis ELF64 tables present");
        bool saw_ext_got = false, saw_loc_pc32 = false;
        for (uint64_t p = 0; p + 24 <= rela_sz; p += 24) {
            const uint64_t rinfo = rd64(elf, static_cast<size_t>(rela_off + p + 8));
            const uint32_t sidx = static_cast<uint32_t>(rinfo >> 32U);
            const uint32_t rtype = static_cast<uint32_t>(rinfo & 0xFFFFFFFFULL);
            require(static_cast<uint64_t>(sidx) * 24U + 24U <= sym_sz,
                    "PIC vis sym index in range");
            const uint32_t st_name =
                rd32(elf, static_cast<size_t>(sym_off + static_cast<uint64_t>(sidx) * 24U));
            const std::string sname = p_str(str_off, str_sz, st_name);
            if (sname == "ext_def_g") {
                require(rtype == 42U,
                        "default-visibility defined symbol must use R_X86_64_REX_GOTPCRELX");
                saw_ext_got = true;
            } else if (sname == "loc_def_g") {
                require(rtype == 2U, "local defined symbol must use R_X86_64_PC32");
                saw_loc_pc32 = true;
            }
        }
        require(saw_ext_got && saw_loc_pc32,
                "PIC vis ELF64 verified ext_def_g=GOTPCRELX and loc_def_g=PC32");
    }

    // Validate multi-PHI swap-cycle staging and Win64 .xdata 12-byte UNWIND_INFO (RBP/RDI/RSI).
    require(a.phi_swap_staged && b.phi_swap_staged, "PHI swap cycle staged temp slot");
    require(a.phi_swap_coff == b.phi_swap_coff && a.phi_swap_elf == b.phi_swap_elf,
            "PHI swap cycle COFF/ELF64 deterministic");
    require(a.phi_swap_coff.size() >= 20 && a.phi_swap_elf.size() >= 64,
            "PHI swap cycle objects non-empty");
    const uint16_t phi_coff_secs = rd16(a.phi_swap_coff, 2);
    bool saw_xdata_12 = false;
    for (uint16_t s = 0; s < phi_coff_secs; ++s) {
        const size_t sh = 20U + static_cast<size_t>(s) * 40U;
        if (std::string_view(a.phi_swap_coff.data() + sh, 6) == ".xdata") {
            const uint32_t sz = rd32(a.phi_swap_coff, sh + 16);
            const uint32_t ptr = rd32(a.phi_swap_coff, sh + 20);
            require(sz == 12 && ptr + 12 <= a.phi_swap_coff.size(),
                    "Win64 .xdata 12-byte UNWIND_INFO");
            require(static_cast<uint8_t>(a.phi_swap_coff[ptr + 0]) == 0x01U &&
                        static_cast<uint8_t>(a.phi_swap_coff[ptr + 1]) == 0x06U &&
                        static_cast<uint8_t>(a.phi_swap_coff[ptr + 2]) == 0x04U &&
                        static_cast<uint8_t>(a.phi_swap_coff[ptr + 3]) == 0x05U,
                    "Win64 UNWIND_INFO header (prolog=6, codes=4, frame=RBP)");
            saw_xdata_12 = true;
        }
    }
    require(saw_xdata_12, "Win64 .xdata UNWIND_INFO present in COFF function object");

    // Validate Phase 6A native --debug=lines emission (CodeView .debug$S/.debug$T + DWARF v4).
    require(a.debug_lines_coff == b.debug_lines_coff && a.debug_lines_coff.size() >= 20,
            "COFF --debug=lines object must be deterministic");
    require(a.debug_lines_elf == b.debug_lines_elf && a.debug_lines_elf.size() >= 64,
            "ELF64 --debug=lines object must be deterministic");
    {
        const auto& coff = a.debug_lines_coff;
        const uint16_t nsec = rd16(coff, 2);
        bool saw_debug_t = false, saw_debug_s = false;
        for (uint16_t s = 0; s < nsec; ++s) {
            const size_t sh = 20U + static_cast<size_t>(s) * 40U;
            const std::string_view nm(coff.data() + sh, 8);
            const uint32_t raw_sz = rd32(coff, sh + 16);
            const uint32_t raw_ptr = rd32(coff, sh + 20);
            const uint32_t flags = rd32(coff, sh + 36);
            if (nm == ".debug$T") {
                require(raw_sz >= 8 && raw_ptr + raw_sz <= coff.size(), "COFF .debug$T valid");
                require(rd32(coff, raw_ptr) == 4U, "COFF .debug$T CV_SIGNATURE_C13 = 4");
                require((flags & 0x02000000U) != 0, "COFF .debug$T is DISCARDABLE");
                saw_debug_t = true;
            } else if (nm == ".debug$S") {
                require(raw_sz >= 16 && raw_ptr + raw_sz <= coff.size(), "COFF .debug$S valid");
                require(rd32(coff, raw_ptr) == 4U, "COFF .debug$S CV_SIGNATURE_C13 = 4");
                require((flags & 0x02000000U) != 0, "COFF .debug$S is DISCARDABLE");
                // Walk CodeView subsections: must contain Symbols (0xF1), Lines (0xF2),
                // StringTable (0xF3), and FileChecksums (0xF4).
                bool has_f1 = false, has_f2 = false, has_f3 = false, has_f4 = false;
                uint32_t pos = 4;
                while (pos + 8 <= raw_sz) {
                    const uint32_t stype = rd32(coff, raw_ptr + pos);
                    const uint32_t slen = rd32(coff, raw_ptr + pos + 4);
                    pos += 8;
                    require(pos + slen <= raw_sz, "COFF .debug$S subsection in bounds");
                    if (stype == 0xF1U) {
                        has_f1 = true;
                    } else if (stype == 0xF2U) {
                        has_f2 = true;
                    } else if (stype == 0xF3U) {
                        has_f3 = true;
                    } else if (stype == 0xF4U) {
                        has_f4 = true;
                    }
                    pos = (pos + slen + 3U) & ~3U;
                }
                require(has_f1 && has_f2 && has_f3 && has_f4,
                        "COFF .debug$S has Symbols, Lines, StringTable, FileChecksums");
                saw_debug_s = true;
            }
        }
        require(saw_debug_t && saw_debug_s, "COFF --debug=lines has .debug$T and .debug$S");
    }
    {
        const auto& elf = a.debug_lines_elf;
        const uint64_t d_shoff = rd64(elf, 40);
        const uint16_t d_shnum = rd16(elf, 60);
        const uint16_t d_shstrndx = rd16(elf, 62);
        const size_t d_shstr_hdr =
            static_cast<size_t>(d_shoff) + static_cast<size_t>(d_shstrndx) * 64U;
        const uint64_t d_shstr_off = rd64(elf, d_shstr_hdr + 24);
        const uint64_t d_shstr_sz = rd64(elf, d_shstr_hdr + 32);
        auto d_sec_name = [&](uint32_t idx) -> std::string {
            if (idx >= d_shstr_sz) {
                return {};
            }
            std::string out;
            for (size_t k = static_cast<size_t>(d_shstr_off + idx);
                 k < static_cast<size_t>(d_shstr_off + d_shstr_sz) && elf[k] != '\0'; ++k) {
                out.push_back(elf[k]);
            }
            return out;
        };
        bool saw_line = false, saw_rela_line = false, saw_info = false, saw_abbrev = false,
             saw_ranges = false;
        for (uint16_t i = 0; i < d_shnum; ++i) {
            const size_t o = static_cast<size_t>(d_shoff) + static_cast<size_t>(i) * 64U;
            const std::string nm = d_sec_name(rd32(elf, o));
            const uint32_t shtype = rd32(elf, o + 4);
            const uint64_t shflags = rd64(elf, o + 8);
            const uint64_t foff = rd64(elf, o + 24);
            const uint64_t fsz = rd64(elf, o + 32);
            if (nm == ".debug_line") {
                require(shtype == 1U && shflags == 0 && fsz >= 10, "ELF64 .debug_line valid");
                require(rd16(elf, static_cast<size_t>(foff + 4)) == 4U,
                        "ELF64 .debug_line DWARF version 4");
                saw_line = true;
            } else if (nm == ".rela.debug_line") {
                require(shtype == 4U && fsz >= 24, "ELF64 .rela.debug_line has reloc");
                saw_rela_line = true;
            } else if (nm == ".debug_info") {
                require(shtype == 1U && shflags == 0 && fsz >= 11, "ELF64 .debug_info valid");
                require(rd16(elf, static_cast<size_t>(foff + 4)) == 4U,
                        "ELF64 .debug_info DWARF version 4");
                saw_info = true;
            } else if (nm == ".debug_abbrev") {
                require(shtype == 1U && shflags == 0 && fsz > 0, "ELF64 .debug_abbrev valid");
                saw_abbrev = true;
            } else if (nm == ".debug_ranges") {
                require(shtype == 1U && shflags == 0 && fsz >= 32, "ELF64 .debug_ranges valid");
                saw_ranges = true;
            }
        }
        require(
            saw_line && saw_rela_line && saw_info && saw_abbrev && saw_ranges,
            "ELF64 --debug=lines has DWARF v4 .debug_line/.debug_info/.debug_abbrev/.debug_ranges");
    }

    std::printf("ok fast_x64 objects (coff=%zu bytes, elf64=%zu bytes, phi_swap_coff=%zu, "
                "dbg_coff=%zu, dbg_elf=%zu)\n",
                a.coff_bytes.size(), a.elf_bytes.size(), a.phi_swap_coff.size(),
                a.debug_lines_coff.size(), a.debug_lines_elf.size());
    return 0;
}

int std_snapshot_tests(const fs::path& scratch) {
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    const Digest secret = hash_bytes("std-snapshot-unit-test-secret");
    const fs::path fake_std = scratch / "std_root";
    fs::create_directories(fake_std / "std");
    const fs::path unit_file = fake_std / "std" / "sample.cx";
    const std::string src_text =
        "module std::sample;\npub fn add(a: i32, b: i32): i32 { return a + b; }\n";
    write_bytes(unit_file, src_text);
    const fs::path canon_std = fs::canonical(fake_std);
    const fs::path canon_file = fs::canonical(unit_file);

    // Build a real checked Program containing a user root unit (index 0) and a shipped_std unit
    // (`std.sample`, index 1).
    const fs::path main_file = scratch / "main.cx";
    const std::string main_text = "module main;\nfn main(): i32 { return 0; }\n";
    write_bytes(main_file, main_text);
    const fs::path canon_main = fs::canonical(main_file);

    Program prog;
    {
        auto root_u = std::make_unique<Unit>();
        root_u->storage = std::make_unique<Source>(Source{canon_main.string(), main_text, {}});
        root_u->source = root_u->storage.get();
        auto root_toks = lex(*root_u->source);
        root_u->module = parse(*root_u->source, root_toks);
        root_u->module.name = "main";
        root_u->shipped_std = false;
        prog.units.push_back(std::move(root_u));
    }
    {
        auto std_u = std::make_unique<Unit>();
        std_u->storage = std::make_unique<Source>(Source{canon_file.string(), src_text, {}});
        std_u->source = std_u->storage.get();
        auto tokens = lex(*std_u->source);
        std_u->module = parse(*std_u->source, tokens);
        std_u->module.name = "std.sample";
        std_u->shipped_std = true;
        std_u->read_stat = query_file_stat(canon_file);
        prog.units.push_back(std::move(std_u));
    }
    prog.order.push_back(1);
    prog.order.push_back(0);
    check(prog, false);
    uint64_t borrow_work = 0;
    check_borrows(prog, borrow_work);

    const Digest ctx_digest = std_snapshot_context_digest("test-std-summary-ctx-v1", canon_std);
    const auto bytes_a = serialize_std_snapshot(secret, ctx_digest, prog, canon_std);
    const auto bytes_b = serialize_std_snapshot(secret, ctx_digest, prog, canon_std);
    require(bytes_a.has_value() && bytes_b.has_value(), "std-snapshot: serialize failed");
    require(bytes_a->size() >= std_snapshot_header_bytes, "std-snapshot: serialized too small");
    // 1. Round-trip determinism (note stored_at_ns may differ only across wall-clock tick; compare
    //    decoded index + manifest_digest + decoded source/module + verify identical size).
    require(bytes_a->size() == bytes_b->size(), "std-snapshot: serialized size non-deterministic");
    const auto snap_a = parse_std_snapshot(secret, ctx_digest, *bytes_a);
    const auto snap_b = parse_std_snapshot(secret, ctx_digest, *bytes_b);
    require(snap_a.has_value() && snap_b.has_value(), "std-snapshot: parse valid snapshot failed");
    require(snap_a->units.size() == 1 && snap_b->units.size() == 1,
            "std-snapshot: expected 1 unit");
    require(digest_equal(snap_a->manifest_digest, snap_b->manifest_digest),
            "std-snapshot: manifest_digest non-deterministic");
    require(snap_a->find_rel_path("std/sample.cx") == std::optional<size_t>{0},
            "std-snapshot: find_rel_path mismatch");
    require(snap_a->find_module("std.sample") == std::optional<size_t>{0},
            "std-snapshot: find_module mismatch");
    {
        Source out_src;
        Module out_mod;
        std::vector<Span> out_inactive;
        StdSnapshotUnitFixups out_fixups;
        require(snap_a->decode_unit(0, canon_file, out_src, out_mod, out_inactive, out_fixups),
                "std-snapshot: decode_unit failed");
        require(out_src.text == src_text, "std-snapshot: decoded source text mismatch");
        require(out_mod.name == "std.sample" && out_mod.functions.size() == 1 &&
                    out_mod.functions[0].name == "add",
                "std-snapshot: decoded module AST mismatch");
    }

    // 2. Wrong context digest & wrong secret rejected.
    const Digest wrong_ctx = hash_bytes("wrong-context");
    require(!parse_std_snapshot(secret, wrong_ctx, *bytes_a).has_value(),
            "std-snapshot: wrong context digest accepted");
    const Digest wrong_secret = hash_bytes("wrong-secret");
    require(!parse_std_snapshot(wrong_secret, ctx_digest, *bytes_a).has_value(),
            "std-snapshot: wrong secret accepted");

    // 3. Every single-byte flip across the entire 48-byte header (magic, version, flags, MAC).
    for (size_t i = 0; i < std_snapshot_header_bytes; ++i) {
        std::string flipped = *bytes_a;
        flipped[i] = static_cast<char>(static_cast<unsigned char>(flipped[i]) ^ 0x01u);
        require(!parse_std_snapshot(secret, ctx_digest, std::move(flipped)).has_value(),
                "std-snapshot: header single-byte flip accepted at offset " + std::to_string(i));
    }
    // Payload byte flip also rejected by MAC.
    {
        std::string flipped = *bytes_a;
        flipped.back() = static_cast<char>(static_cast<unsigned char>(flipped.back()) ^ 0x80u);
        require(!parse_std_snapshot(secret, ctx_digest, std::move(flipped)).has_value(),
                "std-snapshot: payload byte flip accepted");
    }

    // 4. Truncation at every header boundary (0..48) and mid-payload lengths.
    for (size_t len = 0; len <= std_snapshot_header_bytes; ++len) {
        require(!parse_std_snapshot(secret, ctx_digest, bytes_a->substr(0, len)).has_value(),
                "std-snapshot: truncated header accepted at len " + std::to_string(len));
    }
    for (size_t len : {std_snapshot_header_bytes + 1, bytes_a->size() / 2, bytes_a->size() - 1}) {
        require(!parse_std_snapshot(secret, ctx_digest, bytes_a->substr(0, len)).has_value(),
                "std-snapshot: truncated payload accepted at len " + std::to_string(len));
    }

    // Helper to sign a forged payload with the real secret MAC (tests parser bounds BEFORE
    // reserve).
    auto sign_forged = [&](const std::string& payload) -> std::string {
        std::string out(std_snapshot_header_bytes, '\0');
        std::memcpy(out.data(), std_snapshot_magic, sizeof(std_snapshot_magic));
        auto put_u32 = [&](size_t off, uint32_t v) {
            out[off + 0] = static_cast<char>(v & 0xFFu);
            out[off + 1] = static_cast<char>((v >> 8u) & 0xFFu);
            out[off + 2] = static_cast<char>((v >> 16u) & 0xFFu);
            out[off + 3] = static_cast<char>((v >> 24u) & 0xFFu);
        };
        put_u32(8, std_snapshot_version);
        put_u32(12, 0);
        out.append(payload);
        Hasher h(secret);
        h.update("crux-std-cxmod-mac-1\n")
            .update(std::string_view(out.data(), 16))
            .update(std::string_view(out.data() + std_snapshot_header_bytes, payload.size()));
        const Digest mac = h.digest();
        std::memcpy(out.data() + 16, mac.data(), hash_size);
        return out;
    };
    auto append_u32 = [](std::string& dst, uint32_t v) {
        dst.push_back(static_cast<char>(v & 0xFFu));
        dst.push_back(static_cast<char>((v >> 8u) & 0xFFu));
        dst.push_back(static_cast<char>((v >> 16u) & 0xFFu));
        dst.push_back(static_cast<char>((v >> 24u) & 0xFFu));
    };
    auto append_varu = [](std::string& dst, uint64_t v) {
        do {
            uint8_t byte = static_cast<uint8_t>(v & 0x7Fu);
            v >>= 7u;
            if (v != 0) {
                byte = static_cast<uint8_t>(byte | 0x80u);
            }
            dst.push_back(static_cast<char>(byte));
        } while (v != 0);
    };

    // 5. Forged oversized vector/unit counts BEFORE .reserve(...) (even with valid MAC!).
    //    Counts & raw_str lengths use LEB128 `varu` matching `BinWriter::varu`.
    {
        std::string payload;
        payload.append(reinterpret_cast<const char*>(ctx_digest.data()), hash_size);
        payload.append(hash_size, '\0');                                       // manifest_digest
        append_u32(payload, static_cast<uint32_t>(std_snapshot_header_bytes)); // prog_offset
        append_u32(payload, 0);                                                // prog_size
        append_varu(payload, 0xFFFFFFFFu); // forged huge unit_count (> std_snapshot_max_units)
        require(!parse_std_snapshot(secret, ctx_digest, sign_forged(payload)).has_value(),
                "std-snapshot: forged 0xFFFFFFFF unit_count accepted");
    }
    {
        std::string payload;
        payload.append(reinterpret_cast<const char*>(ctx_digest.data()), hash_size);
        payload.append(hash_size, '\0');
        append_u32(payload, static_cast<uint32_t>(std_snapshot_header_bytes));
        append_u32(payload, 0);
        append_varu(payload, std_snapshot_max_units + 10); // > max_units
        require(!parse_std_snapshot(secret, ctx_digest, sign_forged(payload)).has_value(),
                "std-snapshot: unit_count > max_units accepted");
    }
    {
        // unit_count <= max_units (500) but exceeds remaining() / 32 on a tiny payload.
        std::string payload;
        payload.append(reinterpret_cast<const char*>(ctx_digest.data()), hash_size);
        payload.append(hash_size, '\0');
        append_u32(payload, static_cast<uint32_t>(std_snapshot_header_bytes));
        append_u32(payload, 0);
        append_varu(payload, 500);
        payload.append(64, '\0');
        require(!parse_std_snapshot(secret, ctx_digest, sign_forged(payload)).has_value(),
                "std-snapshot: unit_count > remaining()/32 accepted");
    }
    {
        // Forged 1 unit whose dep_modules count is 0x7FFFFFFF (valid MAC, tiny payload).
        std::string payload;
        payload.append(reinterpret_cast<const char*>(ctx_digest.data()), hash_size);
        payload.append(hash_size, '\0');
        append_u32(payload, static_cast<uint32_t>(std_snapshot_header_bytes));
        append_u32(payload, 0);
        append_varu(payload, 1); // unit_count = 1
        auto append_raw_str = [&](std::string_view s) {
            append_varu(payload, s.size());
            payload.append(s);
        };
        append_raw_str("std.sample");
        append_raw_str("std/sample.cx");
        append_raw_str("");
        payload.append(hash_size, '\0');     // source_blake3
        payload.append(size_t{7} * 8, '\0'); // 6 stat fields + stored_at_ns
        append_varu(payload, 0x7FFFFFFFu);   // forged huge dep_count
        require(!parse_std_snapshot(secret, ctx_digest, sign_forged(payload)).has_value(),
                "std-snapshot: forged huge dep_count accepted");
    }

    // 6. Oversized > 64 MiB cap (both parser max_bytes and StdlibCache::load_snapshot on >64 MiB).
    require(!parse_std_snapshot(secret, ctx_digest, *bytes_a, bytes_a->size() - 1).has_value(),
            "std-snapshot: payload > max_bytes accepted");
    const fs::path cache_root = scratch / "std-cache";
    const StdlibCache cache(cache_root, secret);
    require(cache.enabled(), "std-snapshot: StdlibCache expected enabled");
    const Digest ctx_key_over = StdlibCache::summary_context_key(secret, "oversize-ctx");
    {
        const fs::path over_path = cache.snapshot_path(ctx_key_over);
        fs::create_directories(over_path.parent_path());
        std::ofstream out(over_path, std::ios::binary | std::ios::trunc);
        require(static_cast<bool>(out), "std-snapshot: failed to create >64 MiB test file");
        const std::string chunk(size_t{1} << 20, '\0');
        for (size_t mb = 0; mb < 64; ++mb) {
            out.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        }
        out.put('X'); // 64 MiB + 1 byte
        out.close();
        require(!cache.load_snapshot(ctx_key_over, ctx_digest).has_value(),
                "std-snapshot: >64 MiB file accepted by StdlibCache::load_snapshot");
        fs::remove(over_path);
    }

    // 7. StdlibCache::publish_snapshot + load_snapshot round-trip + LRU GC eviction of snapshot/.
    const Digest ctx_key_old = StdlibCache::summary_context_key(secret, "ctx-old");
    const Digest ctx_key_new = StdlibCache::summary_context_key(secret, "ctx-new");
    cache.publish_snapshot(ctx_key_old, ctx_digest, prog, canon_std);
    cache.publish_snapshot(ctx_key_new, ctx_digest, prog, canon_std);
    const fs::path path_old = cache.snapshot_path(ctx_key_old);
    const fs::path path_new = cache.snapshot_path(ctx_key_new);
    require(fs::exists(path_old) && fs::exists(path_new),
            "std-snapshot: publish_snapshot did not write .cxmod files");
    require(cache.load_snapshot(ctx_key_old, ctx_digest).has_value(),
            "std-snapshot: load_snapshot failed on published file");
    const uint64_t one_size = fs::file_size(path_new);
    // Backdate path_old by 2 hours so LRU GC evicts it when budget fits only 1 file.
    fs::last_write_time(path_old, fs::last_write_time(path_new) - std::chrono::hours(2));
    cache.trim_to_budget(one_size + 64);
    require(!fs::exists(path_old) && fs::exists(path_new),
            "std-snapshot: LRU GC did not evict older .cxmod while retaining newer");

    // 8 (M1). Atomic all-or-nothing hydration cancellation on partial/unhydrated dependency:
    // if unit 1 is decoded from snapshot but imports unhydrated unit 2, hydration MUST cancel
    // EVERY unit (returning 0) and leave `alias_result_positions` / `type_name_bytes_full` at 0.
    {
        Program partial_prog;
        partial_prog.snapshot_hydration = std::make_shared<StdSnapshotHydration>();
        // unit 0: root
        auto u0 = std::make_unique<Unit>();
        u0->storage = std::make_unique<Source>(Source{canon_main.string(), main_text, {}});
        u0->source = u0->storage.get();
        u0->module.name = "main";
        u0->shipped_std = false;
        // unit 1: decoded from snapshot, imports unit 2
        auto u1 = std::make_unique<Unit>();
        u1->storage = std::make_unique<Source>();
        u1->source = u1->storage.get();
        std::vector<Span> inactive;
        StdSnapshotUnitFixups fx1;
        require(snap_a->decode_unit(0, canon_file, *u1->source, u1->module, inactive, fx1),
                "std-snapshot: decode_unit for M1 partial test failed");
        u1->shipped_std = true;
        u1->snapshot_hydrated = true;
        u1->imports["dep"] = 2;
        // unit 2: unhydrated stdlib dependency (e.g. missing from snapshot or stale on disk)
        auto u2 = std::make_unique<Unit>();
        u2->storage = std::make_unique<Source>(Source{"std/dep.cx", "module std::dep;\n", {}});
        u2->source = u2->storage.get();
        u2->module.name = "std.dep";
        u2->shipped_std = true;
        u2->snapshot_hydrated = false;

        partial_prog.units.push_back(std::move(u0));
        partial_prog.units.push_back(std::move(u1));
        partial_prog.units.push_back(std::move(u2));
        partial_prog.order = {2, 1, 0};
        partial_prog.snapshot_hydration->unit_fixups.resize(3);
        partial_prog.snapshot_hydration->unit_fixups[1] = std::move(fx1);

        const size_t hydrated = hydrate_std_snapshot_program(partial_prog, *snap_a);
        require(hydrated == 0,
                "std-snapshot: partial/unhydrated dep MUST cancel all hydration atomically");
        require(!partial_prog.units[0]->snapshot_hydrated &&
                    !partial_prog.units[1]->snapshot_hydrated &&
                    !partial_prog.units[2]->snapshot_hydrated,
                "std-snapshot: atomic abort must clear snapshot_hydrated on every unit");
        require(partial_prog.alias_result_positions == 0 && partial_prog.type_name_bytes_full == 0,
                "std-snapshot: atomic abort must not mutate budget counters");
    }

    std::printf("ok std-snapshot (size=%zu bytes, header_flips=48, "
                "truncations+forged_counts+64MiB+lru_gc+atomic_abort)\n",
                bytes_a->size());
    return 0;
}

// G5.0: std units with `async fn`s (std::task, std::net::async_tcp) round-trip through
// std.cxmod: the transformed bodies, the operation types (frame slots) and the polls. Every new
// field is bounded at the reader: corrupt frames, oversized state counts and truncated unit
// blobs are rejected (hydration falls back), never crash; an older format version is refused.
int std_snapshot_async_tests(const fs::path& scratch) {
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    const Digest secret = hash_bytes("std-snapshot-async-unit-test-secret");
    std::error_code ec;
    const fs::path std_root = fs::weakly_canonical(fs::path(CRUX_STDLIB_DIR), ec);
    require(!ec && fs::is_directory(std_root), "std-snapshot-async: no stdlib directory");
    const fs::path main_file = scratch / "main.cx";
    const std::string main_text = "module main;\nimport std::task;\nimport std::net::async_tcp;\n"
                                  "fn literal_lengths(): usize { return \"a\".byte_len() + "
                                  "c\"ab\".len() + w\"abc\".len(); }\n"
                                  "async fn twice(x: i32): i32 { return x * 2; }\n"
                                  "fn main(): i32 { return task::block_on(twice(21)); }\n";
    write_bytes(main_file, main_text);
    const fs::path canon_main = fs::canonical(main_file);
    // A fresh load of `main.cx`, hydrating std from `snap` when given (the driver's flow).
    // The Program keeps a pointer to the target: it must outlive every load.
    const auto target = host_target();
    std::vector<std::unique_ptr<Source>> entries;
    auto load = [&](const StdSnapshot* snap) {
        entries.push_back(std::make_unique<Source>(Source{canon_main.string(), main_text, {}}));
        Source& entry = *entries.back();
        auto tokens = lex(entry);
        auto module = parse(entry, tokens);
        return load_program(entry, std::move(module), scratch, nullptr, BuildConfig{&target},
                            nullptr, snap);
    };
    auto check_all = [&](Program& p) {
        check(p, true);
        // A hydrated role must point into this Program, just like a fresh declaration.
        require(p.lang_enum(LangItem::Poll) ==
                        p.enumerations->at(lang_item_spec(LangItem::Poll).path) &&
                    p.lang_struct(LangItem::Context) ==
                        p.structures->at(lang_item_spec(LangItem::Context).path),
                "std-snapshot-async: task roles lost their declaration identity");
        bool saw_builtin = false;
        for (const auto& unit : p.units) {
            for (const auto& f : unit->module.functions) {
                if (f.builtin) {
                    saw_builtin = true;
                    require(p.builtin_family(f) != BuiltinFamily::None,
                            "std-snapshot-async: unbound builtin " + f.name);
                    Function twin;
                    twin.name = f.name;
                    twin.builtin = true;
                    twin.builtin_slot = f.builtin_slot;
                    require(p.builtin_family(twin) == BuiltinFamily::None,
                            "std-snapshot-async: copied slot granted builtin identity");
                }
            }
        }
        require(saw_builtin, "std-snapshot-async: expected shipped builtin declarations");
        for (const auto id : {LangItem::StringView, LangItem::CStr, LangItem::WStr}) {
            const auto& spec = lang_item_spec(id);
            Type bare{spec.path};
            require(!bare.string_view() && !bare.c_string(),
                    "literal roles: unresolved path conferred a role");
            bare.traits = std::make_shared<TypeTraits>();
            require(!bare.string_view() && !bare.c_string(),
                    "literal roles: unrelated traits conferred a role");
            const auto* declaration = p.lang_struct(id);
            require(declaration && declaration->type.literal_role() == spec.literal &&
                        declaration->type.string_view() == (id == LangItem::StringView) &&
                        declaration->type.c_string() == (id != LangItem::StringView),
                    "literal roles: declaration lost its role");
        }
        uint64_t work = 0;
        check_borrows(p, work);
        async_transform(p);
        for (const auto& u : p.units) {
            require(u->source->diagnostics.empty(),
                    "std-snapshot-async: diagnostics in " + u->module.name + ": " +
                        (u->source->diagnostics.empty() ? std::string()
                                                        : u->source->diagnostics[0].message));
        }
    };
    Program prog = load(nullptr);
    check_all(prog);
    const Digest ctx = std_snapshot_context_digest("test-std-async-ctx-v1", std_root);
    const auto bytes = serialize_std_snapshot(secret, ctx, prog, std_root);
    // Before G5.0 any std unit with an async fn refused the whole snapshot.
    require(bytes.has_value(), "std-snapshot-async: std with async fns refused std.cxmod");
    const auto snap = parse_std_snapshot(secret, ctx, *bytes);
    require(snap.has_value(), "std-snapshot-async: parse failed");
    const auto tcp_idx = snap->find_module("std.net.async_tcp");
    require(tcp_idx.has_value(), "std-snapshot-async: std.net.async_tcp not in std.cxmod");
    const auto& tcp_entry = snap->units[*tcp_idx];
    const fs::path tcp_path = std_root / fs::path(tcp_entry.rel_path);
    {
        Source src;
        Module mod;
        std::vector<Span> inactive;
        StdSnapshotUnitFixups fx;
        require(snap->decode_unit(*tcp_idx, tcp_path, src, mod, inactive, fx),
                "std-snapshot-async: decode async_tcp failed");
        require(!fx.async_fns.empty(), "std-snapshot-async: no async fn carried");
        for (const auto& a : fx.async_fns) {
            require(a.fn && a.fn->async_function && a.poll && a.poll->parameters.size() == 2 &&
                        !a.op.env_name.empty(),
                    "std-snapshot-async: async fn decoded without its op / poll");
        }
    }

    // 1. Warm load: hydrates, links every std async fn to its op + poll, and checks clean.
    {
        Program warm = load(&*snap);
        const size_t hydrated = hydrate_std_snapshot_program(warm, *snap);
        require(hydrated > 0, "std-snapshot-async: warm load did not hydrate");
        size_t linked = 0;
        for (const auto& u : warm.units) {
            if (!u->snapshot_hydrated) {
                continue;
            }
            for (const auto& f : u->module.functions) {
                if (!f.async_function) {
                    continue;
                }
                require(f.async_op && f.async_poll && f.async_poll->async_body == &f &&
                            f.async_op->async_fn == &f,
                        "std-snapshot-async: hydrated async fn not linked: " + f.name);
                require(!f.generics.empty() || !f.async_op->async_slots.empty(),
                        "std-snapshot-async: hydrated frame has no slots: " + f.name);
                ++linked;
            }
        }
        require(linked > 0, "std-snapshot-async: no hydrated async fn");
        // The checker's signature-phase fixpoint re-settles every instance present when it
        // runs. Cold, operation instances are made later (in bodies); warm, std.cxmod brings
        // them in first, so the fixpoint must keep their noncopyable + cleanup overrides.
        size_t early_ops = 0;
        for (const auto& s : warm.structure_instances) {
            early_ops += s->instance_of && s->instance_of->async_fn ? 1 : 0;
        }
        require(early_ops > 0, "std-snapshot-async: no operation instance before the fixpoint");
        check_all(warm);
        // Every struct / enum present in both builds settles to the same traits.
        const auto traits_of = [](const Program& p) {
            std::map<std::string, std::string> out;
            const auto add = [&](const std::string& name, const Type& type, bool ref) {
                const TypeTraits* t = type.traits.get();
                if (!t) {
                    return;
                }
                std::string bits;
                for (const bool b : {t->copyable, t->cleanup, t->destructor, t->enumeration,
                                     t->results, t->parametric, t->never_drops, t->interior_root,
                                     t->interior, t->borrows, t->mutable_borrows, t->loan_drop,
                                     t->linear_root, t->linear, t->released_linear, ref}) {
                    bits += b ? '1' : '0';
                }
                out[name] = bits;
            };
            const auto add_struct = [&](const Structure& s) {
                add(s.type.name.str(), s.type, s.ref_struct);
            };
            const auto add_enum = [&](const Enumeration& e) {
                add(e.type.name.str(), e.type, e.ref_enum);
            };
            for (const auto& [_, s] : *p.structures) {
                add_struct(*s);
            }
            for (const auto& [_, e] : *p.enumerations) {
                add_enum(*e);
            }
            for (const auto* v :
                 {&p.structure_instances, &p.closure_environments, &p.tuple_structures}) {
                for (const auto& s : *v) {
                    add_struct(*s);
                }
            }
            for (const auto& e : p.enumeration_instances) {
                add_enum(*e);
            }
            return out;
        };
        const auto cold_traits = traits_of(prog);
        const auto warm_traits = traits_of(warm);
        size_t compared = 0;
        for (const auto& [name, bits] : warm_traits) {
            const auto it = cold_traits.find(name);
            if (it == cold_traits.end()) {
                continue;
            }
            if (it->second != bits) {
                std::string message = "std-snapshot-async: traits of ";
                message += name;
                message += " differ cold ";
                message += it->second;
                message += " / warm ";
                message += bits;
                require(false, message);
            }
            ++compared;
        }
        require(compared > 100, "std-snapshot-async: too few types compared cold / warm");
    }

    // 2. Corrupt frames (valid MAC: the writer emits what the in-memory op holds): the reader's
    //    bounds reject each, so hydration falls back (0 units) instead of lowering garbage.
    Structure* op = nullptr;
    Function* op_fn = nullptr;    // op's async fn
    Function* other_fn = nullptr; // another async fn of the unit
    Function* plain_fn = nullptr; // a non-async fn of the unit
    Module* tcp_module = nullptr;
    for (const auto& u : prog.units) {
        if (u->module.name != "std.net.async_tcp") {
            continue;
        }
        tcp_module = &u->module;
        for (auto& f : u->module.functions) {
            if (!op && f.async_function && f.generics.empty() && f.async_op &&
                !f.async_op->async_slots.empty()) {
                op = f.async_op;
                op_fn = &f;
            } else if (!other_fn && f.async_function) {
                other_fn = &f;
            } else if (!plain_fn && !f.async_function && !f.generator && !f.async_body) {
                plain_fn = &f;
            }
        }
    }
    require(op && op_fn && other_fn && plain_fn && tcp_module && !tcp_module->structures.empty(),
            "std-snapshot-async: no concrete std async op / sibling fns");
    // `unit_decodes`: false when the corruption sits in the unit blob itself (decode_unit
    // refuses it); program-table corruption only shows at hydrate.
    auto expect_rejected = [&](const char* what, bool unit_decodes = true) {
        // The writer emits the frame as held, so the bound under test is the reader's.
        const auto bad = serialize_std_snapshot(secret, ctx, prog, std_root);
        require(bad.has_value(), std::string("std-snapshot-async: writer refused: ") + what);
        const auto bad_snap = parse_std_snapshot(secret, ctx, *bad);
        require(bad_snap.has_value(), std::string("std-snapshot-async: parse failed: ") + what);
        {
            Source src;
            Module mod;
            std::vector<Span> inactive;
            StdSnapshotUnitFixups fx;
            const auto idx = bad_snap->find_module("std.net.async_tcp");
            require(idx && bad_snap->decode_unit(*idx, tcp_path, src, mod, inactive, fx) ==
                               unit_decodes,
                    std::string("std-snapshot-async: unit decode unexpected: ") + what);
        }
        Program p = load(&*bad_snap);
        require(hydrate_std_snapshot_program(p, *bad_snap) == 0,
                std::string("std-snapshot-async: corrupt frame hydrated: ") + what);
    };
    {
        const auto saved = op->async_slots[0];
        op->async_slots[0].value = op->fields.size(); // one past the last field
        expect_rejected("slot value out of range");
        op->async_slots[0] = saved;
        op->async_slots[0].flag = op->fields.size() + 7;
        expect_rejected("slot flag out of range");
        op->async_slots[0] = saved;
        const size_t saved_states = op->async_states;
        op->async_states = (size_t{1} << 20) + 1; // > the reader's per-count cap
        expect_rejected("oversized async_states");
        op->async_states = saved_states;
        // Many more slots than fields: each must still name a field.
        op->async_slots.resize(op->async_slots.size() + 4096, saved);
        op->async_slots.back().value = op->fields.size() + 4096;
        expect_rejected("oversized slot list");
        op->async_slots.resize(op->async_slots.size() - 4096);
        // N6 frame shape: a laid-out frame starts with its `$state`; a drop flag is a bool.
        const std::string saved_state = op->fields[0].name;
        op->fields[0].name = "$not_state";
        expect_rejected("frame without $state first");
        op->fields[0].name = saved_state;
        op->async_slots[0].flag = 0;
        expect_rejected("$state as a drop flag");
        size_t not_bool = 1;
        while (not_bool < op->fields.size() && op->fields[not_bool].type.form == Type::Named &&
               op->fields[not_bool].type.name == "bool") {
            ++not_bool;
        }
        require(not_bool < op->fields.size(), "std-snapshot-async: frame has only bool fields");
        op->async_slots[0].flag = not_bool;
        expect_rejected("drop flag not a bool");
        op->async_slots[0] = saved;
    }
    // Linkage refusals (review S4): every pairing the hydrate links must agree both ways.
    {
        const Function* saved_fn = op->async_fn;
        op->async_fn = other_fn; // op_fn's operation type claims another async fn
        expect_rejected("op names another async fn");
        op->async_fn = op_fn->async_poll; // a poll ref (kind 3), not a module fn (kind 1)
        expect_rejected("op names a poll");
        op->async_fn = saved_fn;
        Structure& unit_struct = tcp_module->structures[0];
        unit_struct.async_fn = op_fn; // only program-table entries are operation types
        expect_rejected("unit structure names an async fn", false);
        unit_struct.async_fn = nullptr;
    }
    // Flag bits the writer never emits (poll marked async; `gen` without `async`): build the
    // blob with `panic_hook` (bit 39) set on the target, find its flags varint by diffing with
    // the clean blob, then move the bit to 40 / 41 in place (same varint length).
    const auto expect_flag_rejected = [&](Function& target, uint8_t bit_mask, const char* what) {
        const bool saved_hook = target.panic_hook;
        target.panic_hook = true;
        const auto marked = serialize_std_snapshot(secret, ctx, prog, std_root);
        target.panic_hook = saved_hook;
        require(marked.has_value(), std::string("std-snapshot-async: writer refused: ") + what);
        auto msnap = parse_std_snapshot(secret, ctx, *marked);
        require(msnap.has_value(), std::string("std-snapshot-async: parse failed: ") + what);
        const auto midx = msnap->find_module("std.net.async_tcp");
        require(midx.has_value(), std::string("std-snapshot-async: no unit: ") + what);
        const auto& mu = msnap->units[*midx];
        const std::string_view clean(snap->raw_bytes.data() + tcp_entry.blob_offset,
                                     tcp_entry.blob_size);
        const std::string_view hooked(msnap->raw_bytes.data() + mu.blob_offset, mu.blob_size);
        size_t at = 0;
        while (at < clean.size() && at < hooked.size() && clean[at] == hooked[at]) {
            ++at;
        }
        // The flags varint: 6 bytes once bit 39 is set; byte 5 holds bits 35..41.
        require(at + 5 < hooked.size() && (static_cast<uint8_t>(hooked[at]) & 0x80u) &&
                    (static_cast<uint8_t>(hooked[at + 5]) & 0x90u) == 0x10u,
                std::string("std-snapshot-async: flags varint not found: ") + what);
        const auto decodes = [&](const StdSnapshot& s) {
            Source src;
            Module mod;
            std::vector<Span> inactive;
            StdSnapshotUnitFixups fx;
            return s.decode_unit(*midx, tcp_path, src, mod, inactive, fx);
        };
        require(decodes(*msnap), std::string("std-snapshot-async: marked blob refused: ") + what);
        char& byte = msnap->raw_bytes[mu.blob_offset + at + 5];
        byte = static_cast<char>((static_cast<uint8_t>(byte) & ~0x10u) | bit_mask);
        require(!decodes(*msnap), std::string("std-snapshot-async: decoded ") + what);
    };
    expect_flag_rejected(*op_fn->async_poll, 0x20u, "poll with the async bit");
    expect_flag_rejected(*plain_fn, 0x40u, "gen without the async bit");
    // A second entry for an already-linked fn (or one not async / without a poll) is refused.
    {
        Function fn;
        fn.async_function = true;
        const size_t polls = prog.async_polls.size();
        StdSnapshotUnitFixups::AsyncFnFixup first{&fn, {}, std::make_unique<Function>()};
        StdSnapshotUnitFixups::AsyncFnFixup dup{&fn, {}, std::make_unique<Function>()};
        StdSnapshotUnitFixups::AsyncFnFixup no_poll{&fn, {}, nullptr};
        Function sync_fn;
        StdSnapshotUnitFixups::AsyncFnFixup not_async{&sync_fn, {}, std::make_unique<Function>()};
        require(attach_std_async_poll(prog, first), "std-snapshot-async: first attach refused");
        require(!attach_std_async_poll(prog, dup), "std-snapshot-async: duplicate poll attached");
        require(!attach_std_async_poll(prog, no_poll), "std-snapshot-async: missing poll attached");
        require(!attach_std_async_poll(prog, not_async),
                "std-snapshot-async: poll attached to a sync fn");
        prog.async_polls.resize(polls);
    }
    // The restored program publishes a hydrating snapshot again (the corruptions were undone).
    {
        const auto again = serialize_std_snapshot(secret, ctx, prog, std_root);
        require(again.has_value(), "std-snapshot-async: restored program refused");
        const auto again_snap = parse_std_snapshot(secret, ctx, *again);
        require(again_snap.has_value(), "std-snapshot-async: restored parse failed");
        Program p = load(&*again_snap);
        require(hydrate_std_snapshot_program(p, *again_snap) > 0,
                "std-snapshot-async: restored program does not hydrate");
    }

    // 3. Truncated async unit blob: every cut is rejected by decode_unit (bounded reads).
    {
        StdSnapshot cut = *snap;
        const uint32_t full = tcp_entry.blob_size;
        size_t rejected = 0;
        for (uint32_t len = 0; len < full; len += std::max<uint32_t>(1, full / 257)) {
            cut.units[*tcp_idx].blob_size = len;
            Source src;
            Module mod;
            std::vector<Span> inactive;
            StdSnapshotUnitFixups fx;
            require(!cut.decode_unit(*tcp_idx, tcp_path, src, mod, inactive, fx),
                    "std-snapshot-async: truncated blob accepted at " + std::to_string(len));
            ++rejected;
        }
        for (uint32_t back = 1; back <= 64 && back <= full; ++back) {
            cut.units[*tcp_idx].blob_size = full - back;
            Source src;
            Module mod;
            std::vector<Span> inactive;
            StdSnapshotUnitFixups fx;
            require(!cut.decode_unit(*tcp_idx, tcp_path, src, mod, inactive, fx),
                    "std-snapshot-async: tail-truncated blob accepted at -" + std::to_string(back));
            ++rejected;
        }
        require(rejected > 64, "std-snapshot-async: truncation sweep too small");
    }

    // 4. Reject older formats even with a valid MAC.
    for (const uint32_t v : {3U, 5U, 6U}) {
        require(std_snapshot_version >= 7,
                "std-snapshot-async: version not bumped for literal roles");
        std::string old = *bytes;
        for (size_t i = 0; i < 4; ++i) {
            old[8 + i] = static_cast<char>((v >> (8 * i)) & 0xFFu);
        }
        Hasher h(secret);
        h.update("crux-std-cxmod-mac-1\n")
            .update(std::string_view(old.data(), 16))
            .update(std::string_view(old.data() + std_snapshot_header_bytes,
                                     old.size() - std_snapshot_header_bytes));
        const Digest mac = h.digest();
        std::memcpy(old.data() + 16, mac.data(), hash_size);
        require(!parse_std_snapshot(secret, ctx, std::move(old)).has_value(),
                "std-snapshot-async: version " + std::to_string(v) + " snapshot accepted");
    }

    std::printf("ok std-snapshot-async (size=%zu bytes, traits_parity, corrupt_frames=7, "
                "linkage=3, flag_bits=2, poll_attach=3, truncations, version_mismatch)\n",
                bytes->size());
    return 0;
}
} // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 3,
                "usage: crux-hash-tests "
                "vectors|stream|secret|refused|deep|manifest|workers|pool|jobserver|jobserver-leak|"
                "jobserver-hold|jobserver-dynamic|stat-index|stdlib-cache|std-snapshot|"
                "std-snapshot-async|daemon <path>");
        const std::string mode = argv[1];
        const fs::path path = argv[2];
        if (mode == "vectors") {
            return vectors(path);
        }
        if (mode == "stream") {
            return stream(path);
        }
        if (mode == "secret") {
            return secret(path);
        }
        if (mode == "refused") {
            return refused(path);
        }
        if (mode == "deep") {
            return deep(path);
        }
        if (mode == "manifest") {
            return manifest(path);
        }
        if (mode == "workers") {
            return workers(path);
        }
        if (mode == "pool") {
            return pool(path);
        }
        if (mode == "jobserver-leak") {
            return jobserver_leak(path);
        }
        if (mode == "jobserver") {
            return jobserver(path);
        }
        if (mode == "jobserver-hold") {
            return jobserver_hold(path);
        }
        if (mode == "jobserver-dynamic") {
            return jobserver_dynamic(path);
        }
        if (mode == "stat-index") {
            return stat_index_tests(path);
        }
        if (mode == "stdlib-cache") {
            return stdlib_cache_tests(path);
        }
        if (mode == "std-snapshot") {
            return std_snapshot_tests(path);
        }
        if (mode == "std-snapshot-async") {
            // Checking + lowering real std needs the driver's deep frontend stack.
            return crux::run_on_frontend_stack([&] { return std_snapshot_async_tests(path); });
        }
        if (mode == "daemon") {
            return daemon_tests(path);
        }
        if (mode == "fast-x64") {
            return fast_x64_tests(path);
        }
        require(false, "unknown mode " + mode);
    } catch (const std::exception& error) {
        std::printf("FAIL: %s\n", error.what());
        return 1;
    }
    return 1;
}
