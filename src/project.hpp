#pragma once

#include "crux.hpp"

#include <array>
#include <string_view>

namespace crux::project {
namespace fs = std::filesystem;
struct Error : std::runtime_error {
    std::string code;
    Error(std::string code, const std::string& message)
        : std::runtime_error(message), code(std::move(code)) {}
};
struct Dependency {
    fs::path path; // the selected directory (a git checkout's cache directory for git sources)
    fs::path logical_path; // un-dereferenced logical directory for non-git path sources
    std::string version;
    // RF2.c PK.1 & G0.1: `{ git = URL, rev|tag|branch|version = ... }` sources, and path sources
    // inside a fetched checkout (`subdir` = the directory in it). All empty for other path sources.
    std::string git = {}, rev = {}, subdir = {};
    std::string git_rev_spec = {}, git_tag = {}, git_branch = {}, git_package = {},
                resolved_tag = {};
    // H5.3a slice 2: `features = [..]` / `default_features = false` of the requirement.
    std::vector<std::string> features = {};
    bool default_features = true;
    bool is_git_source = false;
};
// R6a.9e (D-C236 / D-C237): one `[c-import.<name>]` table. `header` / `includes` are canonical
// paths inside the package root; `module` is the import path (`c::<name>` by default) with
// `::` segments; `defines` are bind-c `NAME` / `NAME=VALUE` texts.
struct CImport {
    std::string name, module;
    fs::path header;
    std::vector<fs::path> includes;
    // Slice 3 (D793): read-only roots (`-isystem`: declarations there are not bound) and
    // libclang's builtin headers (stddef.h, D795). `includes` / `system_includes` entries are
    // package-relative or env-rooted (`${NAME}/sub`, canonical, never above $NAME).
    std::vector<fs::path> system_includes;
    // The canonical `${NAME}` value of each env-rooted entry (no duplicates): what bind-c is
    // confined to for those entries (HX1.7), since an entry itself re-canonicalizes to itself.
    std::vector<fs::path> env_bases;
    bool clang_builtins = false;
    std::vector<std::string> defines;
    // CI.3 (D-CI3-1): bind-c `--dylib-table` name (empty = no table).
    std::string dylib_table;
};
// Slice 3 (D791): one `[[c_import]]` row of crux.lock: a table's generated output for one
// target. `headers` = BLAKE3 over the package-local inputs bind-c opened (root-relative path +
// digest; SDK / system roots excluded: they differ per machine), `output` = BLAKE3 of the `.cx`.
struct CImportLock {
    std::string name, target, headers, output;
    int64_t generator = 0;
    // CI.1: a vendored table out of date since `bind-c --vendor`: "headers" (package-local
    // headers no longer match the digests its vendored manifest recorded) or "options" (its
    // `[c-import]` config no longer matches the manifest's options digest); "" = current. Not
    // written to the lock: the row keeps the vendored digest, `--locked` fails PKG0007 naming
    // the kind, a plain build warns. A cache table (`check --locked` only) can be "options"
    // too: its config changed since the last build (`vendored` false: the hint is `build`).
    std::string stale;
    bool vendored = false;
    // A vendored manifest from before CI.1 (no options digest): its options are not checked.
    bool options_unchecked = false;
};
inline constexpr size_t max_c_import_lock_entries = 1024;
inline constexpr size_t max_c_import_target_bytes = 64;
// VG G3a/G3b (PK.2 / PK.2b): `[c-source.<name>]` host C / C++ library source definition.
// Typed fields only (no arbitrary cflags / script hooks). Untrusted manifest bounds below.
// NOLINTNEXTLINE(bugprone-exception-escape): std::map move allocates on MSVC
struct CSource {
    std::string name;
    std::string lang = "c"; // "c" or "c++"
    std::string std_ver;    // "c99"|"c11"|"c17"|"c23" (default c11) / "c++17"|"c++20"
    std::string git, rev;
    fs::path path, subdir;
    std::vector<fs::path> files;
    std::vector<fs::path> includes;
    std::map<std::string, std::string> defines;
    std::vector<fs::path> headers;
    std::string module;
    std::string license;
    fs::path notice;
    std::map<std::string, std::vector<std::string>> links;
    std::string feature;
    std::string symbol_prefix;
};
struct CSourceLock {
    std::string name, source, git, rev, checksum, license, notice;
};
inline constexpr size_t max_c_sources = 32;
inline constexpr size_t max_c_source_files = 256;
inline constexpr size_t max_c_source_includes = 64;
inline constexpr size_t max_c_source_defines = 128;
inline constexpr size_t max_c_source_define_bytes = 1024;
inline constexpr size_t max_c_source_total_bytes = size_t{64} * 1024;
inline constexpr size_t max_c_source_lock_entries = 256;
// Bounds on `[c-import.*]` (untrusted manifest, D985): tables, include roots, defines, one
// define's bytes, and every c-import string together.
inline constexpr size_t max_c_imports = 64;
inline constexpr size_t max_c_import_includes = 64;
inline constexpr size_t max_c_import_defines = 256;
inline constexpr size_t max_c_import_define_bytes = 1024;
inline constexpr size_t max_c_import_total_bytes = size_t{64} * 1024;
// RF2.d.5 (F-040): `[lib] deny-panic-from` / `crux --deny-panic-from` entries (untrusted
// manifest / command line): at most this many, each a C identifier of at most 255 bytes.
inline constexpr size_t max_panic_entries = 4096;
inline bool valid_c_symbol(std::string_view name) {
    if (name.empty() || name.size() > 255 || (name[0] >= '0' && name[0] <= '9')) {
        return false;
    }
    for (const char c : name) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '_')) {
            return false;
        }
    }
    return true;
}
struct Package {
    std::string id, name, version, declaration;
    // R6a.9e: `[c-import.<name>]` tables of this package, by name (root package only builds them).
    std::map<std::string, CImport> c_imports;
    // VG G3a (PK.2): `[c-source.<name>]` host C / C++ tables (root or dependency package).
    std::map<std::string, CSource> c_sources;
    fs::path root, logical_root, source_root, entry;
    // RF2.c PK.1 & G0.1: set when the package lies in a git checkout (`source = "git"` row);
    // `subdir` is its directory inside the checkout (empty at the checkout root).
    std::string git, rev, checksum, subdir;
    std::vector<std::string> git_tags, git_branches;
    std::map<std::string, Dependency> requirements;
    std::map<std::string, std::string> dependencies;
    // H1.3a: `[profile.dev]` / `[profile.release]` `debug` (none|lines|full; empty = unset).
    // Only the root package's profiles apply (like Cargo); not a resolution input (lock unchanged).
    std::string debug_dev, debug_release;
    // H1.5 slice 5c: `sanitize` (a cruxc set name, normalized, or `none`; empty = unset).
    std::string sanitize_dev, sanitize_release;
    // P2 a6 (D-P2.35): `opt-level = 0 | 1 | 2 | 3` (-1 = unset: dev 0, release 2).
    int opt_level_dev = -1, opt_level_release = -1;
    // R10.3: `[profile.dev]` / `[profile.release]` `lto` (`off` | `thin`; empty = unset -> off).
    std::string lto_dev, lto_release;
    // R6a.8 (D988): `[target.<alias>] libraries = [..]`: target name -> system libraries, in
    // manifest order. A resolution input only when present (other locks keep their digest).
    std::map<std::string, std::vector<std::string>> libraries;
    // CI.2 (project-link-inputs.md): `[target.<alias>] library-dirs = [..]`: target name ->
    // package-relative directories (syntax checked at parse; confined + resolved at build by
    // resolve_link_inputs). A resolution input only when present.
    std::map<std::string, std::vector<std::string>> library_dirs;
    // H5.2: `[target.<alias>] cpu = ".."` / `features = ["+a", "-b"]` (root package only,
    // D-H5.3; checked against the target's table). Build inputs, not resolution inputs.
    std::map<std::string, std::string> cpus;
    std::map<std::string, std::vector<std::string>> target_features;
    // H5.3a: `[features]`: name -> what it enables (`feature` or `dep/feature`, dep = a
    // `[dependencies]` key); `default` kept apart. Every package's set resolves (slice 2).
    std::map<std::string, std::vector<std::string>> features;
    std::vector<std::string> default_features;
    // H5.3a: `[profile.<custom>] inherits = "dev" | "release"` (root package only, D-H5.7).
    std::map<std::string, std::string> profile_inherits;
    // RF2.a2 (library-output.md, D-C379): `[lib] kind = "shared" | "static"`, optional `name`
    // (file stem, default: the package name) and `header` (RF2.b, a contained `.h` path; empty =
    // none). Empty `lib_kind` = no [lib] table. Root package only builds it; a build input, not a
    // resolution input.
    std::string lib_kind, lib_name;
    fs::path lib_header;
    // RF2.d.5 (F-040): `[lib] deny-panic-from = ["sym", ..]` (C symbols, at most
    // max_panic_entries) and `panic-allowlist = "file"` (contained path): `crux check|build`
    // forward them as cruxc --deny-panic-from / --panic-allowlist when no flag is given.
    std::vector<std::string> lib_deny_panic_from;
    fs::path lib_panic_allowlist;
    // Configurable build directory and post-build copy destination (`[build] dir` / `copy_to`).
    // Root/entry package only (build inputs, not resolution inputs).
    std::string build_dir, copy_to;
    fs::path build_dir_path, copy_to_path;
    std::vector<fs::path> build_env_bases;
    Package() = default;
    Package(const Package&) = default;
    Package& operator=(const Package&) = default;
};
struct Graph {
    fs::path root;
    fs::path logical_root;
    std::string entry;
    std::map<std::string, Package> packages;
    bool reused_lock = false;
    // PK.1 workspaces (D-B20): `root` is the workspace root (where crux.lock lives) and `members`
    // the ids of its member packages, root package first; empty outside a workspace. A graph
    // resolve returns for a member holds only what that member reaches. `virtual_root`: the
    // command ran at a workspace root without a `[package]` (only fetch / update apply there).
    std::vector<std::string> members = {};
    bool virtual_root = false;
    std::vector<std::string> warnings = {};
    Graph() = default;
    Graph(const Graph&) = default;
    Graph& operator=(const Graph&) = default;
};
bool valid_alias(const std::string& text);
std::optional<fs::path> find_manifest_file(const fs::path& directory);
bool is_clynx_project(const fs::path& directory);
std::string state_dir_name(const fs::path& root);
fs::path lock_path(const fs::path& scope_root);
fs::path discover(const fs::path& start, fs::path* logical_out = nullptr);
// crux fmt inputs: the package's .cx sources (source root, tests/, examples/, the entry; not
// nested packages), and every .cx file under a directory. Sorted, without links, hidden
// directories or vendor/third_party/build trees.
std::vector<fs::path> package_sources(const fs::path& root);
// The package's modules: `.cx` files under its source root, not those of nested packages, and
// not tests/ or examples/ when the source root is the package root.
std::vector<fs::path> module_sources(const Package& package);
std::vector<fs::path> directory_sources(const fs::path& directory);
// `offline` (RF2.c PK.1): a git dependency missing from the cache is an error, never fetched.
Graph resolve(const fs::path& root, bool locked, bool prepare, bool offline = false,
              const fs::path& logical_root = {});
// D-B20: `root` (canonical, from discover) is a workspace root without its own [package].
bool virtual_workspace_root(const fs::path& root);
// Reads and validates `[build] dir` from `root / "crux.toml"` (if present) for `crux clean`.
std::optional<fs::path> configured_build_dir(const fs::path& root);
// R6a.9e: where the build cache keeps the generated module of `import` of the package at `root`
// (`<root>/.crux/c-import/<first segment>/<rest>.cx`), and its bind-c `--module` text.
fs::path c_import_output(const fs::path& root, const CImport& import);
std::string c_import_module_declaration(const CImport& import);
// `<root>/vendor/c-import/<segments>.cx`: where `crux bind-c --vendor` commits a table's output
// (D792). A module root whose `vendor/c-import/<root>` directory exists is read from there (no
// libclang, no generation), never from the cache.
fs::path c_import_vendored(const fs::path& root, const CImport& import);
bool c_import_is_vendored(const fs::path& root, const CImport& import);
// Reads crux.lock's `[[c_import]]` rows (untrusted: count, keys, spellings bounded; PKG0007
// names the row index, never echoes its bytes). No lock / no array -> empty.
std::vector<CImportLock> read_c_import_lock(const fs::path& root);
// Records `current` (this build's rows for `target`) in crux.lock. `locked`: nothing written; a
// missing, `stale` or different row -> PKG0007 drift naming the table. Else this target's rows are
// replaced, rows of tables no longer declared dropped, other targets' rows kept.
void record_c_import_lock(const fs::path& root, const Package& package, const std::string& target,
                          const std::vector<CImportLock>& current, bool locked);
// VG G3a (PK.2): reads / records `[[c_source]]` rows in crux.lock (format_version 3).
std::vector<CSourceLock> read_c_source_lock(const fs::path& root);
void record_c_source_lock(const fs::path& root, const std::vector<CSourceLock>& current,
                          bool locked);
// CI.2 (project-link-inputs.md): a `libraries` name found in its package's `library-dirs`
// (`file` canonical, inside the package root, at most max_project_library_bytes; `digest` =
// BLAKE3 hex of its bytes). `system`: the other names (R6a.8 `--link-lib`). A name several
// packages use appears once and must resolve the same way in each (PKG0001 otherwise).
inline constexpr size_t max_library_dirs = 16, max_library_dir_bytes = 256;
inline constexpr uintmax_t max_project_library_bytes = uintmax_t{1} << 30;
inline constexpr size_t max_link_library_lock_entries = 256;
struct ProjectLibrary {
    std::string name;
    fs::path file;
    std::string digest;
    // Windows: the library asks for the dynamic CRT (`/DEFAULTLIB:msvcrt`, built /MD, or COFF
    // undefined `__imp_` UCRT/vcruntime symbol references) while programs link the static one:
    // the build warns (D-CI2-5), the link would hold both.
    bool dynamic_crt = false;
};
struct LinkInputs {
    std::vector<std::string> system;
    std::vector<ProjectLibrary> files;
};
// Untrusted manifests: each dir is canonicalized and must lie inside its package root, as must
// each resolved file (regular, size bounded); any violation -> PKG0001 naming package, target
// and index, never the value. Reads only the selected target's lists. `cache_root` (optional,
// a tool-managed directory): digests and CRT scans of unchanged libraries are cached there by
// file metadata, so a no-op build reads no library bytes.
LinkInputs resolve_link_inputs(const Graph& graph, const TargetDescription& target,
                               const fs::path& cache_root = {});
// `[[link_library]]` rows `{ target, package, name, digest }` of the workspace lock, one per
// owning package (D-CI2-7). `locked`: nothing written; a missing row, another digest, or a row
// of this target a graph package names that no library-dirs file matches now -> PKG0007. Else
// the graph's packages' rows of this target are replaced, their other targets' rows kept while
// still named, and rows of packages outside the graph (other workspace members) untouched.
void record_link_library_lock(const fs::path& root, const Graph& graph, const std::string& target,
                              const std::vector<ProjectLibrary>& current, bool locked);
// R6a.9e: adds one synthetic package per distinct first module segment of the entry package's
// c-imports (source root = its cache directory) and the alias to the entry package. A missing
// generated module -> PKG0002 "run crux build" (check / LSP never run libclang).
void attach_c_imports(Graph& graph, const std::vector<CImport>& extra = {});
// `crux add ALIAS --path DIR` or `--git URL [--rev H | --tag T | --branch B | --version V]
// [--subdir D | --package P]`.
struct AddSource {
    fs::path path;
    std::string git, rev, tag, branch, version, subdir, package;
};
// Writes the requirement into the manifest and re-resolves the lock (git: fetched unless
// `offline`). The same source again only re-resolves; `locked` refuses any change.
void add_dependency(const fs::path& root, const std::string& alias, const AddSource& source,
                    bool locked, bool offline = false, const fs::path& logical_root = {});
// `crux update [ALIAS]` (D-B19): resolves from the manifests alone (the old lock's selections
// are ignored) and rewrites crux.lock. A git package whose (url, rev) the old lock already
// pinned must still have that checksum (else PKG0007, nothing written). ALIAS (a dependency of
// the root package) re-fetches that git dependency first unless `offline`.
Graph update(const fs::path& root, const std::string& alias, bool offline,
             const fs::path& logical_root = {});
// H5.3a slice 2: the root's feature choice (CLI); dependents' requests come from manifests.
struct FeatureRequest {
    std::vector<std::string> features = {};
    bool defaults = true, all = false;
};
// Package id -> its sorted enabled features (packages with none are absent): per package the
// union of every dependent's request and (root) `root`, closed over `[features]` entries
// (`dep/feature` included). An undeclared name -> PKG0001.
using FeatureSets = std::map<std::string, std::vector<std::string>>;
FeatureSets resolve_features(const Graph& graph, const FeatureRequest& root);
// Source plan schema 2: per package `features` (from `features`) + `declared_features`, and
// `profiles` (the active chain, e.g. bench > release) when not empty. The one-argument form
// uses the default resolution and no profile chain (LSP identity, `crux doc`).
std::string source_plan(const Graph& graph, const FeatureSets& features,
                        const std::vector<std::string>& profiles);
std::string source_plan(const Graph& graph);
std::string graph_json(const Graph& graph);
void create(const fs::path& destination, bool library, bool clynx_mode = true);
struct MigrationStep {
    std::string kind, from, to, note;
};
struct MigrationReport {
    fs::path root;
    bool dry_run = false;
    std::vector<MigrationStep> steps;
    std::vector<std::string> warnings;
};
MigrationReport migrate(const fs::path& root, bool dry_run);
// H1.6 (D85): `log` with each `crux-frame` line of a panic trace rewritten through
// llvm-symbolizer against `executable`; unchanged (and `warning` set) when it cannot.
std::string symbolize_log(const fs::path& executable, const std::string& log, std::string& warning);
// H1.6b bounds (D524): trace frames symbolized, frame / header line length, inlined entries per
// frame, symbolizer stdout, symbolizer wall time, `crux symbolize` log size, image read.
struct symbolize_limits {
    static constexpr size_t frames = 256, line = 4096, inlined = 64,
                            symbolizer_output = size_t{1} << 20, log = size_t{64} << 20,
                            image = size_t{1} << 30;
    static constexpr unsigned timeout_ms = 30000;
};
struct TraceFrame {
    size_t begin, end;       // the frame line's bytes in the log, line break included
    std::string_view ending; // "\r\n", "\n" or "" (last line)
    unsigned index;          // the `crux-frame <n>` field: 0 starts a trace
    unsigned long long address;
};
struct TraceScan {
    std::vector<TraceFrame> frames;
    std::vector<std::string> build_ids; // each `crux-trace build-id=` header (may be empty)
    bool over_frames = false;
};
// The pure (fuzzed) parts of symbolize_log: scan the log, rewrite its frame lines from the
// symbolizer's output (every other byte copied as is), read a PE / ELF image's build id.
TraceScan scan_trace(std::string_view log);
std::string rewrite_trace(std::string_view log, const TraceScan& scan,
                          std::string_view symbolizer_output, bool& resolved);
std::string executable_build_id(std::string_view image);
} // namespace crux::project
