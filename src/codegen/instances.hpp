// R4c c4 (D116, D117): generic fn instances, placed into the CGUs that use them.
#pragma once

#include "codegen/cgu.hpp"

namespace crux {
// Clones + substitutes every instance the CGUs' functions reach, appends each to every CGU that
// uses it (after the CGU's own functions), records the CGU's providing units and marks the
// non-generic functions of units declaring generics as exported (D116). Diagnostics: E0002 when
// instantiation nests past the type nesting limit (polymorphic recursion, D117).
void place_instances(const Program& program, Partition& result);
} // namespace crux
