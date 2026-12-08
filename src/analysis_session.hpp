#pragma once
// Editor root recheck (editor-tooling-r3.md R3c.2, D241-D244): a document edit re-checks only the
// open document's unit (units[0]) of its previous analysis's program; every unit it imports stays
// loaded and checked. The rules here decide when that equals a full analysis; any doubt runs the
// full analysis instead, with the reason recorded.
#include "crux.hpp"

#include <filesystem>

namespace crux {
// Where one loaded unit's text came from, for the next edit's reuse check: an open document
// (compared by text then) or a disk file, stamped (size, write time) around the loader's read
// (Unit::disk_stamp).
struct UnitOrigin {
    std::string path;
    bool stamped = false;
    uintmax_t size = 0;
    std::filesystem::file_time_type time{};
};
// Origins of every unit but units[0] (index i - 1 for units[i]).
std::vector<UnitOrigin> unit_origins(const Program& program, const SourceProvider& sources);

// Why `program` (a finished analysis) cannot serve as the base of a root recheck, independent of
// the new root text; empty when it can. Its phases must have run to the end over every unit
// once (the caller records that: Program::phases_complete right after the full check, kept
// through an interrupted recheck, which forget_root_checking undoes), no unit but the root may
// hold a diagnostic, every file-system probe the loader made must answer
// the same now (as the loader asks it, open documents included), and every imported unit's text
// must be what the loader would read now. `trust_disk` (editor-r3d.md D272): the caller knows
// no file changed on disk and the set of open documents is the same since `program`'s disk view
// was last checked; the file-system probes and disk stamps are skipped then (open documents'
// texts are still compared).
std::string base_blocker(const Program& program, const std::vector<UnitOrigin>& origins,
                         const SourceProvider& sources, bool trust_disk = false);

// Why the new root `module` (parsed and target-selected, the loader's input) cannot replace
// units[0] of `program`; empty when it can: the same module identity under `plan`, the same
// imports in the same order (all the loader decides from the root text), no new declaration
// name an import alias takes, and budgets a full check of the new program would not exceed
// sooner. `root_bytes`: the new root text's size.
std::string root_blocker(const Program& program, const Module& module, const SourcePlan* plan,
                         size_t root_bytes);

// What the loader's constructor does to the entry module after analyze() selected it: the second
// target selection (into the unit's inactive spans) and the package prefix on the module name.
void prepare_root(Source& source, Module& module, const SourcePlan* plan,
                  const TargetDescription& target, std::vector<Span>& inactive_spans);
void prepare_root(Source& source, Module& module, const SourcePlan* plan, const BuildConfig& build,
                  std::vector<Span>& inactive_spans);

// Replaces units[0] by the new root (after forget_root_checking): its source, module and
// inactive spans; the import bookkeeping the loader derived from it stays (root_blocker proved
// it equal) with its spans moved to the new text.
void install_root(Program& program, Source& source, Module module, std::vector<Span> inactive);
} // namespace crux
