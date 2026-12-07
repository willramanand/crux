// No-op build check (fast-builds P1c 15, D42 / D64-D70): the one implementation of the
// input-manifest hit check, shared by cruxc's fast path and `crux build` / `run` / `test`, which
// runs it in process and spawns cruxc only on a miss (D70). No LLVM: crux links this library.
#pragma once

#include "build_cache.hpp"
#include "crux.hpp"
#include "hash.hpp"
#include "stage_timer.hpp"
#include "target.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace crux {
// Deterministic work counters for the perf gate (scripts/perf_gate.py): equal inputs and cache
// state give equal values on every run, machine and checkout directory.
struct Counters {
    uint64_t functions_lowered = 0; // `define`s in the emitted module (helpers included)
    uint64_t ir_instructions = 0;   // instruction lines inside those definitions
    uint64_t cgus_built = 0;        // codegen units lowered + compiled this build
    uint64_t cgus_reused = 0;       // codegen units taken from the cache
    uint64_t processes_spawned = 0; // child processes started (not the program `run` executes)
    // Bytes of compiler-determined content fingerprinted: module sources, interfaces and (under
    // --emit-llvm) IR.
    // Native artifacts (object, executable, runtime: host toolchain + SDK) and key strings
    // (paths, environment) are hashed too but vary per host / directory, so are not counted.
    uint64_t bytes_hashed = 0;
    // Borrow-check work units (borrowing.cpp `charge`), summed over all checked function bodies.
    uint64_t borrow_work = 0;
    // R4c c4 (D117): distinct generic fn instances monomorphized (timings 0.2, additive).
    uint64_t instances = 0;
    // P2 a0 (additive): modules type-checked this build (every loaded unit today; module
    // summaries, b4, skip unchanged ones), stored object bytes re-hashed to vouch for a reuse,
    // and the bytes the link reads (objects, embedded runtime + helpers; host archives of
    // vendored C are not counted).
    uint64_t modules_checked = 0;
    uint64_t object_bytes_rehashed = 0;
    uint64_t link_input_bytes = 0;
    // P2 b4: units whose plain bodies a module summary skipped (check + borrow check).
    uint64_t units_summarized = 0;
    // P2 b4 slice 2: plain bodies never lexed or parsed (lazy, their unit skipped).
    uint64_t bodies_unparsed = 0;
    // P2 b7: instance definitions the partition placed across all CGUs (= instances when each
    // has one owner CGU; more with CRUX_INTERNAL_INSTANCES=copies, one per using CGU).
    uint64_t instances_placed = 0;
    // Phase 5A: CGUs emitted via the fast non-LLVM x86_64 backend vs LLVM this build.
    uint64_t fast_cgus = 0;
    uint64_t llvm_cgus = 0;
    // Phase 8A: 1 when precompiled binary `std.cxmod` hydrated `shipped_std` units this build.
    uint64_t std_snapshot_hit = 0;
    void count_ir(const std::string& ir);
};
// The --timings report (schema 0.2): stages, counters, cache hit, LLVM mapped. P2 a0
// (additive): `total_ms` = origin to report, `untimed_ms` = total minus the top-level stages.
struct Timings {
    StageMap stages;
    Counters counters;
    bool hit = false;
    // Where `total_ms` starts: construction, or the crux driver's start (adopt_driver_origin).
    std::chrono::steady_clock::time_point origin = std::chrono::steady_clock::now();
    // cruxc under the crux driver: CRUX_INTERNAL_TIMINGS_ORIGIN=<steady ns>:<driver ms> (set
    // by the driver with --timings only) moves `origin` to the driver's start and records the
    // driver's work before the spawn as stage `driver`; the spawn itself lands in untimed_ms.
    void adopt_driver_origin();
    // The value the driver puts in CRUX_INTERNAL_TIMINGS_ORIGIN for a build started at `start`.
    static std::string driver_origin(std::chrono::steady_clock::time_point start);
    // Nested stages (summed inside a top-level one): `<parent>.<part>` plus the per-CGU codegen
    // parts. Everything else is top-level and counts against untimed_ms.
    static bool nested_stage(const std::string& name);
    // A stage measured more than once (llvm_ir / object_generation once per CGU) sums its runs.
    template <class F> auto measure(const std::string& name, F action) {
        auto before = std::chrono::steady_clock::now();
        if constexpr (std::is_void_v<decltype(action())>) {
            action();
            stages[name] +=
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - before)
                    .count();
        } else {
            auto result = action();
            stages[name] +=
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - before)
                    .count();
            return result;
        }
    }
    std::string json(bool llvm_loaded) const;
};
// Whether the configured LLVM library is mapped into this process (never loads it).
bool llvm_library_mapped();

// The build environment cruxc would compile with, read without running it: the configured LLVM
// library and linker (path, size / mtime), the toolchain environment variables, and the cruxc
// executable itself (path, size, mtime: it embeds the panic runtime and the compiler build id).
// CRUX_INTERNAL_MISSING_TOOL=llvm|linker (test-only) reports that tool missing.
struct NoopToolchain {
    std::string llvm;        // LLVM version, library path, size, mtime (D19 / D41)
    std::string environment; // fingerprint of the toolchain environment variables
    std::string linker;      // linker path + mtime; empty when missing
    std::string compiler;    // cruxc path, size, mtime; empty when unreadable
    bool llvm_missing = false, linker_missing = false;
    // The toolchain part of the input-manifest context (D66 / D71).
    std::string identity() const;
};
NoopToolchain noop_toolchain(const std::filesystem::path& compiler);

// P2 a6 (D-P2.35): an optimization level (0 / 1 / 2 / 3) as cache slots, CGU keys, input manifests
// and the link identity spell it: "-O0" / "-O1" / "-O2" / "-O3". At level 1 the A/B hook
// CRUX_INTERNAL_O1_PIPELINE (codegen/emit.cpp) is appended, so a measured recipe never reuses
// another recipe's objects or executable.
std::string opt_option(int level);
// The CRUX_INTERNAL_O1_PIPELINE text (empty = the shipped O1 recipe).
std::string o1_pipeline_override();
// P2 a7: a recipe is printable ASCII without spaces, <= 1 KiB (it reaches newline-joined
// fingerprints: cache_slot, the link identity); anything else is malformed.
bool o1_pipeline_valid(std::string_view recipe);

// The per-output cache slot (crux-cache-5) under the cache root; `option` = opt_option(level).
std::filesystem::path cache_slot(const std::string& source_path,
                                 const std::filesystem::path& destination,
                                 const std::string& option, bool trace,
                                 const std::string& sanitize = {}, const std::string& lto = {});
// Refuses a cache root / slot reached through a link (see main.cpp history: staging is emptied
// with remove_all and artifacts are renamed into the slot).
void check_cache_links(const std::filesystem::path& cache_root, const std::filesystem::path& slot);

// One cruxc build request, as cruxc would see it.
// P3.0 (frontend-crux.md D-P3.7): the frontend a build runs, from CRUX_FRONTEND when set and
// non-empty, else `cxx`. Read by cruxc (where `--frontend=` overrides it) and by the crux driver,
// whose spawned cruxc inherits the variable; values other than cxx / crux are E0005 in cruxc.
std::string frontend_from_environment();
// Phase 5A: codegen backend from CLYNX_BACKEND / CRUX_BACKEND, else `auto`.
std::string backend_from_environment();
// Phase 8B: `--dev-shared-deps` default from CLYNX_DEV_SHARED_DEPS / CRUX_DEV_SHARED_DEPS (default
// false / opt-in).
bool dev_shared_deps_from_environment();
// Whether the toolchain captured a `-shared` link line at configure time.
bool shared_link_configured();
// Unified eligibility resolver shared by `cruxc` and `crux` so `NoopRequest::dev_shared_deps`
// and link execution never diverge.
bool resolve_dev_shared_deps(std::optional<bool> cli_flag, int opt_level,
                             std::string_view library_kind, std::string_view sanitize,
                             bool no_incremental, bool verify_incremental,
                             const TargetDescription& target);

// Authenticated `<slot>/dev-deps-sidecar` metadata (MAC-protected with `cache_secret()`).
struct DevDepsSidecar {
    bool has_runtime = false;
    std::string filename;
    FileDigest digest{};
};
std::string format_dev_deps_sidecar(const Digest& secret, std::string_view filename,
                                    const FileDigest& digest);
std::string format_dev_deps_sidecar_none(const Digest& secret);
std::optional<DevDepsSidecar> parse_dev_deps_sidecar(const Digest& secret, std::string_view bytes);
// Resolves the canonical backend cache key (`fast` vs `llvm`) for a build configuration.
std::string resolve_backend_key(std::string_view backend, const std::string& option,
                                std::string_view debug, bool sanitized, std::string_view library,
                                const TargetDescription& target, bool emit_llvm = false);
struct NoopRequest {
    std::string source_path;                 // absolute, lexically normal
    std::filesystem::path module_root;       // as resolved by cruxc
    std::filesystem::path requested_output;  // absolute, lexically normal; empty = default
    std::filesystem::path cache_root;        // as passed
    std::filesystem::path timings_path;      // empty = none
    std::filesystem::path source_plan_path;  // empty = none
    const SourcePlan* source_plan = nullptr; // the plan as cruxc resolves it
    const TargetDescription* target = nullptr;
    NoopToolchain toolchain;
    // P2 a6: opt_option() of the optimization level.
    std::string option = "-O0";
    bool trace = false;
    // H1.3a (D76 rest): --debug level + --remap-path-prefix pairs (`from=to\n` each, in order).
    std::string debug = "none", remap;
    // H1.5 (D509): sanitizer set (`address`); empty = off (context + slot unchanged).
    std::string sanitize;
    // H2.4a (D581): `on` / `off` when --unsafe-checks differs from the level's default.
    std::string unsafe_checks;
    // H5.3a slice 2: a plan-less build's non-default profile / feature flags
    // (build_conditions_key); empty otherwise.
    std::string conditions;
    size_t jobs = 0; // 0 = default_workers
    // --borrow-work-scale (D53): a cached build must not skip the refusal a smaller scale gives.
    size_t borrow_work_scale = default_borrow_work_scale;
    // RF2.a2: `shared` / `static` for a --lib build (keyed through `sanitize`); empty otherwise.
    // RF2.b1: its --emit-header path (absolute, lexically normal), empty = none.
    std::string library;
    std::string header;
    // P3.0: `cxx` / `crux` (frontend_from_environment, cruxc's --frontend=); keyed when not cxx.
    std::string frontend = frontend_from_environment();
    // VG G3a/G3b (PK.2): compiled host C/C++ archives and C++ runtime flag.
    std::vector<std::string> link_archives = {};
    bool link_cpp = false;
    // R10.3: `thin` when ThinLTO is active; empty = off (existing manifests stay valid).
    std::string lto;
    // Phase 5A: resolved backend key (`fast` vs `llvm`).
    std::string backend;
    // Phase 8B: `--dev-shared-deps` (pre-linked cached dynamic dev dependencies).
    bool dev_shared_deps = false;
};
// RF2.a2 / RF2.b1: the sanitize-key part of a library build, the same in cruxc and the driver's
// in-process check: `library=<kind>`, then ` header=<path>` when a header is emitted.
std::string library_key(const std::string& kind, const std::string& header);
// The context fields hashed into InputManifest::context (D66).
std::vector<std::string> noop_context_fields(const NoopRequest& request,
                                             StatIndex* stat_index = nullptr);
// The request's input manifest file (D65).
std::filesystem::path noop_manifest_file(const NoopRequest& request);
// H1.3a: a Windows debug build's executable names `<output>.pdb` beside it; with that file gone
// the executable is not current (relink). Existence only: the PDB digest joins the executable
// record later (debt). Off / ELF (DWARF inside the executable): never missing.
bool debug_pdb_missing(const TargetDescription& target, const std::string& debug,
                       const std::filesystem::path& output);
// RF2.a2: debug_pdb_missing for an executable (`library` empty) or a DLL, which on Windows is
// also not current without its import library `<output>.lib`; a static archive has neither
// (its objects carry the debug info), so never misses one. A library's emitted `header` (RF2.b1)
// must exist too (existence only: an edited header is not rewritten by a no-op, debt).
bool library_products_missing(const TargetDescription& target, const std::string& library,
                              const std::string& header, const std::string& debug,
                              const std::filesystem::path& output);
// H1.5 (D510): a Windows ASan build's executable loads the ASan DLL from its own directory; with
// that copy gone or of another size than the configured one, the executable is not current.
bool sanitizer_runtime_missing(const TargetDescription& target, const std::string& sanitize,
                               const std::filesystem::path& output);
// HX1.7 (L312): whether the sanitize key's own set (its first part) holds `address`; library
// names, fuzz targets and other key parts never count.
bool sanitize_key_has_address(std::string_view sanitize);
// H1.5 (D508): a `--sanitize=` set spelling as cruxc takes it, normalized (`fuzzer,address` ->
// `address,fuzzer`); nullopt = not a set name. Which sets build is per target (below).
std::optional<std::string> sanitizer_set(std::string_view spelling);
// The canonical set names sanitizer_set accepts (`fuzzer,address` is an alias of the third).
const std::vector<std::string_view>& sanitizer_names();
// sanitizer_names() as "a, b, c or d" (`none` first when `with_none`; `quote` wraps each in "").
// Every bad-spelling message (E0005, PKG0001) is built from it.
std::string sanitizer_choices(bool with_none, bool quote);
// H1.5 slice 5c: the sets this compiler builds for `target` (capabilities `sanitizers`; any other
// parsed set is E0816): `address` where the ASan link line was captured (Windows also needs the
// DLL, D510; Linux links the static runtime, D512).
std::vector<std::string> buildable_sanitizers(const TargetDescription& target);
// The capabilities `sanitizers` value: a JSON array of buildable_sanitizers(target).
std::string sanitizers_json(const TargetDescription& target);
// P2 b8 kill switch (TOOLCHAIN.md "Incremental builds"): CRUX_NO_INCREMENTAL set to anything but
// "" or "0" makes every build clean-equivalent, like `--no-incremental`: no input-manifest no-op,
// no module-summary or CGU-manifest reads (records are still written, as a clean build would).
bool incremental_disabled_by_environment();
// Fault-injection environments, the kill switch and a missing LLVM / linker disable the fast
// path (D68).
bool noop_allowed(const NoopRequest& request);

struct NoopHit {
    std::filesystem::path output;
    uint64_t cgus = 0;
};
// The hit check, measured as stage `input_manifest`: context, recorded sources (size + keyed
// digest), replayed probes, then the executable and CGU manifest under the output lock. Any
// difference or exception is a miss (nullopt). `secret` and `entry_read` keep what was read for
// the slow path. On a hit `timings` holds the hit's counters, `hit` and stage.
std::optional<NoopHit> check_noop(const NoopRequest& request, Timings& timings,
                                  std::optional<Digest>& secret,
                                  std::optional<BoundedRead>& entry_read,
                                  std::string* explain = nullptr);
// What cruxc prints for a hit (stdout, stderr): the build report and, in human mode, "Built".
std::pair<std::string, std::string> noop_hit_report(const NoopRequest& request, bool json,
                                                    const std::string& target,
                                                    const std::filesystem::path& output);
} // namespace crux
