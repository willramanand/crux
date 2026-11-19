// Build cache manifest parser harness (fast-builds P1c 14c). The manifest sits in the cache
// directory, possibly an untrusted checkout: parse_manifest must never crash, throw or read past
// its bounds, whatever the bytes.
//
// Each input is parsed twice: as raw manifest bytes (nearly always refused at the MAC, as a
// planted file would be) and as a body MAC'd under the harness secret (so the grammar after the
// MAC is reached too). Either way, a manifest that is accepted holds at most the entry bound and
// formats back to exactly the bytes it was parsed from (one canonical encoding: no second
// spelling of the same entries can be smuggled past the parser), and a foreign secret never
// accepts it.
//
// With CRUX_LIBFUZZER this is a libFuzzer target (Linux, scripts/build-linux.sh --fuzz). Without
// it a replay main runs every file of the given directories (ctest fuzz-replay-manifest over
// tests/fuzz/manifest/): files named accept-* must parse as raw bytes, refuse-* must not.
// `crux-fuzz-manifest --write-seeds <dir>` regenerates the seed corpus.
//
// P1c 15: every input also goes through parse_input_manifest (the no-op input manifest, same
// directory, same trust) with the same contract: raw and MAC'd under the harness secret, under a
// small byte bound and the real one; accepted means canonical and refused by a foreign secret.
// Seeds named accept-input-* / refuse-input-* are checked against the raw input-manifest parse.

#include "build_cache.hpp"
#include "crux.hpp"
#include "hash.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace {
using crux::Digest;

constexpr Digest make_key(unsigned char seed) noexcept {
    Digest key{};
    for (size_t i = 0; i < key.size(); ++i) {
        key[i] = static_cast<unsigned char>(size_t{seed} * 31 + i);
    }
    return key;
}
constexpr Digest secret = make_key(1);
constexpr Digest foreign = make_key(2);
// Small enough that the corpus can hold an over-bound manifest; the harness also parses with
// the real limit.
constexpr size_t small_bound = 3;

void require(bool condition, const char* what) {
    if (!condition) {
        std::fprintf(stderr, "fuzz_manifest: %s\n", what);
        std::abort();
    }
}

std::string sign(const Digest& key, std::string_view body) {
    crux::Hasher mac(key);
    mac.update("crux-cgu-manifest-mac-1\n").update(body);
    return "crux-cgu-manifest 4\nmac " + mac.hex_digest() + '\n' + std::string(body);
}

// Parses `bytes` under both bounds and checks every accepted manifest. Returns whether the
// small-bound parse accepted it.
bool exercise(std::string_view bytes) {
    bool accepted_small = false;
    for (const size_t bound : {small_bound, crux::manifest_entry_limit}) {
        const auto parsed = crux::parse_manifest(secret, bytes, bound);
        if (!parsed) {
            continue;
        }
        require(parsed->cgus.size() <= bound, "accepted more entries than the bound");
        const auto text = crux::format_manifest(secret, *parsed);
        require(text && *text == bytes, "accepted bytes are not the canonical encoding");
        require(!crux::parse_manifest(foreign, bytes, bound), "a foreign secret accepted it");
        accepted_small = accepted_small || bound == small_bound;
    }
    return accepted_small;
}

// Input manifest (P1c 15): small enough for an over-bound corpus file.
constexpr size_t small_input_bound = 1024;

std::string sign_input(const Digest& key, std::string_view body) {
    crux::Hasher mac(key);
    mac.update("crux-input-manifest-mac-1\n").update(body);
    return "crux-input-manifest 1\nmac " + mac.hex_digest() + '\n' + std::string(body);
}

bool exercise_input(std::string_view bytes) {
    bool accepted_small = false;
    for (const size_t bound : {small_input_bound, crux::input_manifest_size_bound()}) {
        const auto parsed = crux::parse_input_manifest(secret, bytes, bound);
        if (!parsed) {
            continue;
        }
        require(bytes.size() <= bound, "input: accepted more bytes than the bound");
        require(!parsed->files.empty() && parsed->cgu_count <= crux::manifest_entry_limit,
                "input: accepted an unwritable manifest");
        const auto text = crux::format_input_manifest(secret, *parsed, bound);
        require(text && *text == bytes, "input: accepted bytes are not the canonical encoding");
        require(!crux::parse_input_manifest(foreign, bytes, bound),
                "input: a foreign secret accepted it");
        accepted_small = accepted_small || bound == small_input_bound;
    }
    return accepted_small;
}

std::optional<bool> raw_outcome;       // the replay main reads the last raw result
std::optional<bool> raw_input_outcome; // ... and the last raw input-manifest result
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const std::string_view bytes(reinterpret_cast<const char*>(data), size);
    raw_outcome = exercise(bytes);
    (void)exercise(sign(secret, bytes));
    raw_input_outcome = exercise_input(bytes);
    (void)exercise_input(sign_input(secret, bytes));
    return 0;
}

#ifndef CRUX_LIBFUZZER
namespace {
std::string line(const Digest& key, const Digest& digest, std::string_view size) {
    return "cgu " + crux::to_hex(key) + ' ' + crux::to_hex(digest) + ' ' + std::string(size) + '\n';
}
template <class Put>
void write_input_seeds(const Put& put) {
    crux::InputManifest valid;
    valid.context = make_key(60);
    valid.output = "out/app.exe";
    valid.cgu_manifest = make_key(61);
    valid.cgu_count = 3;
    valid.executable = make_key(62);
    valid.files.push_back({"main.cx", 42, make_key(63)});
    valid.files.push_back({"dep 1:\n.cx", crux::object_size_limit, make_key(64)});
    valid.probes.push_back({crux::InputProbe::Exists, "dep.crn", "", "0"});
    valid.probes.push_back({crux::InputProbe::Equivalent, "a", "b", "1"});
    const auto text = crux::format_input_manifest(secret, valid, small_input_bound).value();
    const auto head = "context " + crux::to_hex(make_key(60)) + "\noutput 0:\ncgus " +
                      crux::to_hex(make_key(61)) + " 0\nexe " + crux::to_hex(make_key(62)) + '\n';
    const auto file = "file " + crux::to_hex(make_key(63)) + " 1 7:main.cx\n";
    put("accept-input-valid", text);
    put("accept-input-minimal", sign_input(secret, head + file + "end\n"));
    put("refuse-input-truncated", text.substr(0, text.size() - 1));
    put("refuse-input-empty", "");
    put("refuse-input-header-only", "crux-input-manifest 1\n");
    auto bad_mac = text;
    bad_mac[26] = bad_mac[26] == '0' ? '1' : '0';
    put("refuse-input-bad-mac", bad_mac);
    put("refuse-input-foreign-secret",
        crux::format_input_manifest(foreign, valid, small_input_bound).value());
    put("refuse-input-cgu-mac", sign(secret, head + file + "end\n"));
    auto padded = text;
    padded.resize(small_input_bound + 1, '\n');
    put("refuse-input-oversized", padded);
    put("refuse-input-no-files", sign_input(secret, head + "end\n"));
    put("refuse-input-no-end", sign_input(secret, head + file));
    put("refuse-input-field-overrun",
        sign_input(secret, head + "file " + crux::to_hex(make_key(63)) + " 1 99:main.cx\nend\n"));
    put("refuse-input-size-over-limit",
        sign_input(secret, head + "file " + crux::to_hex(make_key(63)) + ' ' +
                               std::to_string(crux::object_size_limit + 1) + " 7:main.cx\nend\n"));
    put("refuse-input-leading-zero",
        sign_input(secret, head + "file " + crux::to_hex(make_key(63)) + " 01 7:main.cx\nend\n"));
    put("refuse-input-probe-kind", sign_input(secret, head + file + "probe z 1:a 0: 1:0\nend\n"));
    put("refuse-input-probe-first", sign_input(secret, head + "probe e 1:a 0: 1:0\n" + file + "end\n"));
    put("refuse-input-crlf", sign_input(secret, head + "file " + crux::to_hex(make_key(63)) +
                                                    " 1 7:main.cx\r\nend\n"));
    put("refuse-input-trailing-bytes", sign_input(secret, head + file + "end\nx"));
    put("refuse-input-cgu-count",
        sign_input(secret, "context " + crux::to_hex(make_key(60)) + "\noutput 0:\ncgus " +
                               crux::to_hex(make_key(61)) + ' ' +
                               std::to_string(crux::manifest_entry_limit + 1) + "\nexe " +
                               crux::to_hex(make_key(62)) + '\n' + file + "end\n"));
}
int write_seeds(const std::filesystem::path& directory) {
    namespace fs = std::filesystem;
    fs::create_directories(directory);
    const auto put = [&](const std::string& name, const std::string& bytes) {
        crux::write_file(directory / name, bytes);
    };
    crux::Manifest valid;
    for (unsigned char i = 0; i < small_bound; ++i) {
        valid.cgus.push_back({make_key(static_cast<unsigned char>(10 + i)),
                              make_key(static_cast<unsigned char>(20 + i)), 4096u + i});
    }
    valid.executable = make_key(30);
    const auto text = crux::format_manifest(secret, valid).value();
    const auto exe = "exe " + crux::to_hex(make_key(30)) + '\n';
    const auto key = make_key(40), digest = make_key(41);
    auto hex = crux::to_hex(key);
    put("accept-valid", text);
    put("accept-no-cgus", sign(secret, exe));
    put("accept-size-limit",
        sign(secret, line(key, digest, std::to_string(crux::object_size_limit)) + exe));
    put("refuse-truncated", text.substr(0, text.size() - 1));
    put("refuse-empty", "");
    put("refuse-header-only", "crux-cgu-manifest 4\n");
    auto padded = text;
    padded.resize(crux::manifest_size_bound(small_bound) + 1, '\n');
    put("refuse-oversized", padded);
    std::string four;
    for (unsigned char i = 0; i <= small_bound; ++i) {
        four += line(make_key(static_cast<unsigned char>(50 + i)), digest, "1");
    }
    put("refuse-over-entry-bound", sign(secret, four + exe));
    auto bad_mac = text;
    bad_mac[24] = bad_mac[24] == '0' ? '1' : '0';
    put("refuse-bad-mac", bad_mac);
    put("refuse-foreign-secret", crux::format_manifest(foreign, valid).value());
    put("refuse-duplicate-keys",
        sign(secret, line(key, digest, "1") + line(key, make_key(42), "2") + exe));
    auto non_hex = hex;
    non_hex[7] = 'g';
    put("refuse-non-hex",
        sign(secret, "cgu " + non_hex + ' ' + crux::to_hex(digest) + " 1\n" + exe));
    auto upper = hex;
    upper[0] = 'A';
    put("refuse-upper-hex",
        sign(secret, "cgu " + upper + ' ' + crux::to_hex(digest) + " 1\n" + exe));
    put("refuse-size-over-limit",
        sign(secret, line(key, digest, std::to_string(crux::object_size_limit + 1)) + exe));
    put("refuse-leading-zero", sign(secret, line(key, digest, "01") + exe));
    put("refuse-path",
        sign(secret, "cgu ../" + hex.substr(3) + ' ' + crux::to_hex(digest) + " 1\n" + exe));
    put("refuse-missing-exe", sign(secret, line(key, digest, "1")));
    put("refuse-trailing-bytes", sign(secret, exe + "x"));
    put("refuse-crlf", sign(secret, "cgu " + hex + ' ' + crux::to_hex(digest) + " 1\r\n" + exe));
    write_input_seeds(put);
    std::printf("wrote seeds to %s\n", directory.string().c_str());
    return 0;
}
} // namespace

int main(int argc, char** argv) {
    namespace fs = std::filesystem;
    size_t inputs = 0, accepted = 0, refused = 0;
    auto replay = [&](const fs::path& path) {
        const auto text = crux::read_file(path);
        LLVMFuzzerTestOneInput(reinterpret_cast<const uint8_t*>(text.data()), text.size());
        ++inputs;
        const auto name = path.filename().string();
        const auto& outcome = name.find("-input-") != std::string::npos ? raw_input_outcome
                                                                          : raw_outcome;
        if (name.starts_with("accept-")) {
            ++accepted;
            if (!outcome.value_or(false)) {
                std::fprintf(stderr, "%s: must parse\n", path.string().c_str());
                std::exit(1);
            }
        } else if (name.starts_with("refuse-")) {
            ++refused;
            if (outcome.value_or(true)) {
                std::fprintf(stderr, "%s: must be refused\n", path.string().c_str());
                std::exit(1);
            }
        }
    };
    try {
        if (argc == 3 && std::string_view(argv[1]) == "--write-seeds") {
            return write_seeds(argv[2]);
        }
        for (int i = 1; i < argc; ++i) {
            const fs::path path = argv[i];
            if (fs::is_directory(path)) {
                for (const auto& entry : fs::recursive_directory_iterator(path)) {
                    if (entry.is_regular_file()) {
                        replay(entry.path());
                    }
                }
            } else {
                replay(path);
            }
        }
    } catch (const std::exception& error) {
        // Same contract as a libFuzzer crash: an escaped exception fails the replay.
        std::fprintf(stderr, "input %zu escaped with an exception: %s\n", inputs + 1, error.what());
        return 1;
    } catch (...) {
        std::fprintf(stderr, "input %zu escaped with an unknown exception\n", inputs + 1);
        return 1;
    }
    std::printf("replayed %zu inputs (%zu accept, %zu refuse)\n", inputs, accepted, refused);
    return inputs && accepted && refused ? 0 : 1;
}
#endif
