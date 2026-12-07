#pragma once

// Per-function control-flow graph over the checked AST (r4-foundations.md R4a a3, D104): blocks
// of pointers into the existing statements and expressions, no new IR. borrow_ssa.hpp computes
// liveness over it; the borrow checker prunes at its record points (sp3, D155).

#include "crux.hpp"

#include <cstdint>
#include <span>
#include <vector>

namespace crux::borrow_cfg {

// A generic body is checked once for every instance: true when a value of `t` may run a
// destructor in some instance (moved from borrowing.cpp; DF.3b K20 dropck shares it).
bool may_need_cleanup(const Type& t);

// One step of a block, in evaluation order.
struct Instruction {
    enum Kind : uint8_t {
        Evaluate, // `expr` finished: record point of `expr`, then uses `symbol` (if >= 0)
        Kill,     // `symbol` is (re)defined here
        Before,   // record point before `stmt`
        After,    // record point after `stmt`
        Arm       // record point of `arm` (after its bindings), which it defines
    } kind;
    int symbol = -1;
    Expr* expr = nullptr;
    Stmt* stmt = nullptr;
    MatchArm* arm = nullptr;
};

struct Block {
    uint32_t instr_begin = 0, instr_count = 0;
    uint32_t succ_begin = 0, succ_count = 0;
    uint32_t pred_begin = 0, pred_count = 0;
    bool loop_head = false;
};

// Block 0 = entry, block 1 = the function exit (every `return` and `try` failure edge).
// Code after a jump lands in a block with no predecessors, which still flows into the code that
// follows it, so its sets equal the syntactic ones (the forward pass never reaches it).
struct Graph {
    std::vector<Block> blocks;
    std::vector<Instruction> instructions;
    std::vector<uint32_t> successors;
    std::vector<uint32_t> predecessors;
    // A (borrow-sparse.md D186), sorted, unique: every local a loan path can start at (place
    // roots under `&` through Member / Index / Dereference, every Expr::Temporary, borrowed
    // `if let` / `match` scrutinee roots). Loan-path reads only reach these.
    std::vector<int> addressed;
    // DF.3b slice 7 (D769): per borrow-carrying local, the borrow-carrying locals it may refer
    // to (`let rr = &r`); a use of the local is also a use of each (indexed by symbol).
    std::vector<uint32_t> referent_offsets;
    std::vector<uint32_t> referent_counts;
    std::vector<int> referent_data;

    std::span<const Instruction> block_instructions(uint32_t b) const noexcept {
        const auto& blk = blocks[b];
        return {instructions.data() + blk.instr_begin, blk.instr_count};
    }
    std::span<const uint32_t> block_successors(uint32_t b) const noexcept {
        const auto& blk = blocks[b];
        return {successors.data() + blk.succ_begin, blk.succ_count};
    }
    std::span<const uint32_t> block_predecessors(uint32_t b) const noexcept {
        const auto& blk = blocks[b];
        return {predecessors.data() + blk.pred_begin, blk.pred_count};
    }
    std::span<const int> symbol_referents(size_t sym) const noexcept {
        if (sym >= referent_counts.size()) {
            return {};
        }
        return {referent_data.data() + referent_offsets[sym], referent_counts[sym]};
    }
    void clear() noexcept {
        blocks.clear();
        instructions.clear();
        successors.clear();
        predecessors.clear();
        addressed.clear();
        referent_offsets.clear();
        referent_counts.clear();
        referent_data.clear();
    }
};

void build_into(Stmt& body, Graph& out);
Graph build(Stmt& body);

// D769: the local a place chain (Name through Member / Dereference / Index) starts at, or -1.
// A chain rooted at rr also uses rr's referents (Graph::referents) where it is evaluated.
int chain_root(const Expr& e);

// Forward graph of the loan pass (r4-foundations.md R4a a4, D105): statement-granular, since
// expressions hold no loops (their `match` arms and `try` exits stay inside the transfer).
// Each block runs its steps in order, then its branch decides which successors get a state.
struct Step {
    enum Kind : uint8_t {
        Enter,     // `stmt` starts: one work unit, prune at its Before point
        Simple,    // `stmt` is a binding / assignment / expression / discard / defer
        Close,     // scope `level` ends: drops scopes[scope][0, count) and checks their loans
        Prune,     // a compound `stmt` joined: prune at its After point
        ClearHeld, // a jump or back edge drops the temporaries' loans
        ArmExpr,   // a `match` statement arm without a block: evaluate arm->expr
        ArmGuard,  // L8 (D649): a `match` statement arm's guard, after its bindings
        Return,    // `stmt` returns: no successor
        End        // the body falls off its end: results must be handled
    } kind;
    int level = 0; // scope level the step runs at
    const Stmt* stmt = nullptr;
    const MatchArm* arm = nullptr;
    uint32_t scope = 0, count = 0;
};

struct ForwardBlock {
    enum Branch : uint8_t {
        Goto, // every successor gets the block's state
        If,   // `stmt` If / IfLet: successors {yes, no}
        Loop, // `stmt` While / For head: successors {body} or {body, exit}
        Match // `stmt` Match: one successor per arm, in arm order
    } branch = Goto;
    bool loop_head = false;
    // An incoming edge is the predecessor and the index of this block in its successors, so the
    // join reads the predecessor's output slot directly (a wide `match` block has one successor
    // per arm: scanning them per arm would be quadratic).
    struct Edge {
        uint32_t from, index;
    };
    uint32_t step_begin = 0, step_count = 0;
    uint32_t succ_begin = 0, succ_count = 0;
    uint32_t pred_begin = 0, pred_count = 0;
    int level = 0;
    const Stmt* stmt = nullptr;
};

// Block 0 = entry. `scopes` = symbols declared per scope instance, append-only: a Close step
// names a prefix, so a jump closes only what is declared before it.
struct Forward {
    std::vector<ForwardBlock> blocks;
    std::vector<Step> steps;
    std::vector<uint32_t> successors;
    std::vector<ForwardBlock::Edge> predecessors;
    std::vector<uint32_t> scope_offsets;
    std::vector<uint32_t> scope_counts;
    std::vector<int> scope_data;

    std::span<const Step> block_steps(uint32_t b) const noexcept {
        const auto& blk = blocks[b];
        return {steps.data() + blk.step_begin, blk.step_count};
    }
    std::span<const uint32_t> block_successors(uint32_t b) const noexcept {
        const auto& blk = blocks[b];
        return {successors.data() + blk.succ_begin, blk.succ_count};
    }
    std::span<const ForwardBlock::Edge> block_predecessors(uint32_t b) const noexcept {
        const auto& blk = blocks[b];
        return {predecessors.data() + blk.pred_begin, blk.pred_count};
    }
    std::span<const int> scope_symbols(uint32_t scope) const noexcept {
        if (scope >= scope_offsets.size()) {
            return {};
        }
        return {scope_data.data() + scope_offsets[scope], scope_counts[scope]};
    }
    void clear() noexcept {
        blocks.clear();
        steps.clear();
        successors.clear();
        predecessors.clear();
        scope_offsets.clear();
        scope_counts.clear();
        scope_data.clear();
    }
};

// `body` = the function body block (scope 0, no Enter step of its own).
void build_forward_into(const Stmt& body, Forward& out);
Forward build_forward(const Stmt& body);

// Reverse postorder of the blocks reachable from block 0, the last successor searched first, so
// a loop body ranks before the code after the loop. Unreachable blocks rank UINT32_MAX.
std::vector<uint32_t> forward_rank(const Forward& graph);

} // namespace crux::borrow_cfg
