// Codegen units (fast-builds P1c step 12a, D33): the slices of a program lowered, verified and
// emitted as one LLVM module and one object each. A CGU is one module (unit) of the program, at O0
// and (P2 a3, D-P2.30) at O2; CRUX_INTERNAL_O2_CGUS=whole keeps the old whole-program O2 CGU.
// Lowering (src/lowering) reads these records; partition() lives with the driver's codegen.
#pragma once

#include "arena.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace crux {
struct Program;
struct Function;
struct Constant;
struct GlobalDeclaration;
struct ReachabilityOptions;
struct SummaryReachMap;

// Phase 3A: deterministic per-CGU clone budget & callee-size thresholds for O2 `cross_unit_inline`.
// Prevents quadratic IR copy fanout across large multi-module `-O2` builds while preserving small
// helper inlining, stdlib iterator fusion, and explicit `inline` hints.
// G0.3 A2 (xpkg-inline.md §4.3, fair budget): a callee of at most tiny_callee_max_bytes is never
// counted nor refused by the per-CGU caps (a 72 B SipHash `rotl` behind them ran 8.9x slower), and
// explicit-`inline` copies draw from their own pool, so they cannot starve the plain ones.
// G0.3 A3 (§4.1 origin class): a callee's unit is std, a dependency (any package but the root,
// path deps included: C1) or the root package (units[0]'s). Each class has its own thresholds.
// The dependency budget is parked at the root one: the std 700 B / depth 6 for dependencies cost
// veyl hello_crux +8.7% IR / +16% obj CPU vs base (§10); a hot dep fn takes `inline` instead.
enum class CopyOrigin : uint8_t { std, dep, root };
struct CrossUnitInlineBudget {
    size_t std_callee_max_bytes = 700;       // stdlib small helper threshold (Map.find, SipHash13)
    size_t dep_callee_max_bytes = 192;       // dependency threshold (parked = root, see above)
    size_t root_callee_max_bytes = 192;      // root-package small leaf helper threshold
    size_t explicit_inline_max_bytes = 4096; // cap on huge explicit `inline fn` cross-unit copies
    size_t tiny_callee_max_bytes = 96;       // exempt from every per-CGU cap below (C3: 128 cost
                                             // veyl +9.5% IR, 96 +4.7%)
    size_t max_clones_per_cgu = 64;          // max plain optional cross-unit copies per CGU
    size_t max_bytes_per_cgu = 16384;        // max total plain optional copy source bytes per CGU
    size_t hot_max_clones_per_cgu = 128;     // own pool: explicit-`inline` copies per CGU
    size_t hot_max_bytes_per_cgu = 32768;    // own pool: explicit-`inline` source bytes per CGU
    size_t std_max_depth = 6;                // transitive copy depth into stdlib
    size_t dep_max_depth = 3;                // transitive copy depth into dependencies
    size_t root_max_depth = 3;               // transitive copy depth into root-package modules
    constexpr size_t callee_max_bytes(CopyOrigin origin) const noexcept {
        return origin == CopyOrigin::std   ? std_callee_max_bytes
               : origin == CopyOrigin::dep ? dep_callee_max_bytes
                                           : root_callee_max_bytes;
    }
    constexpr size_t max_depth(CopyOrigin origin) const noexcept {
        return origin == CopyOrigin::std   ? std_max_depth
               : origin == CopyOrigin::dep ? dep_max_depth
                                           : root_max_depth;
    }
};
inline constexpr CrossUnitInlineBudget cross_unit_inline_budget() noexcept {
    return CrossUnitInlineBudget{};
}
size_t function_source_bytes(const Function& f);

// One function of a CGU and the unit (program.units index) that declares it.
struct CguFunction {
    size_t unit;
    const Function* function;
};
struct Cgu {
    // The unit the CGU lowers (0 for the whole-program CGU).
    size_t unit = 0;
    // D36: a unit over 64 KB of source splits into `buckets` CGUs (this one is number `bucket`;
    // empty buckets are dropped, so the numbers may skip). All its functions are `external hidden`.
    size_t bucket = 0, buckets = 1;
    // Holds the entry point and the IR fault hooks: the whole-program CGU, else the first CGU of
    // unit 0.
    bool entry = false;
    // Every function of the program in one module (O2, D33): everything stays `internal`, as
    // before CGUs existed. Otherwise functions other CGUs call are `external hidden` (D34).
    bool whole_program = false;
    // H4.3: this CGU defines the statics of `unit` (its first kept CGU; the whole-program CGU
    // defines every unit's).
    bool statics = false;
    // P2 b7 (D-P2.49): an instance shard, the one owner of the program's generic instances whose
    // link-name hash lands in bucket `bucket` of `buckets`, sorted by link name; `unit` = the
    // lowest unit declaring one of them. Only instances; every other CGU declares the ones it
    // calls.
    bool instances = false;
    // Phase 7B: a canonical pure-`shipped_std` generic instance shard (all declaring units,
    // provider units, callee units, and transitively referenced nominal types belong strictly to
    // `shipped_std` or built-in primitives). Eligible for global `CLYNX_STD_CACHE` sharing across
    // unrelated projects; its cache key is independent of shard ordinal / total shard count.
    bool std_instances = false;
    // The functions this CGU defines, in program.order and declaration order, then the generic
    // instances it uses (R4c c4, D116).
    std::vector<CguFunction> fns;
    // D116: the other units whose generic bodies (or the functions those call) this CGU's
    // instances clone (sorted, unique).
    std::vector<size_t> providers;
    // Phase 3A: specific generic template functions (declaring unit, template Function*) whose
    // bodies this CGU's instances depend on (sorted by (unit, link_name), unique).
    std::vector<std::pair<size_t, const Function*>> generic_providers;
    // PF1.a (P-008): the nominal type names (sorted, unique) the instances' type arguments
    // mention; the key folds each one's transitive layout (build_cache.cpp layout_text).
    std::vector<std::string> layout_types;
};
// A program's CGUs in build order, plus the program-wide indexes lowering resolves references
// into other CGUs through (a call declares the callee's signature, an imported constant is
// copied). Built once per build; the indexes point into `program`, which must outlive them.
// The implicit move is noexcept while MSVC's unordered_map move may allocate (a sentinel node).
// NOLINTNEXTLINE(bugprone-exception-escape)
struct Partition {
    // Declared FIRST so reverse member destruction frees ASTs BEFORE releasing arenas.
    std::shared_ptr<AstArena> arena;
    std::vector<std::shared_ptr<AstArena>> retained_arenas;
    std::vector<Cgu> cgus;
    std::unordered_map<std::string_view, const Function*> functions;
    std::unordered_map<std::string_view, const Constant*> constants;
    // R6a.7 slice 4: `extern C let / var` by C symbol, declared external on first use.
    std::unordered_map<std::string_view, const GlobalDeclaration*> foreign_globals;
    // H4.3: `static` items by global name. The first CGU of the defining unit (`Cgu::statics`)
    // defines one; every other CGU declares it external hidden on first use.
    std::unordered_map<std::string_view, const GlobalDeclaration*> statics;
    // R4c c4 (D116): the monomorphized instances (owned here; CGUs point into them) and the unit
    // declaring each one's generic fn.
    std::vector<std::unique_ptr<Function>> instances;
    std::vector<size_t> instance_units;
    // UA.2: expanded non-generic functions containing `const for` (CGUs point into them).
    std::vector<std::unique_ptr<Function>> expanded_functions;
    std::vector<size_t> expanded_units;
    // P2 b7 (D-P2.49): each instance is defined once, in its instance shard CGU (`hidden`),
    // instead of a `linkonce_odr` copy in every CGU using it. Set by partition() for per-unit
    // CGUs (`O0`, `O1`, and `O2` per-module); never for the whole-program CGU. A/B hook:
    // CRUX_INTERNAL_INSTANCES=copies.
    bool instances_owned = false;
    // P2 b7: instance definitions placed across all CGUs (copies count once per CGU).
    size_t instances_placed = 0;
    // Non-generic functions of units declaring a generic fn: `hidden`, since an instance placed
    // in another CGU may call them (D116).
    std::unordered_set<const Function*> exported;
    // P2 a3 (D-P2.30): O2 per-module CGUs. A call into another unit lowers a small callee's body
    // as an `internal` copy beside it (cross-module inlining without one whole-program CGU), and
    // with it every private function that body reaches (lowering/module.cpp import_body).
    bool cross_unit_inline = false;
    CrossUnitInlineBudget cross_unit_budget = cross_unit_inline_budget();
    // With cross_unit_inline: the unit (program.units index) declaring each non-generic function
    // and instance, and each unit's bucket count (D36).
    std::unordered_map<const Function*, size_t> function_units;
    std::vector<size_t> unit_buckets;
    // G0.3 A3: per unit, the copy class of its functions (CopyOrigin).
    std::vector<CopyOrigin> unit_origins;
    // P2 a4: per instance (index of `instances`) the nominal types its type arguments name
    // (PF1.a layout roots; build_cache.cpp copy_key keys an imported instance on their layout),
    // and with cross_unit_inline each instance's index.
    std::vector<std::vector<std::string>> instance_layout_types;
    std::unordered_map<const Function*, size_t> instance_indices;
    // Phase 2: whether whole-program reachability pruning was applied when partitioning.
    bool reachability_pruned = false;
    // Phase 7B: precomputed set of nominal struct/enum names that live in memory (shared read-only
    // by every CGU's lowering Backend instead of rebuilding per CGU).
    std::unordered_set<std::string_view> memory_names;
};
// D33 / D-P2.30: O0, O1, and O2 (default `O2Cgus::module`) -> one CGU per live unit, in
// program.order (or per bucket of a unit over 64 KB, D36); order = (program.order position,
// bucket). Dead units (with 0 reachable non-generic functions and 0 reachable statics, except unit
// 0) emit 0 CGUs when reachability pruning is active; live summary-eligible units retain all their
// non-generic functions/statics stably so module summaries and CGU keys stay caller-independent.
Partition partition(const Program& program, int opt_level);
Partition partition(const Program& program, int opt_level, const ReachabilityOptions& reach_opts,
                    const SummaryReachMap* summary_reach = nullptr);
// Whether `f`'s own unit CGU (of `buckets` buckets) defines it `hidden` (other CGUs may call it)
// rather than `internal`.
bool cgu_visible(const Partition& partition, const Function& f, size_t buckets);
// P2 a3 / a4 (D-P2.30): with cross_unit_inline, the unit whose body a CGU calling `f` from
// another unit lowers as its own copy (lowering/module.cpp import_body): an instance no own
// function placed, a private function reached from a copy, or a small (<= 1 KB source or
// `inline`, not `noinline`) copyable one. Nothing = a call to the external symbol. The build
// cache keys each CGU on these answers (build_cache.hpp copy_key), so this is the one place
// that decides.
std::optional<size_t> copied_from(const Partition& partition, const Function& f);
// P2 a3 (D-P2.30): the O2 CGU strategy. `module` (default) = the O0 CGUs, each optimized alone
// on the codegen pool; `whole` = one whole-program CGU (D33 / D55: cross-module inlining, serial).
// A/B hook: CRUX_INTERNAL_O2_CGUS=whole. The build cache keys the name (o2_cgus_name).
enum class O2Cgus { whole, module };
O2Cgus o2_cgus();
const char* o2_cgus_name(O2Cgus strategy);
// P2 b7 (D-P2.49): instance placement. `owned` (default) = one owner CGU per instance; `copies`
// = the R4c c4 copy in every using CGU (A/B hook CRUX_INTERNAL_INSTANCES=copies, read once).
enum class InstancePlacement { owned, copies };
InstancePlacement instance_placement();
} // namespace crux
