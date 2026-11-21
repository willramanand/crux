#pragma once
#include "crux.hpp"

#include <string>
#include <string_view>

namespace crux {
// H1.3b (D500): the natvis a Windows debug link embeds in its PDB. `fixed` is the shipped
// runtime/debug/crux.natvis (views, optionals, results: template-shaped names one wildcard
// entry matches); each payload enum of `program` gets its own entry (shown as its active
// variant only) at the file's `<!-- crux:enums -->` marker. Names are XML-escaped.
std::string natvis_for(const Program& program, std::string_view fixed);
} // namespace crux
