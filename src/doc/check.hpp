#pragma once
// Doc checks (docs/architecture/crux-doc.md "Checks", "Tags"): tag names vs signatures and missing
// docs on `pub` items, run by `cruxc check --doc-check` after the program checks (D309).

#include "crux.hpp"

#include <vector>

namespace crux::doc {

// Attaches `///` blocks (re-lexing each unit with trivia) and checks them for every unit of the
// entry package (program.units[0]'s). Codes: W0700 W0701 E0702 W0703 E0704 E0705 W0706 W0707 W0709;
// in `std` / `std::*` modules W0700 -> E0700 and W0707 -> E0707 (D331).
// A code starting with `W` is a warning, `E` an error; each carries its location.
std::vector<Diagnostic> check_docs(Program& program);

} // namespace crux::doc
