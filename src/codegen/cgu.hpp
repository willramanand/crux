// Codegen units (fast-builds P1c step 12a, D33): the slices of a program lowered, verified and
// emitted as one LLVM module and one object each. At O0 a CGU is one module (unit) of the program;
// at O2 the whole program stays one CGU, so cross-module inlining and the kernels keep their shape.
// Lowering (src/lowering) reads these records; partition() lives with the driver's codegen.
#pragma once

#include <cstddef>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace crux {
struct Program;
struct Function;
struct Constant;

// One function of a CGU and the unit (program.units index) that declares it.
struct CguFunction {
    size_t unit;
    const Function* function;
};
struct Cgu {
    // The unit the CGU lowers (0 for the whole-program CGU).
    size_t unit = 0;
    // Step 12b splits a large unit into `buckets` CGUs; 12a always makes one.
    size_t bucket = 0, buckets = 1;
    // Every function of the program in one module (O2, D33): everything stays `internal`, as
    // before CGUs existed. Otherwise functions other CGUs call are `external hidden` (D34).
    bool whole_program = false;
    // The functions this CGU defines, in program.order and declaration order.
    std::vector<CguFunction> fns;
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
};
// D33: `optimize` (O2) -> one whole-program CGU; O0 -> one CGU per unit, in program.order (a unit
// without functions still gets one, so the CGU count is the module count).
Partition partition(const Program& program, bool optimize);
} // namespace crux
