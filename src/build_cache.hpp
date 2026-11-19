#pragma once

// Per-CGU build cache (fast-builds P1c 14b, D40 / D41). One object per CGU in a store shared by
// every cache slot, `<cache root>/objects/<key hex>.o`, and one manifest per slot (per output)
// that maps CGU keys to the keyed digest and size of the object built for them, plus a record of
// the executable last linked from them. The cache directory may sit in an untrusted checkout:
// keys, digests and the manifest MAC are keyed by the per-user secret (hash.hpp), the manifest is
// bounded and parsed strictly, and every reused object is re-hashed before it is linked.

#include "hash.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace crux {
struct Program;
struct Partition;

// Read bounds (untrusted input): CGU entries, recorded object size, manifest bytes. 2^20 CGUs =
// one per module of a million-module program (a representation limit, not a project cap); a
// build of more CGUs writes no manifest. The entry ceiling D60 retention keeps is 100000.
constexpr size_t manifest_entry_limit = size_t{1} << 20;
constexpr size_t manifest_retention_ceiling = 100000;
constexpr uint64_t object_size_limit = uint64_t{1} << 40;
// Bytes a manifest of `entries` entries can take: header + mac line + `entries` longest `cgu`
// lines ("cgu " + 64 + ' ' + 64 + ' ' + 13 digits + '\n' = 148) + the exe line.
constexpr size_t manifest_size_bound(size_t entries) {
    return 20 + 69 + entries * 148 + 69;
}
// D61: entries a build of `cgus` CGUs reads from its slot's manifest: a manifest written for at
// most twice as many CGUs, or with the retention ceiling (14.8 MB, under 16 MiB), whichever is
// more; never above manifest_entry_limit. A planted manifest in a checkout so costs at most
// ~16 MiB of reading for any program of <= 100000 CGUs and stays proportional to the program
// above that; a larger manifest (the program shrank by more than half) is a full miss and
// rewrite.
constexpr size_t manifest_read_entries(size_t cgus) {
    const size_t wanted = cgus > manifest_entry_limit / 2 ? manifest_entry_limit : 2 * cgus;
    const size_t floor = wanted > manifest_retention_ceiling ? wanted : manifest_retention_ceiling;
    return floor < manifest_entry_limit ? floor : manifest_entry_limit;
}

// Everything outside the program that shapes a CGU's object (D41).
struct CguKeyContext {
    std::string build_id;      // compiler sources + build settings (CRUX_BUILD_ID)
    std::string llvm_identity; // configured LLVM library: version, path, size, mtime
    std::string target_json;   // target_description_json of the selected target
    std::string triple;
    bool optimize = false;
    bool trace_resources = false;
    bool emit_llvm = false;
};
// One key per CGU of `cgus`, in CGU order: keyed BLAKE3 under `secret` of "crux-cgu-1", the
// context, and per unit the CGU lowers (one, or every unit for the whole-program CGU) its source
// path, package id, runtime path, module name and source bytes plus the module name, package id
// and deep interface hash of each direct import; then the entry flag, bucket and bucket count.
// Fields are length-prefixed, so no two inputs share an encoding. Calls deep_interface_hash
// (single thread). `source_bytes_hashed` (optional) grows by the source bytes hashed.
std::vector<Digest> cgu_keys(const Digest& secret, const CguKeyContext& context,
                             const Program& program, const Partition& cgus,
                             uint64_t* source_bytes_hashed = nullptr);

// Keyed digest of a build product (object or executable): keyed BLAKE3 of "crux-file-1\n" +
// `bytes`. The domain prefix keeps a product digest from ever equalling a manifest MAC or key.
Digest product_digest(const Digest& secret, std::string_view bytes);
// product_digest of a file streamed from disk, if it is a regular file (not through a link)
// holding at most `limit` bytes; its size is returned with it.
struct FileDigest {
    Digest digest{};
    uint64_t size = 0;
};
std::optional<FileDigest> file_product_digest(const Digest& secret,
                                              const std::filesystem::path& file, uint64_t limit);
// The record the manifest keeps for an executable: keyed BLAKE3 of "crux-exe-1\n", the link
// identity (linker, environment, runtime, options), the CGU keys in link order and the
// executable's bytes. Any change to how or from what it would be linked changes the record, so
// a stale executable is relinked even when every object is reused.
std::optional<Digest> executable_record(const Digest& secret, std::string_view link_identity,
                                        const std::vector<Digest>& keys,
                                        const std::filesystem::path& executable);
// Constant-time equality (MAC and digest comparisons).
bool digest_equal(const Digest& a, const Digest& b);

// D40 manifest, one per slot:
//   "crux-cgu-manifest 4\n" "mac <hex64>\n" ("cgu <key hex64> <digest hex64> <size>\n")* "exe
//   <hex64>\n"
// MAC = keyed BLAKE3 of "crux-cgu-manifest-mac-1\n" + the bytes after the mac line. Hex is lower
// case, 64 digits; size is decimal without leading zeros, <= object_size_limit; at most
// manifest_entry_limit entries, keys distinct.
struct ManifestEntry {
    Digest key{}, digest{};
    uint64_t size = 0;
};
struct Manifest {
    std::vector<ManifestEntry> cgus;
    Digest executable{};
};
// Nothing when `manifest` holds more than manifest_entry_limit entries: parse_manifest would
// refuse what it wrote, so the caller skips the write (and says so).
std::optional<std::string> format_manifest(const Digest& secret, const Manifest& manifest);
// D60: how many entries a slot's manifest keeps for a build of `cgus` CGUs: 4 x cgus, at least
// 4096, at most manifest_retention_ceiling (a manifest then holds max(CGUs, retention)
// entries).
size_t manifest_retention(size_t cgus);
// The manifest a build writes: `current` (this build's CGUs, CGU order), then the entries of
// `previous` (most recent first) whose keys are not current, while the count stays within
// manifest_retention. Earlier entries let a reverted edit reuse its old objects; each is still
// verified against the store before reuse.
Manifest next_manifest(const std::vector<ManifestEntry>& current, const Digest& executable,
                       const Manifest* previous);
// The manifest `bytes` hold, or nothing when they are not exactly a manifest MAC'd under `secret`
// (size <= manifest_size_bound(max_entries), MAC checked in constant time before any parsing,
// grammar, <= max_entries entries, duplicate keys). Never throws on content.
std::optional<Manifest> parse_manifest(const Digest& secret, std::string_view bytes,
                                       size_t max_entries = manifest_entry_limit);
// parse_manifest of a regular file read with read_bounded(manifest_size_bound(max_entries)); a
// missing, oversized, non-regular or unreadable file is nothing. The driver passes
// manifest_read_entries(CGUs) (D61).
std::optional<Manifest> read_manifest(const Digest& secret, const std::filesystem::path& file,
                                      size_t max_entries);

// The shared object store, `<cache root>/objects`. Names are key hex digits only.
class ObjectStore {
  public:
    ObjectStore(std::filesystem::path directory, const Digest& secret);
    [[nodiscard]] std::filesystem::path path(const Digest& key) const;
    // Whether the stored object for `key` is a regular file (not a link) of exactly `size` bytes
    // whose product_digest is `digest`: the content is re-hashed on every call (no mtime trust).
    [[nodiscard]] bool get(const Digest& key, const Digest& digest, uint64_t size) const;
    // Stores the object staged at `staged` (same volume, a unique per-build name) for `key`. An
    // entry that already verifies (get) is kept and `staged` stays where it is; otherwise
    // `staged` is renamed over the name (a damaged or planted entry is replaced, never written
    // through). Best effort: a failed rename (another process holds the name open on Windows)
    // leaves `staged` in place. Returns where the object now is, for the link.
    std::filesystem::path put(const Digest& key, const std::filesystem::path& staged,
                              const Digest& digest, uint64_t size) const;

  private:
    std::filesystem::path directory_;
    Digest secret_;
};
} // namespace crux
