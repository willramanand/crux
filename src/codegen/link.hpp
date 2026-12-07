// Native link line (fast-builds P1b 8c): moved from main.cpp so cruxc and llvm-smoke share it.
#pragma once

#include "build_cache.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace crux {
// The configured native link (config.hpp, scripts/link_command.cmake): the captured driver
// arguments with the placeholder input replaced by `objects` and the placeholder output (alone
// or as a flag's suffix, e.g. `-out:`) by `output`.
//
// A line longer than `link_response_threshold()` characters once joined (fast-builds P1c 12a:
// Windows refuses command lines over 32767, reached by ~300 objects under a deep cache path)
// is written to `response_file` instead, one quoted argument per line, and the command becomes
// linker + `@response_file`. The caller owns `response_file`'s directory: cruxc passes its
// private, link-checked staging directory, written under the output lock.
// `extra` is appended after the captured arguments (H1.1: the debug link options).
std::vector<std::string> link_command(const std::vector<std::string>& objects,
                                      const std::filesystem::path& output,
                                      const std::filesystem::path& response_file,
                                      const std::vector<std::string>& extra = {});
// RF2.a1 (library-output.md): the captured `clang -### -shared` line, expanded like
// link_command (Windows: `-dll`, no `-implib:`, the caller adds `/IMPLIB:`; Linux: `-shared`).
// Unavailable (not captured on this host) when shared_link_available() is false.
bool shared_link_available();
std::vector<std::string> shared_link_command(const std::vector<std::string>& objects,
                                             const std::filesystem::path& output,
                                             const std::filesystem::path& response_file,
                                             const std::vector<std::string>& extra = {});
// RF2.a1: a static library of `members` (objects + archives, archive members flattened):
// `lld-link /lib` on Windows, `llvm-ar qcsDL` on Linux; deterministic bytes. The output must
// not exist (llvm-ar appends). Unavailable when archive_available() is false.
bool archive_available();
std::vector<std::string> archive_command(const std::vector<std::string>& members,
                                         const std::filesystem::path& output,
                                         const std::filesystem::path& response_file);
// H1.5 (D82): the link arguments `--sanitize=<set>` appends (`address`, `fuzzer`,
// `address,fuzzer`; empty: that set's runtime was not captured on this host).
std::vector<std::string> sanitizer_link_arguments(std::string_view set);
// R10.3 / Phase 4B: link tuning per optimization level. At -O0 (dev) and -O1 (fast dev release),
// disables ICF (/OPT:NOICF on Windows, --icf=none on Linux) when the base link line enables it,
// keeping /OPT:REF / --gc-sections enabled; -O2/-O3 keep /OPT:REF,ICF / --icf=safe.
std::vector<std::string> release_link_arguments(int opt_level);
// Phase 4B: cached pre-archived unchanged `shipped_std` CGU bundle for fast O0 dev linking.
constexpr std::size_t std_bundle_min_objects = 4;
constexpr std::uint64_t std_bundle_max_bytes = std::uint64_t{128} << 20; // 128 MiB

struct StdBundleMember {
    Digest cgu_key{};
    Digest product_digest{};
    std::filesystem::path path;
};

// Deterministic keyed bundle identity over target triple/arch + sorted (cgu_key, product_digest).
Digest std_bundle_key(const Digest& secret, std::string_view triple, std::string_view arch,
                      const std::vector<StdBundleMember>& members);

// MAC-verified sidecar metadata for a cached stdlib bundle (`<bundle_key>.sha`).
std::string format_std_bundle_meta(const Digest& secret, const FileDigest& digest);
std::optional<FileDigest> parse_std_bundle_meta(const Digest& secret, std::string_view bytes);

// Writes a deterministic `!<arch>\n` archive in-process (no subprocess). When `coff_indexed` is
// true (Windows COFF), emits the First Linker Member (`/`) symbol index and returns nullopt if any
// member is BigObj, malformed, or carries `.CRT$` / `.drectve` sections (safe fallback to loose
// objects). Returns the archive's keyed `FileDigest` on success.
std::optional<FileDigest> write_std_bundle_archive(const Digest& secret,
                                                   const std::vector<StdBundleMember>& members,
                                                   const std::filesystem::path& output,
                                                   bool coff_indexed);

// Reuses a verified cached bundle from `<cache_root>/bundles/` (when `cache_root` is non-empty) or
// writes a deterministic bundle to `staging_output` (`--no-incremental`), returning the archive
// path or nullopt to fall back to individual objects.
std::optional<std::filesystem::path>
prepare_std_bundle(const Digest& secret, std::string_view triple, std::string_view arch,
                   std::vector<StdBundleMember> members, const std::filesystem::path& cache_root,
                   const std::filesystem::path& staging_output, StatIndex* stat_index,
                   bool coff_indexed, bool* cache_hit = nullptr);

// Phase 8B: `--dev-shared-deps` (`CLYNX_DEV_SHARED_DEPS=1`) pre-linked dynamic dev dependencies.
constexpr std::uint64_t dev_deps_max_bytes = std::uint64_t{256} << 20; // 256 MiB

struct CoffSymbolSummary {
    std::vector<std::string> defined_code; // defined external symbols in executable code sections
    std::vector<std::string> defined_data; // defined external symbols in non-code / common / abs
    std::vector<std::string> undefined;    // undefined external symbol references
    bool has_crt_section = false;          // contains `.CRT$` section(s)
    bool has_drectve = false;              // contains `.drectve` section(s)
    bool has_weak_external = false;        // contains IMAGE_SYM_CLASS_WEAK_EXTERNAL
};

// Inspects a regular COFF object file and classifies its external symbols into code definitions
// (`IMAGE_SCN_CNT_CODE` / `IMAGE_SCN_MEM_EXECUTE`), data definitions, and undefined references.
// Returns false on BigObj or malformed input.
bool inspect_coff_object(std::string_view bytes, CoffSymbolSummary& out);

// Inspects every COFF object member of a `!<arch>\n` archive and merges their external symbol sets
// (removing intra-archive definitions from `undefined`). Returns false on malformed input, import
// libraries, or unsupported members.
bool inspect_coff_archive(std::string_view bytes, CoffSymbolSummary& out);

// Returns whether a COFF defined code symbol is safe to export via a Windows `.def` file for
// `dev-deps-<key>.dll` (excludes CRT inline COMDATs, C++ mangled internals, and entry points).
bool is_exportable_dev_deps_symbol(std::string_view name);

struct DevDepsCandidate {
    enum class Kind { StdCgu, VendorArchive, Runtime };
    Kind kind = Kind::StdCgu;
    CoffSymbolSummary symbols;
    bool eligible = true;
};

// 100% sound Windows PE/COFF partitioning fixpoint: decides which candidates can safely move into
// `dev-deps-<key>.dll` without any EXE->DLL DATA reference, EXE->DLL non-exportable code
// reference, or DLL->EXE symbol reference. Returns a boolean mask aligned with `candidates` (empty
// if `Runtime` cannot stay in the DLL or eligibility thresholds are not met).
std::vector<bool> partition_dev_deps_windows(const std::vector<CoffSymbolSummary>& exe_objects,
                                             const std::vector<DevDepsCandidate>& candidates);

struct DevDepsVendorMember {
    std::string name;      // archive filename (sorted into key)
    std::string raw_digest; // raw BLAKE3 hex digest of the archive bytes
    std::filesystem::path path;
};

struct DevDepsKeyInput {
    std::string triple;
    std::string arch;
    std::string debug_name;
    std::string linker_identity;
    std::string runtime_fp;
    std::string int128_fp;
    std::vector<std::string> system_links;
    std::vector<StdBundleMember> std_members;
    std::vector<DevDepsVendorMember> vendor_members;
    bool include_runtime = false;
};

struct DevDepsMeta {
    FileDigest dll{};
    FileDigest implib{}; // Windows only; size==0 on Linux
};

Digest dev_deps_key(const Digest& secret, const DevDepsKeyInput& input);
std::string format_dev_deps_meta(const Digest& secret, const DevDepsMeta& meta);
std::optional<DevDepsMeta> parse_dev_deps_meta(const Digest& secret, std::string_view bytes);

struct DevDepsResult {
    std::filesystem::path runtime_lib; // `<cache_root>/dev-deps/dev-deps-<key32>.dll` or `.so`
    std::filesystem::path link_input;  // `.lib` import library on Windows, `.so` on Linux
    FileDigest runtime_digest{};       // verified keyed FileDigest of `runtime_lib`
    bool cache_hit = false;
    bool includes_runtime = false;
};

// Reuses a MAC-verified cached dynamic dependency library from `<cache_root>/dev-deps/`, or links
// and publishes it atomically on a miss. Returns nullopt on any failure (caller falls back cleanly
// to static linking).
std::optional<DevDepsResult>
prepare_dev_deps(const Digest& secret, const DevDepsKeyInput& input,
                 const std::vector<std::string>& export_symbols,
                 const std::filesystem::path& runtime_obj,
                 const std::filesystem::path& int128_archive,
                 const std::vector<std::string>& system_link_args,
                 const std::filesystem::path& cache_root,
                 const std::filesystem::path& staging_dir, StatIndex* stat_index, bool windows_os,
                 std::size_t link_threads, bool* spawned_linker = nullptr);

// Phase 8B: Windows dynamic-CRT linker overrides used symmetrically for BOTH `dev-deps-*.dll`
// and the `--dev-shared-deps` EXE when the captured link line defaults to static `libcmt`, so EXE
// and DLL always share a single process-wide dynamic UCRT heap and stdio table.
std::vector<std::string> windows_dev_deps_dynamic_crt_args();

// Phase 8B fast-path index for Windows `--dev-shared-deps`: a MAC-verified zero-false-negative
// Bloom filter snapshot stored in `<cache_root>/dev-deps/idx-<cand_key32>.idx`. On warm edits where
// the candidate stdlib+vendor set is unchanged, verifying only the tiny user EXE objects against
// the Bloom filters proves Rules 1-4 in <0.2ms without reading any stdlib `.o` or vendor `.a`.
std::optional<DevDepsResult>
try_dev_deps_fast_hit_windows(const Digest& secret, const DevDepsKeyInput& all_candidates_key,
                              const std::vector<CoffSymbolSummary>& exe_objects,
                              const std::filesystem::path& cache_root, StatIndex* stat_index);

void write_dev_deps_fast_index_windows(const Digest& secret,
                                       const DevDepsKeyInput& all_candidates_key,
                                       const std::vector<DevDepsCandidate>& candidates,
                                       const std::filesystem::path& cache_root);
// Perf P1a: cap linker worker threads (/threads:N on lld-link, --threads=N on ld.lld) to the
// effective worker budget so the linker does not oversubscribe high-core machines.
std::vector<std::string> linker_thread_arguments(std::string_view os, std::size_t threads);
// H1.5 (D510): the configured ASan runtime DLL (absolute; empty off Windows / without ASan).
std::filesystem::path asan_runtime_dll();
// 30000 (headroom under Windows' 32767); test-only CRUX_INTERNAL_LINK_RSP_THRESHOLD=N
// overrides it (0 = always use a response file).
std::size_t link_response_threshold();
// One argument as the host linker's response-file tokenizer reads it back: lld-link (Windows
// rules: backslashes literal unless they precede a quote) or ld.lld (GNU rules: backslash
// escapes the next character).
std::string response_file_argument(std::string_view argument);

// Vendored C archives (vendored-c.md step 6, D-C32). Installed layout, written by
// `scripts/vendor_c.py stage`: `<vendor_root>/<lib>/` holds the archives, `ARCHIVES` (their link
// order, one file name per line), `DEPS` (vendored libraries this one calls, one per line) and
// `NOTICE.txt`. The toolchain's vendor root is `<prefix>/lib/crux/vendor` (bin/../lib/crux/vendor).
struct VendorLink {
    std::vector<std::string> libs;               // closure of `needed`, link order, each once
    std::vector<std::filesystem::path> archives; // every lib's ARCHIVES, in that order
    std::string error;                           // non-empty: unknown lib, bad name, cycle, I/O
};
// `needed` = the `links = [...]` names of the used std modules (any order, duplicates allowed).
// A library comes before every library it depends on (an archive resolves only earlier
// references: curl before nghttp2 / c-ares / aws-lc), each archive once. Empty `needed` -> empty
// result and no file access, so a program without vendored code links byte-identically.
VendorLink vendor_link_inputs(const std::vector<std::string>& needed,
                              const std::filesystem::path& vendor_root);
// `bin/../lib/crux/vendor` for a compiler at `compiler`.
std::filesystem::path vendor_root_for(const std::filesystem::path& compiler);
// Step 6 slice 2 (D-C35): the vendored libraries module `module` links (its `links` metadata;
// defined in modules.cpp). Shipped std modules (`shipped_std`): the compiled-in table there,
// filled as std modules gain extern C bindings (M3). Any module, test-only:
// CRUX_INTERNAL_VENDOR_LINKS="<module>=<lib>[,<lib>...][;...]" (fixture modules until then).
std::vector<std::string> module_vendor_links(std::string_view module, bool shipped_std);
// H9.6: the OS import libraries a shipped std module binds (`std.os.windows.ole` -> ole32 on
// Windows), linked like `--link-lib` whenever the module is in the program. Fixed table.
std::vector<std::string_view> module_system_links(std::string_view module, bool shipped_std,
                                                  std::string_view os);
// The toolchain's vendor root (vendor_root_for the running compiler); test-only
// CRUX_INTERNAL_VENDOR_ROOT=<dir> replaces it (fake installed trees).
std::filesystem::path vendor_root();
// D-C34: `<output file name>.THIRD_PARTY_NOTICES.txt` beside `output` (one per output, so two
// programs in one directory never overwrite each other's notices).
std::filesystem::path third_party_notices_path(const std::filesystem::path& output);
// D-C36 follow-up (D-C38): every file a vendored link of `output` depends on, for the input
// manifest to vouch for: each lib's DEPS / ARCHIVES / NOTICE.txt, every archive, and the
// output's notices file. Empty when `link.libs` is.
std::vector<std::filesystem::path> vendor_noop_inputs(const VendorLink& link,
                                                      const std::filesystem::path& vendor_root,
                                                      const std::filesystem::path& output);
// D-C8: writes the notices file (each lib's NOTICE.txt under a header) when `libs` is
// non-empty. Empty `libs`: removes a notices file only if cruxc wrote it (first-line marker), so a
// rebuild that drops its vendored code leaves no stale notices and never deletes a user's file.
// Returns false + `error` on I/O failure.
bool write_third_party_notices(const std::filesystem::path& output,
                               const std::vector<std::string>& libs,
                               const std::filesystem::path& vendor_root, std::string& error);
} // namespace crux
