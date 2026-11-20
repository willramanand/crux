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

} // namespace crux::borrow_cfg
