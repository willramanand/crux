#pragma once
// Systems hover (R3d.4, D262): layout, folded constants, `@target` state, `new` allocation sizes,
// all for the configured target only.
#include "documents.hpp"

#include <string_view>

namespace crux::lsp {
// The markdown block under the declaration `found` names: size / align / field offsets /
// padding for a structure, size / align for an enumeration, the folded value of a constant, the
// `@target` conditions an active item carries. Empty when there is nothing to add.
std::string systems_block(const Analysis& analysis, const SymbolReference& found);
// `new T`: the heap bytes the allocation owns, for the structure / enumeration `type` names,
// shown as `spelled` (the path as written, `mod::T`; empty -> the declared name).
std::string new_allocation(const Analysis& analysis, const SymbolReference& type,
                           std::string_view spelled = {});
} // namespace crux::lsp
