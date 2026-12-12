// `crux bind-c` manifest (R6a.9c): `<stem>.bind-c.toml`, written beside the generated `.cx`.
// It records what was bound (origin, linkage, convention, size / align / offsets, nullability,
// ownership unknown), every skipped declaration with its reason, and the cache key inputs. Read
// back as untrusted input (checked in, copied, tampered): size, counts and strings are bounded,
// paths are relative and confined, an unknown schema_version is refused.
#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace crux::bind_c {
constexpr long long manifest_schema_version = 1;
// Bumped whenever the generated text or manifest for the same input can change.
// 3: H9.3a SAL contracts; 4: RF1.m u64 constants / `const (T*)*`, RF1.e anonymous members;
// 5: RF2.b2 clang / gcc vector types -> Simd aliases; 6: RF2.d.4 anonymous-member taint (F-029),
// inherited `[[status]]` (D-C386); 7: H9.3d COM servers (`XImpl`, `X.implement`, D-C398);
// 8: QI answers listed bases only (`--com-implement X:Base`, D-C399), argN fallback spelling;
// 9: NC.1 `--strip-prefix` emits `@link::name` for prefixed vendored C symbols
// 10: variadic skip reasons and COM documentation use public terminology.
constexpr long long generator_version = 10;
constexpr size_t manifest_max_bytes = size_t{16} * 1024 * 1024;
// Per array ([[input]], [[skipped]]); far above any real SDK closure / skip list.
constexpr size_t manifest_max_entries = size_t{1} << 20;
constexpr size_t manifest_max_string = 4096;
constexpr long long manifest_max_root = 65535;
// Bound on one header read for the cache / lock digests (the parse itself is clang's).
constexpr size_t header_max_bytes = size_t{256} * 1024 * 1024;

// One header the parse opened: `path` relative to include root `root` (0 = the header's
// directory, then each --include in order, then the sysroot), `digest` = BLAKE3 of its bytes.
struct ManifestInput {
    size_t root = 0;
    std::string path;
    std::string digest;
};
struct ManifestSkip {
    std::string kind;
    std::string name;
    std::string reason;
};
// The fields a cache check and the skip report replay need; items are not read back.
struct Manifest {
    long long generator = 0; // 0 = absent
    std::string target;
    std::string module;
    std::string key;
    // CI.1: bind-c options digest (absent in older manifests = ""); a vendored table compares it
    // with its current [c-import] config.
    std::string options;
    std::string output;
    std::vector<ManifestInput> inputs;
    std::vector<ManifestSkip> skipped;
};

// `dir/stem.bind-c.toml` for output `dir/stem.cx`.
std::filesystem::path manifest_path(const std::filesystem::path& out);
// nullopt with `error` naming the first problem (never echoes file bytes).
std::optional<Manifest> read_manifest(const std::filesystem::path& path, std::string& error);
std::optional<Manifest> parse_manifest(std::string_view text, std::string& error);
// TOML basic string literal (quotes, backslash and control escapes).
std::string toml_quote(std::string_view text);
// 64 lower-case hex digits (a BLAKE3 digest).
bool hex_digest(std::string_view text);
// BLAKE3 hex of `bytes` with every CRLF read as LF: a header or vendored output checks out as CRLF
// on Windows (core.autocrlf) and LF on Linux; a lock row / cache digest must not tell them apart.
std::string text_digest(std::string_view bytes);
// Non-empty printable ASCII path of `/`-separated components, none empty, `.` or `..`; no
// leading `/`, no backslash, no drive colon.
bool safe_relative_path(std::string_view path);
} // namespace crux::bind_c
