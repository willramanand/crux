// The IR sink equivalence check (fast-builds-p1b D22): does the module an LlvmSink built say
// what the TextSink text says? Both sides run `instsimplify` (the IRBuilder folds constants, the
// text does not), print, and compare as sorted entities.
#pragma once

#include "codegen/llvm_api.hpp"

#include <string>

namespace crux {
// "" when `text` (TextSink output) and `built` (an LlvmSink module, names kept) agree, else
// "mismatch in <entity>: text '<line>' vs llvm '<line>'" for the first entity that differs
// (`@f`, `@g`, `%T`, or the whole line). `built` is cloned, never changed. `text` is parsed in its
// own context with names kept. Normalised: `; ModuleID`, `source_filename`, comment and blank
// lines dropped; each `#N` attribute group inlined at its use; entities (a whole `define`
// block, or one line) sorted.
std::string sink_mismatch(const LlvmApi& api, const std::string& text, LLVMModuleRef built);
} // namespace crux
