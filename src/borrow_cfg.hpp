#pragma once

// Per-function control-flow graph over the checked AST (r4-foundations.md R4a a3, D104): blocks
// of pointers into the existing statements and expressions, no new IR. The backward liveness
// worklist below fills the same `live_before` / `live_after` sets the borrow checker prunes with.

#include "crux.hpp"

#include <cstdint>
#include <vector>

namespace crux::borrow_cfg {

// One step of a block, in evaluation order.
struct Instruction {
    enum Kind : uint8_t {
        Evaluate, // `expr` finished: records expr->live_after, then uses `symbol` (if >= 0)
        Kill,     // `symbol` is (re)defined here
        Before,   // records stmt->live_before
        After,    // records stmt->live_after
        Arm       // records arm->live_before, then defines the arm's bindings
    } kind;
    int symbol = -1;
    Expr* expr = nullptr;
    Stmt* stmt = nullptr;
    MatchArm* arm = nullptr;
};

struct Block {
    std::vector<Instruction> instructions;
    std::vector<uint32_t> successors, predecessors;
    bool loop_head = false;
};

// Block 0 = entry, block 1 = the function exit (every `return` and `try` failure edge).
// Code after a jump lands in a block with no predecessors, which still flows into the code that
// follows it, so its sets equal the syntactic ones (the forward pass never reaches it).
struct Graph {
    std::vector<Block> blocks;
};

Graph build(Stmt& body);

struct LivenessWork {
    uint64_t blocks = 0, instructions = 0, visits = 0, transfers = 0;
};

// Backward liveness over `graph` as a worklist in reverse-graph RPO: a block re-runs only when a
// successor's entry set grew. `charge(units)` runs after each loop-head visit with the size of the
// head's set (the borrow work meter's liveness site); it may throw to abandon the analysis.
LivenessWork liveness(Graph& graph, void (*charge)(uint64_t));

// Forward graph of the loan pass (r4-foundations.md R4a a4, D105): statement-granular, since
// expressions hold no loops (their `match` arms and `try` exits stay inside the transfer).
// Each block runs its steps in order, then its branch decides which successors get a state.
struct Step {
    enum Kind : uint8_t {
        Enter,     // `stmt` starts: one work unit, prune to stmt->live_before
        Simple,    // `stmt` is a binding / assignment / expression / discard / defer
        Close,     // scope `level` ends: drops scopes[scope][0, count) and checks their loans
        Prune,     // a compound `stmt` joined: prune to stmt->live_after
        ClearHeld, // a jump or back edge drops the temporaries' loans
        ArmExpr,   // a `match` statement arm without a block: evaluate arm->expr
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
    // An incoming edge is the predecessor and the index of this block in its successors, so the
    // join reads the predecessor's output slot directly (a wide `match` block has one successor
    // per arm: scanning them per arm would be quadratic).
    struct Edge {
        uint32_t from, index;
    };
    std::vector<Step> steps;
    std::vector<uint32_t> successors;
    std::vector<Edge> predecessors;
    const Stmt* stmt = nullptr;
    int level = 0;
    bool loop_head = false;
};

// Block 0 = entry. `scopes` = symbols declared per scope instance, append-only: a Close step
// names a prefix, so a jump closes only what is declared before it.
struct Forward {
    std::vector<ForwardBlock> blocks;
    std::vector<std::vector<int>> scopes;
};

// `body` = the function body block (scope 0, no Enter step of its own).
Forward build_forward(const Stmt& body);

// Reverse postorder of the blocks reachable from block 0, the last successor searched first, so
// a loop body ranks before the code after the loop. Unreachable blocks rank UINT32_MAX.
std::vector<uint32_t> forward_rank(const Forward& graph);

} // namespace crux::borrow_cfg
