// The IR sink equivalence check (fast-builds-p1b D22): does the module an LlvmSink built say
// what the TextSink text says? Both sides run `instsimplify` (the IRBuilder folds constants, the
// text does not), print, and compare as sorted entities.
#pragma once

#include "codegen/llvm_api.hpp"
#include "crux.hpp"

#include <string>

namespace crux {
// "" when `text` (TextSink output) and `built` (an LlvmSink module, names kept) agree, else
// "mismatch in <entity>: text '<line>' vs llvm '<line>'" for the first entity that differs
// (`@f`, `@g`, `%T`, or the whole line). `built` is cloned, never changed. `text` is parsed in its
// own context with names kept. Normalised: `; ModuleID`, `source_filename`, comment and blank
// lines dropped; each `#N` attribute group inlined at its use; entities (a whole `define`
// block, or one line) sorted.
std::string sink_mismatch(const LlvmApi& api, const std::string& text, LLVMModuleRef built);
// The driver's sink check (CRUX_INTERNAL_SINK_CHECK=1, 10b; per CGU since P1c 12a): lowers CGU
// `cgu` of `partition` again through an LlvmSink (names kept, a context of its own, freed on
// every path) and compares it with `text`, the TextSink output for the same CGU and options. ""
// or the sink_mismatch message.
std::string check_sinks(const Program& program, const Partition& partition, size_t cgu,
                        const LoweringOptions& options, const std::string& text);
// A mismatch the audit already knows (fast-builds-p1b-capi-audit.md), named so a report never
// reads as a new class: "W1b (constant GEP on a global)" when the text side folded a GEP on a
// global to an `i8` offset the built side keeps as a typed GEP; else "".
std::string known_sink_difference(const std::string& mismatch);
} // namespace crux
