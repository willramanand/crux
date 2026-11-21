#pragma once

// Loop forest, dominators, versions and sparse liveness over the a3 CFG (borrow-sparse.md sp3,
// D173 / D175 / D155). One linear point order: blocks laid out so every natural loop is
// contiguous, each block = one entry point + one point per instruction ("live at point p" = live
// after instruction p, the set the old AST records held). Liveness per symbol is a list of point
// intervals; each edge where a symbol dies gets a death entry at the first record point of the
// edge's target, so a prune there visits the dying symbols only, not every live holder.

#include "borrow_cfg.hpp"

#include <cstdint>
#include <unordered_map>
#include <vector>

namespace crux::borrow_ssa {

using Charge = void (*)(uint64_t);
constexpr uint32_t none = UINT32_MAX;

struct Work {
    uint64_t blocks = 0, instructions = 0, loops = 0, points = 0, visits = 0, transfers = 0,
             intervals = 0, deaths = 0, versions = 0, phis = 0, uses = 0;
};

class Liveness {
  public:
    // Iterative throughout (no recursion over nesting); every table is O(graph) and charged.
    // Throws std::logic_error (E9000) on an irreducible loop, which the builder cannot make.
    Liveness(const borrow_cfg::Graph& graph, Charge charge);

    bool live(int symbol, uint32_t point) const;
    // Record points (none when the node records nothing).
    uint32_t after(const Expr* e) const {
        return lookup(expr_points, e);
    }
    uint32_t before(const Stmt* st) const {
        return lookup(before_points, st);
    }
    uint32_t after(const Stmt* st) const {
        return lookup(after_points, st);
    }
    uint32_t arm(const MatchArm* arm) const {
        return lookup(arm_points, arm);
    }
    // Calls f(symbol) for each death candidate at `point`: every symbol live at the end of a
    // branching block and dead at `point`, the first record point of that branch's target
    // (edge deaths, D155). Symbols live through a whole loop come from the loop's list, so a
    // few candidates are still live at `point`: f checks live() (each candidate = one unit).
    template <class F> void for_each_death(uint32_t point, F&& f) const {
        if (point == none || point + 1 >= death_start.size()) {
            return;
        }
        for (uint32_t i = death_start[point]; i < death_start[point + 1]; ++i) {
            f(death_symbols[i]);
        }
        for (uint32_t i = exit_start[point]; i < exit_start[point + 1]; ++i) {
            const auto h = static_cast<uint32_t>(exit_loops[i]);
            for (uint32_t k = full_start[h]; k < full_start[h + 1]; ++k) {
                f(full_symbols[k]);
            }
        }
    }
    // Test hook only: the number of live symbols per point (O(points + intervals)).
    std::vector<uint32_t> live_counts() const;
    // Test hook only: every edge death is a candidate at its record point, explicit candidates
    // are dead there, and the SSA invariants hold (each use's version dominates it, phi operands
    // dominate their edges, phis only where the symbol is live); throws std::logic_error.
    void check() const;
    // Record sites in block order (the AST node each one wrote; the last write wins).
    template <class F> void for_each_site(F&& f) const {
        for (const auto& [e, point] : expr_points) {
            f(&e->live_after, point);
        }
        for (const auto& [st, point] : before_points) {
            f(&st->live_before, point);
        }
        for (const auto& [st, point] : after_points) {
            f(&st->live_after, point);
        }
        for (const auto& [arm, point] : arm_points) {
            f(&arm->live_before, point);
        }
    }

    Work work;

  private:
    struct Interval {
        uint32_t first, last; // inclusive
    };
    struct Version {
        uint32_t symbol; // dense index
        uint32_t block;  // def block (phi: the join)
        uint32_t point;  // def point (phi: the block's entry point)
        bool phi = false;
        std::vector<uint32_t> operands; // phi: per predecessor, version or none
    };
    struct Use {
        uint32_t symbol, block, point, version;
    };
    template <class Map, class Key> static uint32_t lookup(const Map& map, Key key) {
        auto found = map.find(key);
        return found == map.end() ? none : found->second;
    }
    uint32_t symbol_index(int symbol) const;
    bool live_index(uint32_t index, uint32_t point) const;
    bool dominates(uint32_t a, uint32_t b) const;

    const borrow_cfg::Graph& graph;
    std::unordered_map<int, uint32_t> symbols; // symbol -> dense index
    std::vector<int> symbol_ids;               // dense index -> symbol
    std::vector<uint32_t> interval_start;      // per index, into intervals (+1 sentinel)
    std::vector<Interval> intervals;
    std::vector<uint32_t> death_start; // per point (+1 sentinel), into death_symbols
    std::vector<int> death_symbols;
    std::vector<uint32_t> exit_start; // per point, into exit_loops (loop heads exiting there)
    std::vector<int> exit_loops;
    std::vector<uint32_t> full_start;   // per block (loop heads used), into full_symbols
    std::vector<int> full_symbols;      // symbols live through the whole loop
    std::vector<uint32_t> first_record; // per block: its first record point (none: no record)
    std::vector<uint32_t> idom, dom_in, dom_out; // dominator tree (none: unreachable)
    std::vector<Version> versions;               // index 0 = on entry / undefined
    std::vector<Use> uses;
    std::vector<uint32_t> block_entry; // per block: its entry point
    std::unordered_map<const Expr*, uint32_t> expr_points;
    std::unordered_map<const Stmt*, uint32_t> before_points, after_points;
    std::unordered_map<const MatchArm*, uint32_t> arm_points;
};

} // namespace crux::borrow_ssa
