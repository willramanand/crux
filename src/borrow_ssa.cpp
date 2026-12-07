#include "borrow_ssa.hpp"

#include <algorithm>
#include <iterator>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>

namespace crux::borrow_ssa {
namespace {
using borrow_cfg::Instruction;
constexpr uint32_t exit_block = 1;

uint32_t checked(size_t value) {
    if (value >= none) {
        throw std::length_error("internal error: borrow liveness tables exceed 32-bit ids");
    }
    return static_cast<uint32_t>(value);
}
bool records(const Instruction& instruction) {
    return instruction.kind != Instruction::Kill;
}
} // namespace

Liveness::Liveness(const borrow_cfg::Graph& graph, Charge meter) : graph(graph) {
    auto charge = [&](uint64_t units) {
        work.units += units;
        meter(units);
    };
    const auto& blocks = graph.blocks;
    const uint32_t count = checked(blocks.size());
    work.blocks = count;

    // Loop forest (Havlak-style, union-find): heads innermost first (an inner head is built
    // after its outer one, so a larger index), each natural loop found by a backward search from
    // its latches that steps over already-collapsed inner loops. The builder's first edge into a
    // head is the entry edge (borrow_cfg.cpp: `edge(current, head)` right after `block()`).
    std::vector<uint32_t> innermost(count, none), parent(count, none), rep(count);
    std::vector<bool> head(count, false);
    for (uint32_t b = 0; b < count; ++b) {
        rep[b] = b;
    }
    auto find = [&](uint32_t b) {
        uint32_t root = b;
        while (rep[root] != root) {
            root = rep[root];
        }
        while (rep[b] != root) {
            b = std::exchange(rep[b], root);
        }
        return root;
    };
    std::vector<uint32_t> stamp(count, none), stack;
    for (uint32_t h = count; h-- > 0;) {
        const auto preds = graph.block_predecessors(h);
        if (!blocks[h].loop_head || preds.empty()) {
            continue;
        }
        head[h] = true;
        innermost[h] = h;
        ++work.loops;
        stamp[h] = h;
        for (size_t i = 1; i < preds.size(); ++i) {
            const uint32_t x = find(preds[i]);
            if (stamp[x] != h) {
                stamp[x] = h;
                stack.push_back(x);
            }
        }
        while (!stack.empty()) {
            const uint32_t x = stack.back();
            stack.pop_back();
            if (head[x]) {
                parent[x] = h;
            } else {
                innermost[x] = h;
            }
            rep[x] = h;
            const auto x_preds = graph.block_predecessors(x);
            charge(1 + x_preds.size());
            for (uint32_t p : x_preds) {
                const uint32_t y = find(p);
                if (stamp[y] != h) {
                    stamp[y] = h;
                    stack.push_back(y);
                }
            }
        }
        if (find(preds[0]) == h) {
            throw std::logic_error("internal error: irreducible loop in the borrow CFG");
        }
    }

    // Layout: a walk of the forest, each loop's blocks and inner loops in block order, so every
    // loop is one contiguous block range and one contiguous point range.
    const uint32_t root = count;
    std::vector<std::vector<uint32_t>> children(count +
                                                1); // entry: block b = b, loop h = count + 1 + h
    for (uint32_t b = 0; b < count; ++b) {
        if (head[b]) {
            children[parent[b] == none ? root : parent[b]].push_back(count + 1 + b);
            children[b].push_back(b);
        } else {
            children[innermost[b] == none ? root : innermost[b]].push_back(b);
        }
    }
    std::vector<uint32_t> position(count, none);
    auto& order = layout;
    order.reserve(count);
    std::vector<uint32_t> loop_low(count, none), loop_high(count, 0); // block positions
    std::vector<std::pair<uint32_t, size_t>> walk{{root, 0}};
    while (!walk.empty()) {
        auto& [node, next] = walk.back();
        if (next == children[node].size()) {
            if (node != root && !order.empty() && loop_low[node] != none) {
                loop_high[node] = checked(order.size() - 1);
            }
            walk.pop_back();
            continue;
        }
        const uint32_t item = children[node][next++];
        if (item > count) {
            const uint32_t h = item - count - 1;
            loop_low[h] = checked(order.size());
            walk.emplace_back(h, 0);
        } else {
            position[item] = checked(order.size());
            order.push_back(item);
        }
    }
    charge(count);
    block_entry.assign(count, none);
    first_record.assign(count, none);
    uint32_t points = 0;
    for (uint32_t b : order) {
        block_entry[b] = points;
        points = checked(points + 1 + blocks[b].instr_count);
        work.instructions += blocks[b].instr_count;
    }
    work.points = points;
    charge(points);
    auto in_loop = [&](uint32_t h, uint32_t b) {
        return position[b] >= loop_low[h] && position[b] <= loop_high[h];
    };
    auto point_low = [&](uint32_t h) { return block_entry[order[loop_low[h]]]; };
    auto point_high = [&](uint32_t h) {
        const uint32_t last = order[loop_high[h]];
        return checked(block_entry[last] + blocks[last].instr_count);
    };

    // Symbols, defs and uses in point order (uses: reads; defs: Kill, arm bindings). Record
    // sites: the last write per AST node in block-index order, as the old record pass did.
    std::vector<std::vector<uint32_t>> defs;
    struct UseSite {
        uint32_t block, index;
    };
    std::vector<std::vector<UseSite>> use_sites;
    for (uint32_t b : order) {
        const auto instructions = graph.block_instructions(b);
        for (uint32_t i = 0; i < instructions.size(); ++i) {
            const auto& instruction = instructions[i];
            if (instruction.kind == Instruction::Evaluate && instruction.symbol >= 0) {
                auto [found, fresh] =
                    symbols.try_emplace(instruction.symbol, checked(symbol_ids.size()));
                if (fresh) {
                    symbol_ids.push_back(instruction.symbol);
                    defs.emplace_back();
                    use_sites.emplace_back();
                }
                use_sites[found->second].push_back({b, i});
            }
        }
    }
    for (uint32_t b : order) {
        const auto instructions = graph.block_instructions(b);
        for (uint32_t i = 0; i < instructions.size(); ++i) {
            const auto& instruction = instructions[i];
            const uint32_t point = block_entry[b] + 1 + i;
            auto define = [&](int symbol) {
                if (auto found = symbols.find(symbol); found != symbols.end()) {
                    defs[found->second].push_back(point);
                }
            };
            if (instruction.kind == Instruction::Kill) {
                define(instruction.symbol);
            } else if (instruction.kind == Instruction::Arm) {
                for (int symbol : instruction.arm->symbols) {
                    define(symbol);
                }
            }
            if (records(instruction) && first_record[b] == none) {
                first_record[b] = point;
            }
        }
    }
    for (uint32_t b = 0; b < count; ++b) { // the old pass ran each block backwards
        const auto instructions = graph.block_instructions(b);
        for (uint32_t i = checked(instructions.size()); i-- > 0;) {
            const auto& instruction = instructions[i];
            const uint32_t point = block_entry[b] + 1 + i;
            switch (instruction.kind) {
            case Instruction::Evaluate:
                if (instruction.expr) { // null: a K20 drop use (D763), no record point
                    expr_points[instruction.expr] = point;
                }
                break;
            case Instruction::Before:
                before_points[instruction.stmt] = point;
                break;
            case Instruction::After:
                after_points[instruction.stmt] = point;
                break;
            case Instruction::Arm:
                arm_points[instruction.arm] = point;
                break;
            case Instruction::Kill:
                break;
            }
        }
    }
    charge(work.instructions);

    // Edges that leave a loop from a branching block: where a symbol live through the whole
    // loop can die. Each edge is listed under the loops it leaves (a break leaves one).
    std::vector<std::vector<uint32_t>> exits(count);
    for (uint32_t p = 0; p < count; ++p) {
        const auto successors = graph.block_successors(p);
        if (successors.size() < 2) {
            continue;
        }
        for (uint32_t s : successors) {
            if (s == exit_block) {
                continue;
            }
            for (uint32_t h = innermost[p]; h != none && !in_loop(h, s); h = parent[h]) {
                exits[h].push_back(s);
                charge(1);
            }
        }
    }

    // Liveness per symbol: backward search from its uses to its defs over blocks. A loop head
    // reached live whose loop holds no def of the symbol makes the whole loop live (every block
    // of a natural loop reaches the head def-free): one interval, inner blocks never visited.
    const uint32_t symbol_count = checked(symbol_ids.size());
    interval_start.assign(symbol_count + 1, 0);
    std::vector<Interval> covers;
    std::map<uint32_t, uint32_t> full; // block-position ranges of wholly live loops
    std::vector<uint32_t> visited(count, none), candidates, worklist;
    // Deaths: (point, symbol) from the edges a symbol's search crossed, plus (loop, symbol) for
    // each loop a symbol is live through: its exits name the loop, not each symbol (a loop with
    // k exits and m such symbols costs k + m entries, not k x m; a prune filters them by live).
    std::vector<std::pair<uint32_t, int>> death_pairs, full_pairs;
    std::vector<uint32_t> death_stamp(count, none), full_stamp(count, none);
    for (uint32_t index = 0; index < symbol_count; ++index) {
        const auto& def_points = defs[index];
        covers.clear();
        full.clear();
        candidates.clear();
        auto def_between = [&](uint32_t low, uint32_t high) { // latest def point in [low, high]
            auto at = std::upper_bound(def_points.begin(), def_points.end(), high);
            if (at == def_points.begin() || *(at - 1) < low) {
                return none;
            }
            return *(at - 1);
        };
        auto in_full = [&](uint32_t b) {
            auto at = full.upper_bound(position[b]);
            return at != full.begin() && std::prev(at)->second >= position[b];
        };
        // The symbol is live at point entry(b) + j (before instruction j of b).
        auto walk_back = [&](uint32_t b, uint32_t j) {
            ++work.transfers;
            const uint32_t entry = block_entry[b];
            const uint32_t def = j == 0 ? none : def_between(entry + 1, entry + j);
            if (def != none) {
                covers.push_back({def, entry + j});
                return;
            }
            covers.push_back({entry, entry + j});
            const auto preds = graph.block_predecessors(b);
            if (head[b] && def_between(point_low(b), point_high(b)) == none) {
                covers.push_back({point_low(b), point_high(b)});
                const uint32_t low = loop_low[b], high = loop_high[b];
                full.erase(full.lower_bound(low), full.upper_bound(high));
                full.emplace(low, high);
                if (full_stamp[b] != index) {
                    full_stamp[b] = index;
                    full_pairs.emplace_back(b, symbol_ids[index]);
                }
                for (uint32_t p : preds) {
                    if (!in_loop(b, p)) {
                        worklist.push_back(p);
                    }
                }
                charge(1 + preds.size());
                return;
            }
            worklist.insert(worklist.end(), preds.begin(), preds.end());
            charge(1 + preds.size());
        };
        for (const auto& site : use_sites[index]) {
            walk_back(site.block, site.index);
        }
        while (!worklist.empty()) {
            const uint32_t b = worklist.back();
            worklist.pop_back();
            if (visited[b] == index || in_full(b)) {
                continue;
            }
            visited[b] = index;
            ++work.visits;
            const auto successors = graph.block_successors(b);
            if (successors.size() >= 2) {
                candidates.insert(candidates.end(), successors.begin(), successors.end());
            }
            walk_back(b, checked(blocks[b].instr_count));
        }
        std::sort(covers.begin(), covers.end(),
                  [](const Interval& a, const Interval& b) { return a.first < b.first; });
        interval_start[index] = checked(intervals.size());
        for (const auto& cover : covers) {
            if (intervals.size() > interval_start[index] &&
                cover.first <= intervals.back().last + 1) {
                intervals.back().last = std::max(intervals.back().last, cover.last);
            } else {
                intervals.push_back(cover);
            }
        }
        charge(1 + covers.size() + candidates.size());
        interval_start[index + 1] = checked(intervals.size());
        for (uint32_t s : candidates) {
            if (s == exit_block || first_record[s] == none) {
                continue;
            }
            if (death_stamp[s] != index && !live_index(index, first_record[s])) {
                death_stamp[s] = index;
                death_pairs.emplace_back(s, symbol_ids[index]);
            }
        }
    }
    work.intervals = intervals.size();
    // CSR tables by counting placement (linear, no sort).
    // `rows_charged` = false: a second table over the same rows (the split full list, whose
    // rows the first half already paid for), so the meter matches one table.
    auto table = [&](const auto& pairs, size_t rows, std::vector<uint32_t>& start, auto& items,
                     bool rows_charged = true) {
        start.assign(rows + 1, 0);
        for (const auto& pair : pairs) {
            ++start[pair.first + 1];
        }
        for (size_t row = 0; row < rows; ++row) {
            start[row + 1] += start[row];
        }
        items.resize(pairs.size());
        std::vector<uint32_t> fill(start.begin(), start.end() - 1);
        for (const auto& [row, item] : pairs) {
            items[fill[row]++] = item;
        }
        charge((rows_charged ? rows : 0) + pairs.size());
    };
    table(death_pairs, count, death_start, death_symbols);
    std::vector<std::pair<uint32_t, int>> plain_pairs, addressed_pairs;
    for (const auto& pair : full_pairs) {
        (addressed(pair.second) ? addressed_pairs : plain_pairs).push_back(pair);
    }
    std::vector<bool> full_loop(count, false);
    for (const auto& pair : full_pairs) {
        full_loop[pair.first] = true;
    }
    table(plain_pairs, count, plain_start, plain_symbols);
    table(addressed_pairs, count, addressed_start, addressed_symbols, false);
    // Canonical exit points (D187). An instruction is pure when it neither reads nor defines a
    // symbol: liveness after it = before it. c_entry(b) chases wholly pure single-successor
    // blocks (live-in(b) = live-out(b) = live-in(succ)), memoized and stamped against pure
    // cycles; c(s) = c_entry(s) when every instruction up to s's first record point is pure,
    // else that point. Not charged on its own: each block is scanned at most twice (purity
    // prefix, whole-block purity), so the work is bounded by the instructions + blocks the
    // passes above already charged, and the meter (forward-work units) stays unchanged.
    auto pure = [&](const Instruction& instruction) {
        switch (instruction.kind) {
        case Instruction::Evaluate:
            return instruction.symbol < 0;
        case Instruction::Kill:
            return false;
        case Instruction::Arm:
            return instruction.arm->symbols.empty();
        case Instruction::Before:
        case Instruction::After:
            return true;
        }
        return false;
    };
    std::vector<uint32_t> entry_canon(count, none), chase_stamp(count, none), chase;
    auto canonical_entry = [&](uint32_t start) {
        chase.clear();
        uint32_t b = start;
        uint32_t result = none;
        while (result == none) {
            if (entry_canon[b] != none) {
                result = entry_canon[b];
                break;
            }
            if (chase_stamp[b] == start) { // a pure cycle: every block on it has one live-in
                result = block_entry[b];
                break;
            }
            chase_stamp[b] = start;
            chase.push_back(b);
            const auto succs = graph.block_successors(b);
            const auto instrs = graph.block_instructions(b);
            if (succs.size() != 1 || succs[0] == exit_block || block_entry[succs[0]] == none ||
                !std::all_of(instrs.begin(), instrs.end(), pure)) {
                result = block_entry[b];
                break;
            }
            b = succs[0];
        }
        for (uint32_t visited_block : chase) {
            entry_canon[visited_block] = result;
        }
        return result;
    };
    std::vector<uint32_t> exit_canon(count, none);
    auto canonical = [&](uint32_t s) {
        if (exit_canon[s] == none) {
            const auto instructions = graph.block_instructions(s);
            const uint32_t last = first_record[s] - block_entry[s] - 1; // index of the record
            const bool pure_prefix =
                std::all_of(instructions.begin(), instructions.begin() + last + 1, pure);
            exit_canon[s] = pure_prefix ? canonical_entry(s) : first_record[s];
        }
        return exit_canon[s];
    };
    std::vector<std::pair<uint32_t, ExitRow>> exit_pairs; // (target block, row)
    std::vector<uint32_t> exit_stamp(count, none);
    for (uint32_t h = 0; h < count; ++h) {
        if (!full_loop[h]) {
            continue;
        }
        for (uint32_t s : exits[h]) {
            if (first_record[s] != none && exit_stamp[s] != h) {
                exit_stamp[s] = h;
                exit_pairs.push_back({s, ExitRow{h, canonical(s)}});
            }
        }
    }
    table(exit_pairs, count, exit_start, exit_rows);
    work.exit_rows = exit_pairs.size();
    {
        std::vector<uint32_t> points_used;
        points_used.reserve(exit_pairs.size());
        for (const auto& pair : exit_pairs) {
            points_used.push_back(pair.second.point);
        }
        std::sort(points_used.begin(), points_used.end());
        work.exit_points = static_cast<uint64_t>(
            std::unique(points_used.begin(), points_used.end()) - points_used.begin());
    }
    work.deaths = death_pairs.size() + full_pairs.size() + exit_pairs.size();

    // Dominators (one pass over reverse postorder, below) and their pre / post numbers for O(1)
    // dominance tests. Unreachable blocks have none.
    std::vector<uint32_t> rpo, rank(count, none);
    {
        std::vector<std::pair<uint32_t, size_t>> dfs{{0, 0}};
        std::vector<bool> seen(count, false);
        seen[0] = true;
        while (!dfs.empty()) {
            auto& [b, next] = dfs.back();
            const auto succs = graph.block_successors(b);
            if (next < succs.size()) {
                const uint32_t s = succs[next++];
                if (!seen[s]) {
                    seen[s] = true;
                    dfs.emplace_back(s, 0);
                }
                continue;
            }
            rpo.push_back(b);
            dfs.pop_back();
        }
        std::reverse(rpo.begin(), rpo.end());
        for (uint32_t i = 0; i < rpo.size(); ++i) {
            rank[rpo[i]] = i;
        }
    }
    // Reducible: every predecessor later in RPO sits on a back edge and is dominated by the
    // block, so one RPO pass over the earlier predecessors is exact. idom = their nearest
    // common ancestor, found over jump pointers (Myers 1983: O(1) per block to build, O(log
    // depth) per query; walking the tree up from each predecessor was quadratic on n `return`s
    // / `break`s, each one level deeper). Each query charges the steps it takes.
    idom.assign(count, none);
    idom[0] = 0;
    std::vector<uint32_t> depth(count, 0), jump(count, 0);
    auto common = [&](uint32_t x, uint32_t y) {
        uint64_t steps = 1;
        if (depth[x] < depth[y]) {
            std::swap(x, y);
        }
        while (depth[x] > depth[y]) { // lift x to y's depth
            x = depth[jump[x]] >= depth[y] ? jump[x] : idom[x];
            ++steps;
        }
        while (x != y) { // same depth -> same jump depths
            if (jump[x] != jump[y]) {
                x = jump[x];
                y = jump[y];
            } else {
                x = idom[x];
                y = idom[y];
            }
            ++steps;
        }
        charge(steps);
        return x;
    };
    for (uint32_t i = 1; i < rpo.size(); ++i) {
        const uint32_t b = rpo[i];
        uint32_t chosen = none;
        for (uint32_t p : graph.block_predecessors(b)) {
            if (rank[p] == none || rank[p] >= i) {
                continue;
            }
            chosen = chosen == none ? p : common(chosen, p);
        }
        idom[b] = chosen;
        depth[b] = depth[chosen] + 1;
        const uint32_t j = jump[chosen];
        jump[b] = depth[chosen] - depth[j] == depth[j] - depth[jump[j]] ? jump[j] : chosen;
        charge(1);
    }
    std::vector<std::vector<uint32_t>> dom_children(count);
    for (uint32_t b : rpo) {
        if (b != 0) {
            dom_children[idom[b]].push_back(b);
        }
    }
    dom_in.assign(count, none);
    dom_out.assign(count, none);

    // Versions (D173 / D155: whole-symbol defs) + pruned phis (iterated dominance frontier,
    // only where the symbol is live on entry) + def-use by renaming down the dominator tree.
    std::vector<std::vector<uint32_t>> frontier(count);
    for (uint32_t b : rpo) {
        const auto preds = graph.block_predecessors(b);
        if (preds.size() < 2) {
            continue;
        }
        for (uint32_t p : preds) {
            // A runner that already lists b was walked up to idom(b) by an earlier predecessor.
            for (uint32_t runner = p; idom[runner] != none && runner != idom[b];
                 runner = idom[runner]) {
                charge(1);
                if (!frontier[runner].empty() && frontier[runner].back() == b) {
                    break;
                }
                frontier[runner].push_back(b);
                if (runner == 0) {
                    break;
                }
            }
        }
    }
    versions.push_back({none, none, none, false, {}});
    std::vector<std::vector<uint32_t>> block_phis(count);
    std::vector<uint32_t> phi_stamp(count, none);
    for (uint32_t index = 0; index < symbol_count; ++index) {
        worklist.clear();
        for (uint32_t point : defs[index]) {
            // Def point -> block: the def's block is the last block whose entry <= point.
            auto at = std::upper_bound(order.begin(), order.end(), point,
                                       [&](uint32_t p, uint32_t b) { return p < block_entry[b]; });
            const uint32_t b = *(at - 1);
            if (idom[b] != none) {
                worklist.push_back(b);
            }
        }
        while (!worklist.empty()) {
            const uint32_t b = worklist.back();
            worklist.pop_back();
            for (uint32_t join : frontier[b]) {
                charge(1);
                if (phi_stamp[join] == index || !live_index(index, block_entry[join])) {
                    continue;
                }
                phi_stamp[join] = index;
                Version phi{index, join, block_entry[join], true, {}};
                phi.operands.assign(blocks[join].pred_count, none);
                block_phis[join].push_back(checked(versions.size()));
                versions.push_back(std::move(phi));
                ++work.phis;
                worklist.push_back(join);
            }
        }
    }
    std::unordered_map<uint64_t, uint32_t> edge_slot; // (pred << 32 | block) -> pred index
    for (uint32_t b = 0; b < count; ++b) {
        const auto preds = graph.block_predecessors(b);
        for (uint32_t k = 0; k < preds.size(); ++k) {
            edge_slot.emplace((static_cast<uint64_t>(preds[k]) << 32) | b, k);
        }
    }
    charge(edge_slot.size());
    std::vector<std::vector<uint32_t>> current(symbol_count);
    std::vector<uint32_t> undo; // symbols pushed, per block frame
    struct Frame {
        uint32_t block;
        size_t next, undo_mark;
    };
    std::vector<Frame> frames{{0, 0, 0}};
    uint32_t clock = 0;
    auto top = [&](uint32_t index) { return current[index].empty() ? 0 : current[index].back(); };
    auto enter = [&](uint32_t b) {
        dom_in[b] = clock++;
        for (uint32_t v : block_phis[b]) {
            current[versions[v].symbol].push_back(v);
            undo.push_back(versions[v].symbol);
        }
        const auto instructions = graph.block_instructions(b);
        for (uint32_t i = 0; i < instructions.size(); ++i) {
            const auto& instruction = instructions[i];
            const uint32_t point = block_entry[b] + 1 + i;
            auto define = [&](int symbol) {
                if (auto found = symbols.find(symbol); found != symbols.end()) {
                    current[found->second].push_back(checked(versions.size()));
                    undo.push_back(found->second);
                    versions.push_back({found->second, b, point, false, {}});
                }
            };
            if (instruction.kind == Instruction::Evaluate && instruction.symbol >= 0) {
                const uint32_t index = symbols.at(instruction.symbol);
                uses.push_back({index, b, point, top(index)});
            } else if (instruction.kind == Instruction::Kill) {
                define(instruction.symbol);
            } else if (instruction.kind == Instruction::Arm) {
                for (int symbol : instruction.arm->symbols) {
                    define(symbol);
                }
            }
        }
        for (uint32_t s : graph.block_successors(b)) {
            if (block_phis[s].empty()) {
                continue;
            }
            const uint32_t slot = edge_slot.at((static_cast<uint64_t>(b) << 32) | s);
            for (uint32_t v : block_phis[s]) {
                versions[v].operands[slot] = top(versions[v].symbol);
            }
        }
        charge(1 + instructions.size() + block_phis[b].size());
    };
    enter(0);
    frames.back().undo_mark = 0;
    while (!frames.empty()) {
        auto& frame = frames.back();
        if (frame.next < dom_children[frame.block].size()) {
            const uint32_t child = dom_children[frame.block][frame.next++];
            const size_t mark = undo.size();
            enter(child);
            frames.push_back({child, 0, mark});
            continue;
        }
        dom_out[frame.block] = clock++;
        while (undo.size() > frame.undo_mark) {
            current[undo.back()].pop_back();
            undo.pop_back();
        }
        frames.pop_back();
    }
    work.versions = versions.size() - 1;
    work.uses = uses.size();
}

uint32_t Liveness::symbol_index(int symbol) const {
    auto found = symbols.find(symbol);
    return found == symbols.end() ? none : found->second;
}

bool Liveness::live_index(uint32_t index, uint32_t point) const {
    const auto begin = intervals.begin() + interval_start[index];
    const auto end = intervals.begin() + interval_start[index + 1];
    auto at = std::upper_bound(
        begin, end, point, [](uint32_t p, const Interval& interval) { return p < interval.first; });
    return at != begin && (at - 1)->last >= point;
}

bool Liveness::addressed(int symbol) const {
    return std::binary_search(graph.addressed.begin(), graph.addressed.end(), symbol);
}

bool Liveness::live(int symbol, uint32_t point) const {
    const uint32_t index = symbol_index(symbol);
    return index != none && point != none && live_index(index, point);
}

uint32_t Liveness::record_block(uint32_t point) const {
    if (point == none || layout.empty()) {
        return none;
    }
    auto at = std::upper_bound(layout.begin(), layout.end(), point,
                               [&](uint32_t p, uint32_t b) { return p < block_entry[b]; });
    if (at == layout.begin()) {
        return none;
    }
    const uint32_t b = *(at - 1);
    return first_record[b] == point ? b : none;
}

bool Liveness::dominates(uint32_t a, uint32_t b) const {
    return dom_in[a] != none && dom_in[b] != none && dom_in[a] <= dom_in[b] &&
           dom_out[b] <= dom_out[a];
}

void Liveness::check() const {
    auto fail = [](const char* what) {
        throw std::logic_error(std::string("internal error: borrow liveness: ") + what);
    };
    const auto& blocks = graph.blocks;
    std::vector<uint32_t> stamp(symbol_ids.size(), none);
    for (uint32_t h = 0; h + 1 < plain_start.size(); ++h) { // the A split (D186)
        for (const int symbol : full_plain(h)) {
            if (addressed(symbol)) {
                fail("an addressed symbol in a plain full list");
            }
        }
        for (const int symbol : full_addressed(h)) {
            if (!addressed(symbol)) {
                fail("a plain symbol in an addressed full list");
            }
        }
    }
    for (uint32_t p = 0; p < blocks.size(); ++p) {
        const auto successors = graph.block_successors(p);
        if (successors.size() < 2) {
            continue;
        }
        const uint32_t end = block_entry[p] + blocks[p].instr_count;
        for (uint32_t s : successors) {
            if (s == exit_block) {
                continue;
            }
            const uint32_t point = first_record[s];
            if (point != none) {
                auto candidate = [&](int symbol) { stamp[symbol_index(symbol)] = point; };
                for_each_edge_death(point, candidate);
                for_each_exit(point, [&](uint32_t h, uint32_t c) {
                    // D187: the canonical point answers live() as the record point does.
                    for (const Span list : {full_plain(h), full_addressed(h)}) {
                        for (const int symbol : list) {
                            candidate(symbol);
                            const uint32_t index = symbol_index(symbol);
                            if (live_index(index, point) != live_index(index, c)) {
                                fail("a canonical exit point disagrees with its record point");
                            }
                        }
                    }
                });
                for (uint32_t i = death_start[s]; i < death_start[s + 1]; ++i) {
                    if (live_index(symbol_index(death_symbols[i]), point)) {
                        fail("an edge death of a live symbol");
                    }
                }
            }
            for (uint32_t index = 0; index < symbol_ids.size(); ++index) {
                if (!live_index(index, end)) {
                    continue;
                }
                if (point == none) {
                    if (!live_index(index, block_entry[s])) {
                        fail("an edge death into a block with no record point");
                    }
                } else if (!live_index(index, point) && stamp[index] != point) {
                    fail("an edge death missing from its record point");
                }
            }
        }
    }
    for (const auto& use : uses) {
        const auto& version = versions[use.version];
        if (use.version == 0) {
            continue; // on entry (a parameter) or never defined on the dominating path
        }
        if (version.symbol != use.symbol) {
            fail("a use reads another symbol's version");
        }
        if (!dominates(version.block, use.block) ||
            (version.block == use.block && version.point >= use.point)) {
            fail("a version does not dominate its use");
        }
    }
    for (size_t v = 1; v < versions.size(); ++v) {
        const auto& version = versions[v];
        if (!version.phi) {
            continue;
        }
        if (!live_index(version.symbol, version.point)) {
            fail("a phi where its symbol is dead");
        }
        const auto preds = graph.block_predecessors(version.block);
        for (size_t k = 0; k < preds.size(); ++k) {
            const uint32_t operand = version.operands[k];
            if (operand == none || operand == 0) {
                continue;
            }
            if (versions[operand].symbol != version.symbol ||
                !dominates(versions[operand].block, preds[k])) {
                fail("a phi operand does not dominate its edge");
            }
        }
    }
}

} // namespace crux::borrow_ssa
