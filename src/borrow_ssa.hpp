#pragma once

// Loop forest, dominators, versions and sparse liveness over the a3 CFG (borrow-sparse.md sp3,
// D173 / D175 / D155). One linear point order: blocks laid out so every natural loop is
// contiguous, each block = one entry point + one point per instruction ("live at point p" = live
// after instruction p, what the a3 worklist recorded on the AST until sp3). Liveness per symbol is
// a list of point intervals; each edge where a symbol dies gets a death entry at the first record
// point of the edge's target, so a prune there visits the dying symbols only, not every live
// holder.

#include "borrow_cfg.hpp"

#include <cstdint>
#include <unordered_map>
#include <vector>

namespace crux::borrow_ssa {

using Charge = void (*)(uint64_t);
constexpr uint32_t none = UINT32_MAX;

struct Work {
    uint64_t blocks = 0, instructions = 0, loops = 0, points = 0, visits = 0, transfers = 0,
             intervals = 0, deaths = 0, versions = 0, phis = 0, uses = 0, units = 0;
    uint64_t exit_rows = 0, exit_points = 0; // D187: loop-exit rows, distinct canonical points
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
    // A member (borrow-sparse.md D186): `symbol` can root a loan path. O(log |A|).
    bool addressed(int symbol) const;
    // Death candidates at `point`, the first record point of a branch target (D155), in two
    // parts. Edge deaths: f(symbol) for every symbol live at the end of a branching block and
    // dead at `point`. Loop exits: f(h, c) for each loop h the target's entry edge leaves while
    // symbols are live through all of h (full_plain(h) + full_addressed(h)); some of those are
    // still live at `point`, so a prune checks live() (each candidate = one unit). c = the
    // target's canonical exit point (D187): every full(h) symbol is live at c iff it is live at
    // `point`, and the break blocks of one loop that funnel into its exit share one c.
    template <class F> void for_each_edge_death(uint32_t point, F&& f) const {
        const uint32_t b = record_block(point); // O(log blocks)
        if (b == none) {
            return;
        }
        for (uint32_t i = death_start[b]; i < death_start[b + 1]; ++i) {
            f(death_symbols[i]);
        }
    }
    template <class F> void for_each_exit(uint32_t point, F&& f) const {
        const uint32_t b = record_block(point); // O(log blocks)
        if (b == none) {
            return;
        }
        for (uint32_t i = exit_start[b]; i < exit_start[b + 1]; ++i) {
            f(exit_rows[i].loop, exit_rows[i].point);
        }
    }
    // Symbols live through all of loop h, split by A (D186): not addressed / addressed.
    struct Span {
        const int* first = nullptr;
        const int* last = nullptr;
        const int* begin() const {
            return first;
        }
        const int* end() const {
            return last;
        }
    };
    Span full_plain(uint32_t h) const {
        return {plain_symbols.data() + plain_start[h], plain_symbols.data() + plain_start[h + 1]};
    }
    Span full_addressed(uint32_t h) const {
        return {addressed_symbols.data() + addressed_start[h],
                addressed_symbols.data() + addressed_start[h + 1]};
    }
    // Test hook only (CRUX_INTERNAL_CLOSE_CHECK, O(edges x symbols)): every edge death is a
    // candidate at its record point, explicit candidates are dead there, and the SSA invariants
    // hold (each use's version dominates it, phi operands dominate their edges, phis only where the
    // symbol is live); throws std::logic_error.
    void check() const;
    // Borrow dump hooks (P3.5 B3, src/borrow_dump.cpp): the entry point of `block` (live there =
    // live into the block; none = not laid out) and the symbols some use reads, in first-use
    // order (every other symbol is never live).
    uint32_t entry_point(uint32_t block) const {
        return block < block_entry.size() ? block_entry[block] : none;
    }
    const std::vector<int>& used_symbols() const {
        return symbol_ids;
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
    uint32_t record_block(uint32_t point) const; // the block whose first record point it is

    const borrow_cfg::Graph& graph;
    std::unordered_map<int, uint32_t> symbols; // symbol -> dense index
    std::vector<int> symbol_ids;               // dense index -> symbol
    std::vector<uint32_t> interval_start;      // per index, into intervals (+1 sentinel)
    std::vector<Interval> intervals;
    // Death rows per block (+1 sentinel), applied at the block's first record point.
    std::vector<uint32_t> death_start; // into death_symbols
    std::vector<int> death_symbols;
    struct ExitRow {
        uint32_t loop;  // loop head exiting into the block
        uint32_t point; // the block's canonical exit point (D187)
    };
    std::vector<uint32_t> exit_start; // into exit_rows
    std::vector<ExitRow> exit_rows;
    // Per block (loop heads used): symbols live through the whole loop, not in A / in A.
    std::vector<uint32_t> plain_start, addressed_start;
    std::vector<int> plain_symbols, addressed_symbols;
    std::vector<uint32_t> first_record; // per block: its first record point (none: no record)
    std::vector<uint32_t> idom, dom_in, dom_out; // dominator tree (none: unreachable)
    std::vector<Version> versions;               // index 0 = on entry / undefined
    std::vector<Use> uses;
    std::vector<uint32_t> block_entry; // per block: its entry point
    std::vector<uint32_t> layout;      // blocks in point order
    std::unordered_map<const Expr*, uint32_t> expr_points;
    std::unordered_map<const Stmt*, uint32_t> before_points, after_points;
    std::unordered_map<const MatchArm*, uint32_t> arm_points;
};

} // namespace crux::borrow_ssa
