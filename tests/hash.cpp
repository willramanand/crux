// BLAKE3 + cache secret + deep interface hash checks (fast-builds P1c 14a). Driven by
// tests/test_hash.py, one mode per invocation:
//   vectors <test_vectors.json>   every vendored vector: hash, keyed_hash, derive_key (extended
//                                 output via the C API; 32-byte output via Hasher, one-shot and
//                                 streamed in several chunkings)
//   stream <scratch dir>          streaming == one-shot at 1023 / 1024 / 1025 bytes for every split
//                                 point; file_fingerprint == fingerprint
//   secret <scratch dir>          create / reuse / regenerate / refusals / concurrent creation
//   refused <key file>            cache_secret must refuse the (linked) location
//   deep <entry.cx>               one line per unit: `<module> <deep hash> <import>,...`
// Prints "ok ..." and exits 0, or prints the failure and exits 1.
#include "hash.hpp"

#include "crux.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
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
    // Concurrent creators all end up with the key on disk.
    const auto race = scratch / "race" / "cache-key";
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
    for (size_t i = 0; i < results.size(); ++i) {
        require(errors[i].empty(), "race: " + errors[i]);
        require(as_bytes(results[i]) == file_bytes(race),
                "race: every creator returns the key on disk");
    }
    std::cout << "ok secret create/reuse/regenerate/refuse/race\n";
    return 0;
}

int refused(const fs::path& key_file) {
    set_secret_file(key_file);
    require(refuses("symbolic link or junction"), "a linked key location must be refused");
    std::cout << "ok refused\n";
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
    } catch (const Stop&) {
        for (const auto& diagnostic : source.diagnostics) {
            std::cout << diagnostic.code << ": " << diagnostic.message << '\n';
        }
        return 1;
    }
    require(source.diagnostics.empty(), "deep: diagnostics reported");
    return 0;
}
} // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 3, "usage: crux-hash-tests vectors|stream|secret|refused|deep <path>");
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
        require(false, "unknown mode " + mode);
    } catch (const std::exception& error) {
        std::printf("FAIL: %s\n", error.what());
        return 1;
    }
    return 1;
}
