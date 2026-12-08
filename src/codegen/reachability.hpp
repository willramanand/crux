// Phase 2: whole-program conservative reachability analysis before CGU partitioning & codegen.
//
// Demand-driven monomorphization contract (`crux check` vs `crux build`):
// - `crux check` type-checks and borrow-checks generic definitions parametrically (and direct
//   concrete calls such as `resolve_table<T>`) without instantiating generic function bodies.
// - `crux build` instantiates and checks only generic function instances, `const for` expansions,
//   and generic destructors reachable from the live program roots (and retained live summary-
//   eligible units). Dead/unreachable generic wrapper calls or polymorphic generic-function
//   recursions are therefore accepted consistently by both `crux check` and `crux build`, while
//   live invalid instantiations (`E0872`, `E0002`, D115 recheck) fail `crux build`.
#pragma once

#include "crux.hpp"
#include "hash.hpp"

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace crux {
struct Partition;
struct BodySummaries;

struct ReachabilityOptions {
    bool is_exec = true;
    bool library = false;
    bool test_build = false;
    bool bench_build = false;
    bool whole_program = false;
    std::string fuzz_target;
    // Safe default: callers (e.g. `main.cpp` build/run, NOT `--emit-obj` or panic gate) explicitly
    // opt in (`disabled = false`).
    bool disabled = true;
};

// Direct outgoing reachability edges of one checked plain function, persisted in `summaries.reach`
// so a later build that skips lexing/parsing this body via module summaries still computes the
// exact same reachability closure.
struct SummaryFunctionReach {
    std::string link_name;
    std::vector<std::string> callees;
    std::vector<std::string> nominal_types;
};

// NOLINTNEXTLINE(bugprone-exception-escape): std::unordered_map move allocates on MSVC
struct SummaryReachMap {
    // Keyed by raw predict digest bytes -> function link_name -> SummaryFunctionReach.
    std::unordered_map<std::string, std::unordered_map<std::string, SummaryFunctionReach>> units;
};

// Verifies MAC/size bounds and parses a `summaries.reach` payload; returns nullopt if malformed.
std::optional<SummaryReachMap> parse_summary_reach(const Digest& secret, std::string_view bytes,
                                                   size_t max_bytes);

// Reads and MAC-verifies `<cache>/summaries.reach`; returns nullopt if missing, unreadable, or
// malformed/unauthenticated.
std::optional<SummaryReachMap>
read_summary_reach(const Digest& secret, const std::filesystem::path& file, size_t max_bytes);

// Formats and MAC-signs `summaries.reach` for every non-tainted unit of `program`.
std::string format_summary_reach(const Digest& secret, const Program& program,
                                 const BodySummaries& summaries, const SummaryReachMap* previous);

// NOLINTNEXTLINE(bugprone-exception-escape): unordered_set move allocates on MSVC
struct Reachability {
    bool pruned = false;
    std::unordered_set<const Function*> reachable_functions;
    std::unordered_set<const GlobalDeclaration*> reachable_statics;
    std::unordered_set<std::string> reachable_generic_destructors;
    std::unordered_map<const Function*, const Function*> expanded_non_generic;
};

struct ReachabilityExpander {
    std::function<const Function*(const Function&, size_t unit)> expand_concrete;
    std::function<void(const std::shared_ptr<const InstanceCall>&, Span, size_t unit)> instantiate;
};

bool reachability_enabled(const ReachabilityOptions& opts);

bool type_mentions_any_parameter(const Type& t);

// Single O(nodes) pass collecting concrete nominal type names (`std::string_view` referencing
// `TypeName::str()`, no copy) from subtrees that contain no type parameters.
void collect_concrete_nominals(const Type& t, const std::function<void(std::string_view)>& on_name);

// Shared AST walk visiting every reachable expression and embedded type annotation (including
// match patterns, guard expressions, drop paths, and `const for` metadata).
void walk_reach_expr(const Expr& e, const std::function<void(const Expr&)>& on_expr,
                     const std::function<void(const Type&)>& on_type);
void walk_reach_stmt(const Stmt& s, const std::function<void(const Expr&)>& on_expr,
                     const std::function<void(const Type&)>& on_type);

// Computes the conservative whole-program reachability closure over `program`, driving
// demand-driven `const for` expansion and generic monomorphization through `expander`.
Reachability compute_reachability(const Program& program, Partition& partition,
                                  const ReachabilityOptions& opts,
                                  const ReachabilityExpander& expander,
                                  const SummaryReachMap* summary_reach = nullptr);

// Extracts direct outgoing reachability targets from a checked function (used for
// `summaries.reach`).
SummaryFunctionReach extract_function_reach(const Program& program, const Function& f);
} // namespace crux
