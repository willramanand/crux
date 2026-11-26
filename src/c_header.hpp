#pragma once

// RF2.b1 (library-output.md "C header emit", D-C382): the C11 header of a `--lib` build's exported
// API, generated from the checked program, never hand-kept. One prototype per `export C fn`; every
// `c struct` / `c union` / `c enum` / distinct / `Simd` type an exported signature reaches, laid
// out by the layout engine (record_layout) and pinned by `_Static_assert`s on size, alignment and
// field offsets, so a C compiler that disagrees with Crux fails the host build; other records
// reached only through a pointer become opaque handles. Deterministic bytes, LF line ends.

#include "crux.hpp"

#include <string>

namespace crux {

struct CHeaderOptions {
    // The header's file name (`cmath.h`): the include guard and macro prefix derive from it.
    std::string file_name;
    // A Windows DLL: prototypes are `__declspec(dllimport)` (`<PREFIX>_API`).
    bool dll_import = false;
};
// The header text. A signature the header cannot spell fails with E0614 at the export (bitfield
// or packed records, a non-C calling convention, two types with one C name, ...).
std::string c_header(const Program& program, const CHeaderOptions& options);

} // namespace crux
