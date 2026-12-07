// Phase 2: whole-program conservative reachability analysis before CGU partitioning & codegen.
#pragma once

#include "crux.hpp"
#include "hash.hpp"

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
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
    std::string fuzz_target;
    bool disabled = false;
};

// Direct outgoing reachability edges of one checked plain function, persisted in `summaries.reach`
// so a later build that skips lexing/parsing this body via module summaries still computes the
// exact same reachability closure.
struct SummaryFunctionReach {
    std::string link_name;
    std::vector<std::string> callees;
    std::vector<std::string> nominal_types;
};

struct SummaryReachMap {
    // Keyed by raw predict digest bytes -> function link_name -> SummaryFunctionReach.
    std::unordered_map<std::string, std::unordered_map<std::string, SummaryFunctionReach>> units;
};

// Reads and MAC-verifies `<cache>/summaries.reach`; returns nullopt if missing, unreadable, or
// malformed/unauthenticated.
std::optional<SummaryReachMap> read_summary_reach(const Digest& secret,
                                                  const std::filesystem::path& file,
                                                  size_t max_bytes);

// Formats and MAC-signs `summaries.reach` for every non-tainted unit of `program`.
std::string format_summary_reach(const Digest& secret, const Program& program,
                                 const Partition& partition, const BodySummaries& summaries,
                                 const SummaryReachMap* previous);

struct Reachability {
    bool pruned = false;
    std::unordered_set<const Function*> reachable_functions;
    std::unordered_set<const GlobalDeclaration*> reachable_statics;
    std::unordered_set<std::string> reachable_generic_destructors;
    std::vector<bool> unit_live;
    std::unordered_map<const Function*, const Function*> expanded_non_generic;
};

struct ReachabilityExpander {
    std::function<const Function*(const Function&, size_t unit)> expand_concrete;
    std::function<void(const std::shared_ptr<const InstanceCall>&, Span, size_t unit)> instantiate;
};

bool reachability_enabled(const ReachabilityOptions& opts);

// Computes the conservative whole-program reachability closure over `program`, driving demand-driven
// `const for` expansion and generic monomorphization through `expander`.
Reachability compute_reachability(const Program& program, Partition& partition,
                                  const ReachabilityOptions& opts,
                                  const ReachabilityExpander& expander,
                                  const SummaryReachMap* summary_reach = nullptr);

// Extracts direct outgoing reachability targets from a checked function (used for `summaries.reach`
// and per-CGU destructor root discovery).
SummaryFunctionReach extract_function_reach(const Program& program, const Partition& partition,
                                            const Function& f);
} // namespace crux
