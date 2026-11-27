// Codegen units (fast-builds P1c step 12a, D33): the slices of a program lowered, verified and
// emitted as one LLVM module and one object each. A CGU is one module (unit) of the program, at O0
// and (P2 a3, D-P2.30) at O2; CRUX_INTERNAL_O2_CGUS=whole keeps the old whole-program O2 CGU.
// Lowering (src/lowering) reads these records; partition() lives with the driver's codegen.
#pragma once

#include <cstddef>
#include <memory>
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
    // The functions this CGU defines, in program.order and declaration order, then the generic
    // instances it uses (R4c c4, D116).
    std::vector<CguFunction> fns;
    // D116: the other units whose generic bodies (or the functions those call) this CGU's
    // instances clone; the CGU's cache key folds each one's source (sorted, unique).
    std::vector<size_t> providers;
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
    // Non-generic functions of units declaring a generic fn: `hidden`, since an instance placed
    // in another CGU may call them (D116).
    std::unordered_set<const Function*> exported;
    // P2 a3 (D-P2.30): O2 per-module CGUs. A call into another unit lowers a small callee's body
    // as an `internal` copy beside it (cross-module inlining without one whole-program CGU), and
    // with it every private function that body reaches (lowering/module.cpp import_body).
    bool cross_unit_inline = false;
    // With cross_unit_inline: the unit (program.units index) declaring each non-generic function
    // and instance, and each unit's bucket count (D36).
    std::unordered_map<const Function*, size_t> function_units;
    std::vector<size_t> unit_buckets;
};
// D33 / D-P2.30: O0 and O2 (default `O2Cgus::module`) -> one CGU per unit, in program.order (a
// unit without functions still gets one, so the CGU count is the module count), or per bucket of a
// unit over 64 KB (D36); order = (program.order position, bucket). `optimize` with
// `O2Cgus::whole` -> one whole-program CGU.
Partition partition(const Program& program, bool optimize);
// P2 a3 (D-P2.30): the O2 CGU strategy. `module` (default) = the O0 CGUs, each optimized alone
// on the codegen pool; `whole` = one whole-program CGU (D33 / D55: cross-module inlining, serial).
// A/B hook: CRUX_INTERNAL_O2_CGUS=whole. The build cache keys the name (o2_cgus_name).
enum class O2Cgus { whole, module };
O2Cgus o2_cgus();
const char* o2_cgus_name(O2Cgus strategy);
} // namespace crux
