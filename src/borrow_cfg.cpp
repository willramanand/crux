#include "borrow_cfg.hpp"

#include <algorithm>
#include <functional>
#include <iterator>
#include <queue>
#include <utility>

namespace crux::borrow_cfg {
namespace {
constexpr uint32_t entry_block = 0;
constexpr uint32_t exit_block = 1;

// Lowers one body into blocks. Evaluation order is the old recursive liveness walk's, run
// forwards: arguments left to right, then the expression itself; statements record their
// `live_before` first and `live_after` last.
class Builder {
  public:
    explicit Builder(Graph& graph) : graph(graph) {
        graph.blocks.resize(2);
    }
    void body(Stmt& st) {
        statement(st);
        edge(current, exit_block);
    }

  private:
    struct Loop {
        uint32_t exit, next;
    };
    Graph& graph;
    uint32_t current = entry_block;
    std::vector<Loop> loops;

    uint32_t block() {
        graph.blocks.emplace_back();
        return static_cast<uint32_t>(graph.blocks.size() - 1);
    }
    void edge(uint32_t from, uint32_t to) {
        graph.blocks[from].successors.push_back(to);
        graph.blocks[to].predecessors.push_back(from);
    }
    void emit(Instruction instruction) {
        graph.blocks[current].instructions.push_back(instruction);
    }
    // Control leaves for `target`; what follows is unreachable but keeps its syntactic successor.
    void jump(uint32_t target) {
        edge(current, target);
        current = block();
    }
    void value(const E& e, bool address = false) {
        if (e) {
            expression(*e, address);
        }
    }
    // Each arm starts from `from`, records its entry, defines its bindings, then joins.
    template <class Arm> void arms(std::vector<std::unique_ptr<MatchArm>>& all, Arm&& arm_code) {
        const uint32_t from = current, join = block();
        for (auto& arm : all) {
            current = block();
            edge(from, current);
            emit({Instruction::Arm, -1, nullptr, nullptr, arm.get()});
            arm_code(*arm);
            edge(current, join);
        }
        current = join;
    }

    void expression(Expr& e, bool address) {
        if (e.kind == Expr::Match) {
            expression(*e.args[0], false);
            arms(e.arms, [&](MatchArm& arm) { expression(*arm.expr, false); });
            emit({Instruction::Evaluate, -1, &e});
            return;
        }
        // A place under `&` (and the base of a member path under it) is addressed, not read.
        const bool child_address = (address && e.kind == Expr::Member) || e.kind == Expr::Borrow;
        for (auto& arg : e.args) {
            expression(*arg, child_address);
        }
        const bool reads =
            e.kind == Expr::Name && e.link_name.empty() && e.type.contains_borrow() && !address;
        emit({Instruction::Evaluate, reads ? e.symbol : -1, &e});
        if (e.kind == Expr::Try) { // the failure edge returns; nothing is live at the exit
            const uint32_t next = block();
            edge(current, exit_block);
            edge(current, next);
            current = next;
        }
    }

    void statement(Stmt& st) {
        emit({Instruction::Before, -1, nullptr, &st});
        switch (st.kind) {
        case Stmt::Block:
            for (auto& inner : st.statements) {
                statement(*inner);
            }
            break;
        case Stmt::Binding:
            value(st.expr);
            emit({Instruction::Kill, st.symbol});
            break;
        case Stmt::Assign:
            value(st.place, st.op == "=");
            value(st.expr);
            if (st.place->kind == Expr::Name && st.op == "=") {
                emit({Instruction::Kill, st.place->symbol});
            }
            break;
        // `defer` evaluates its arguments where it is written; the loans it keeps are held by the
        // forward pass's deferred list, so its exit action reads no local and adds no edge here.
        case Stmt::Expression:
        case Stmt::Defer:
        case Stmt::Discard:
            value(st.expr);
            break;
        case Stmt::Match:
            value(st.expr->args[0]);
            arms(st.expr->arms, [&](MatchArm& arm) {
                if (arm.body) {
                    statement(*arm.body);
                } else {
                    expression(*arm.expr, false);
                }
            });
            break;
        case Stmt::Return:
            value(st.expr);
            jump(exit_block);
            break;
        case Stmt::Break:
            jump(loops.back().exit);
            break;
        case Stmt::Continue:
            jump(loops.back().next);
            break;
        case Stmt::If:
        case Stmt::IfLet: {
            value(st.condition);
            const uint32_t from = current, join = block();
            current = block();
            edge(from, current);
            if (st.kind == Stmt::IfLet) {
                emit({Instruction::Kill, st.symbol});
            }
            statement(*st.body);
            edge(current, join);
            if (st.otherwise) {
                current = block();
                edge(from, current);
                statement(*st.otherwise);
                edge(current, join);
            } else {
                edge(from, join);
            }
            current = join;
            break;
        }
        case Stmt::While:
        case Stmt::For: {
            if (st.init) {
                statement(*st.init);
            }
            const uint32_t head = block();
            graph.blocks[head].loop_head = true;
            edge(current, head);
            current = head;
            value(st.condition);
            // No condition keeps the exit edge too (the old walk joined the exit set either way).
            const uint32_t body = block(), exit = block();
            edge(current, body);
            edge(current, exit);
            const uint32_t next = st.increment ? block() : head;
            loops.push_back({exit, next});
            current = body;
            statement(*st.body);
            edge(current, next);
            if (st.increment) {
                current = next;
                statement(*st.increment);
                edge(current, head);
            }
            loops.pop_back();
            current = exit;
            break;
        }
        }
        emit({Instruction::After, -1, nullptr, &st});
    }
};

using Live = std::vector<int>; // sorted symbols

void define(Live& live, int symbol) {
    auto at = std::lower_bound(live.begin(), live.end(), symbol);
    if (at != live.end() && *at == symbol) {
        live.erase(at);
    }
}
void use(Live& live, int symbol) {
    auto at = std::lower_bound(live.begin(), live.end(), symbol);
    if (at == live.end() || *at != symbol) {
        live.insert(at, symbol);
    }
}

// Runs one block backwards from `live` (its exit set); `record` writes the AST sets.
void transfer(const Block& block, Live& live, bool record) {
    for (auto it = block.instructions.rbegin(); it != block.instructions.rend(); ++it) {
        const auto& instruction = *it;
        switch (instruction.kind) {
        case Instruction::Evaluate:
            if (record) {
                instruction.expr->live_after = live;
            }
            if (instruction.symbol >= 0) {
                use(live, instruction.symbol);
            }
            break;
        case Instruction::Kill:
            define(live, instruction.symbol);
            break;
        case Instruction::Before:
            if (record) {
                instruction.stmt->live_before = live;
            }
            break;
        case Instruction::After:
            if (record) {
                instruction.stmt->live_after = live;
            }
            break;
        case Instruction::Arm:
            if (record) {
                instruction.arm->live_before = live;
            }
            for (int symbol : instruction.arm->symbols) {
                define(live, symbol);
            }
            break;
        }
    }
}

Live exit_set(const Graph& graph, const std::vector<Live>& entry, uint32_t index) {
    const auto& successors = graph.blocks[index].successors;
    if (successors.empty()) {
        return {};
    }
    Live out = entry[successors[0]];
    Live merged;
    for (size_t i = 1; i < successors.size(); ++i) {
        const auto& more = entry[successors[i]];
        merged.clear();
        std::set_union(out.begin(), out.end(), more.begin(), more.end(),
                       std::back_inserter(merged));
        out.swap(merged);
    }
    return out;
}

// Postorder of the forward graph (successors finish first), from the entry and then from every
// block it does not reach, so a backward pass sees a block's successors before the block except
// across back edges. Iterative: bodies have no nesting cap here.
std::vector<uint32_t> postorder_rank(const Graph& graph) {
    const auto count = static_cast<uint32_t>(graph.blocks.size());
    std::vector<uint32_t> rank(count, UINT32_MAX);
    std::vector<bool> seen(count, false);
    std::vector<std::pair<uint32_t, size_t>> stack;
    uint32_t next = 0;
    for (uint32_t root = 0; root < count; ++root) {
        if (seen[root]) {
            continue;
        }
        seen[root] = true;
        stack.emplace_back(root, 0);
        while (!stack.empty()) {
            auto& [at, child] = stack.back();
            const auto& successors = graph.blocks[at].successors;
            if (child < successors.size()) {
                const uint32_t to = successors[child++];
                if (!seen[to]) {
                    seen[to] = true;
                    stack.emplace_back(to, 0);
                }
                continue;
            }
            rank[at] = next++;
            stack.pop_back();
        }
    }
    return rank;
}
} // namespace

Graph build(Stmt& body) {
    Graph graph;
    Builder(graph).body(body);
    return graph;
}

LivenessWork liveness(Graph& graph, void (*charge)(uint64_t)) {
    const auto count = static_cast<uint32_t>(graph.blocks.size());
    LivenessWork work;
    work.blocks = count;
    for (const auto& block : graph.blocks) {
        work.instructions += block.instructions.size();
    }
    const auto rank = postorder_rank(graph);
    std::vector<uint32_t> by_rank(count);
    for (uint32_t index = 0; index < count; ++index) {
        by_rank[rank[index]] = index;
    }
    std::vector<Live> entry(count);
    std::vector<bool> queued(count, true);
    std::priority_queue<uint32_t, std::vector<uint32_t>, std::greater<>> queue;
    for (uint32_t r = 0; r < count; ++r) {
        queue.push(r);
    }
    while (!queue.empty()) {
        const uint32_t index = by_rank[queue.top()];
        queue.pop();
        queued[index] = false;
        const auto& block = graph.blocks[index];
        Live live = exit_set(graph, entry, index);
        transfer(block, live, false);
        ++work.visits;
        work.transfers += block.instructions.size();
        if (block.loop_head) {
            charge(live.size());
        }
        // Sets only grow (a union of growing sets through fixed gen / kill), so the chain is
        // finite: each re-run follows a strict growth of some successor's entry set.
        if (live != entry[index]) {
            entry[index] = std::move(live);
            for (uint32_t predecessor : block.predecessors) {
                if (!queued[predecessor]) {
                    queued[predecessor] = true;
                    queue.push(rank[predecessor]);
                }
            }
        }
    }
    for (uint32_t index = 0; index < count; ++index) {
        Live live = exit_set(graph, entry, index);
        transfer(graph.blocks[index], live, true);
    }
    return work;
}

} // namespace crux::borrow_cfg
