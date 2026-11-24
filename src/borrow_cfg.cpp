#include "borrow_cfg.hpp"

#include <algorithm>
#include <functional>
#include <iterator>
#include <utility>

namespace crux::borrow_cfg {
// A generic body is checked once for every instance: a type parameter (not `Copy`) or a
// generic struct / enum over one may need cleanup in some instance (`Box<own Item>`), while
// `needs_cleanup` is false for it here. References never need cleanup.
bool may_need_cleanup(const Type& t) {
    if (t.needs_cleanup()) {
        return true;
    }
    switch (t.form) {
    case Type::Parameter:
        return !(t.traits && t.traits->copyable);
    case Type::Named:
        return t.traits && t.traits->parametric;
    case Type::Optional:
    case Type::Array:
        return t.element && may_need_cleanup(*t.element);
    case Type::Result:
        return (t.element && may_need_cleanup(*t.element)) ||
               (t.error && may_need_cleanup(*t.error));
    default:
        return false;
    }
}

namespace {
constexpr uint32_t entry_block = 0;
constexpr uint32_t exit_block = 1;

// L5: the loop a `break` / `continue` jumps to: the innermost, or the labeled one the checker
// resolved (`loop_depth` indexes the same per-body loop stack).
template <class Loop> const Loop& target_loop(const std::vector<Loop>& loops, const Stmt& st) {
    return st.loop_depth >= 0 ? loops[static_cast<size_t>(st.loop_depth)] : loops.back();
}

// Lowers one body into blocks. Evaluation order is the old recursive liveness walk's, run
// forwards: arguments left to right, then the expression itself; statements record their
// Before point first and their After point last.
class Builder {
  public:
    explicit Builder(Graph& graph) : graph(graph) {
        graph.blocks.resize(2);
    }
    void body(Stmt& st) {
        statement(st);
        edge(current, exit_block);
        auto& a = graph.addressed;
        std::sort(a.begin(), a.end());
        a.erase(std::unique(a.begin(), a.end()), a.end());
    }

  private:
    struct Loop {
        uint32_t exit, next;
    };
    Graph& graph;
    uint32_t current = entry_block;
    std::vector<Loop> loops;
    // DF.3b K20 (D763): per open block, the bindings whose destructor may read their loans.
    std::vector<std::vector<int>> drops;

    // DF.3b K20 (D763): a value that holds loans and whose drop may read them (an own destructor,
    // or a field with one, see `Type::drop_reads_loans`) stays live to its scope end (no early end
    // of its loans). An owned field without a destructor cannot reach the loans.
    static bool drop_reads_loans(const Type& t) {
        return t.drop_reads_loans();
    }
    // The drops a jump out of `from` levels runs: one use per binding, innermost first.
    void drop_uses(size_t from) {
        for (size_t level = drops.size(); level-- > from;) {
            for (auto it = drops[level].rbegin(); it != drops[level].rend(); ++it) {
                emit({Instruction::Evaluate, *it});
            }
        }
    }

    // A (borrow-sparse.md D186): the local a loan path can start at, the root of `e` through
    // Member / Index / Dereference.
    void address_root(const Expr& e) {
        const Expr* at = &e;
        while ((at->kind == Expr::Member || at->kind == Expr::Index ||
                at->kind == Expr::Dereference) &&
               !at->args.empty() && at->args[0]) {
            at = at->args[0].get();
        }
        if ((at->kind == Expr::Name || at->kind == Expr::Temporary) && at->symbol >= 0) {
            graph.addressed.push_back(at->symbol);
        }
    }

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
    // L8 (D649): a guard runs after the bindings; its false edge reaches every later arm.
    template <class Arm> void arms(std::vector<std::unique_ptr<MatchArm>>& all, Arm&& arm_code) {
        const uint32_t from = current, join = block();
        std::vector<uint32_t> entries;
        for (size_t i = 0; i < all.size(); ++i) {
            entries.push_back(block());
            edge(from, entries.back());
        }
        for (size_t i = 0; i < all.size(); ++i) {
            auto& arm = all[i];
            current = entries[i];
            emit({Instruction::Arm, -1, nullptr, nullptr, arm.get()});
            if (arm->guard) {
                expression(*arm->guard, false);
                const uint32_t guarded = current;
                for (size_t j = i + 1; j < all.size(); ++j) {
                    edge(guarded, entries[j]);
                }
                current = block();
                edge(guarded, current);
            }
            arm_code(*arm);
            edge(current, join);
        }
        current = join;
    }

    void expression(Expr& e, bool address) {
        // `&` operand roots; D401: an `Index` base is held (a shared loan) while the index runs.
        if ((e.kind == Expr::Borrow || e.kind == Expr::Index) && !e.args.empty() && e.args[0]) {
            address_root(*e.args[0]);
        } else if (e.kind == Expr::Temporary && e.symbol >= 0) {
            graph.addressed.push_back(e.symbol);
        }
        if (e.kind == Expr::Match) {
            if (e.args[0]->type.reference()) {
                address_root(*e.args[0]);
            }
            expression(*e.args[0], false);
            arms(e.arms, [&](MatchArm& arm) { expression(*arm.expr, false); });
            emit({Instruction::Evaluate, -1, &e});
            return;
        }
        // A place under `&` (and the base of a member path under it) is addressed, not read.
        const bool child_address = (address && e.kind == Expr::Member) || e.kind == Expr::Borrow;
        if (e.operands_first && e.args.size() > 1) { // c7 slice 4: the borrow engine's order
            for (size_t i = 1; i < e.args.size(); ++i) {
                expression(*e.args[i], child_address);
            }
            expression(*e.args[0], child_address);
        } else {
            for (auto& arg : e.args) {
                expression(*arg, child_address);
            }
        }
        // R4b b7 (D745): `&t` of a ref struct reads t's loans (the reference carries them).
        const bool reads = e.kind == Expr::Name && e.link_name.empty() &&
                           e.type.contains_borrow() && (!address || e.type.ref_struct());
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
            drops.emplace_back();
            for (auto& inner : st.statements) {
                statement(*inner);
            }
            drop_uses(drops.size() - 1);
            drops.pop_back();
            break;
        case Stmt::Binding:
            value(st.expr);
            emit({Instruction::Kill, st.symbol});
            if (!drops.empty() && st.symbol >= 0 && drop_reads_loans(st.type)) {
                drops.back().push_back(st.symbol);
            }
            break;
        case Stmt::Assign:
            // D401: a projected target is reserved (a loan on its root).
            if (st.place && st.place->kind != Expr::Name) {
                address_root(*st.place);
            }
            if (st.value_first) { // c7 slice 4: the right side runs before the place
                value(st.expr);
                value(st.place, st.op == "=");
            } else {
                value(st.place, st.op == "=");
                value(st.expr);
            }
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
            // H2.1d: a statement call to a `never` fn leaves like `return` (nothing live after).
            if (st.kind == Stmt::Expression && st.expr->kind == Expr::Call && st.expr->terminates) {
                jump(exit_block);
            }
            break;
        case Stmt::Match:
            if (st.expr->args[0]->type.reference()) { // a borrowed scrutinee
                address_root(*st.expr->args[0]);
            }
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
            drop_uses(0);
            jump(exit_block);
            break;
        // Conservative (D763): every open level's drops, not only the loop's own levels (an
        // outer binding is used at its scope end anyway, which the loop exit reaches).
        case Stmt::Break:
            drop_uses(0);
            jump(target_loop(loops, st).exit);
            break;
        case Stmt::Continue:
            drop_uses(0);
            jump(target_loop(loops, st).next);
            break;
        case Stmt::If:
        case Stmt::IfLet: {
            if (st.kind == Stmt::IfLet && st.condition && st.condition->type.reference()) {
                address_root(*st.condition); // a borrowed scrutinee
            }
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

} // namespace

Graph build(Stmt& body) {
    Graph graph;
    Builder(graph).body(body);
    return graph;
}

namespace {
// Lowers one body into the forward graph. Scope levels follow the old recursive walk: a block
// statement, an `if let` binding, a `match` arm and a loop (its init) each open one level, and
// every jump out of a level closes it on the way (`return` closes nothing: no successor).
class ForwardBuilder {
  public:
    explicit ForwardBuilder(Forward& graph) : graph(graph) {
        graph.blocks.resize(1);
    }
    void body(const Stmt& st) {
        open();
        for (const auto& inner : st.statements) {
            statement(*inner);
        }
        emit({Step::End});
    }

  private:
    struct Loop {
        uint32_t exit, next;
        int level;
    };
    Forward& graph;
    uint32_t current = 0;
    int level = -1;
    std::vector<uint32_t> open_scopes; // graph.scopes index per level
    std::vector<Loop> loops;

    uint32_t block() {
        graph.blocks.emplace_back();
        return static_cast<uint32_t>(graph.blocks.size() - 1);
    }
    void edge(uint32_t from, uint32_t to) {
        auto& successors = graph.blocks[from].successors;
        graph.blocks[to].predecessors.push_back({from, static_cast<uint32_t>(successors.size())});
        successors.push_back(to);
    }
    void emit(Step step) {
        step.level = level;
        graph.blocks[current].steps.push_back(step);
    }
    void open() {
        ++level;
        graph.scopes.emplace_back();
        open_scopes.push_back(static_cast<uint32_t>(graph.scopes.size() - 1));
    }
    void declare(int symbol) {
        if (symbol >= 0) {
            graph.scopes[open_scopes.back()].push_back(symbol);
        }
    }
    // The call temporaries `e` materializes (Expr::Temporary) live in the scope that holds the
    // statement, as a binding does, so its Close step drops them (D105). Arms of a `match`
    // expression are walked too: their payload bindings close with the arm, their temporaries
    // with this scope.
    void temporaries(const Expr& e) {
        for (const auto& arg : e.args) {
            temporaries(*arg);
        }
        for (const auto& arm : e.arms) {
            if (arm->guard) {
                temporaries(*arm->guard);
            }
            if (arm->expr) {
                temporaries(*arm->expr);
            }
        }
        if (e.kind == Expr::Temporary) {
            declare(e.symbol);
        }
    }
    void temporaries(const std::unique_ptr<Expr>& e) {
        if (e) {
            temporaries(*e);
        }
    }
    void close_to(int target) { // closes levels (target, level], innermost first
        for (int at = level; at > target; --at) {
            const uint32_t scope = open_scopes[static_cast<size_t>(at)];
            Step step{Step::Close};
            step.scope = scope;
            step.count = static_cast<uint32_t>(graph.scopes[scope].size());
            graph.blocks[current].steps.push_back(step);
            graph.blocks[current].steps.back().level = at;
        }
    }
    void close() {
        close_to(level - 1);
        open_scopes.pop_back();
        --level;
    }
    void branch(ForwardBlock::Branch kind, const Stmt& st) {
        graph.blocks[current].branch = kind;
        graph.blocks[current].stmt = &st;
        graph.blocks[current].level = level;
    }
    void jump(uint32_t target, int target_level) {
        emit({Step::ClearHeld});
        close_to(target_level);
        edge(current, target);
        current = block();
    }
    void statements(const Stmt& block_statement) {
        for (const auto& inner : block_statement.statements) {
            statement(*inner);
        }
    }

    void statement(const Stmt& st) {
        emit({Step::Enter, 0, &st});
        switch (st.kind) {
        case Stmt::Block:
            open();
            statements(st);
            close();
            return;
        case Stmt::Binding:
            emit({Step::Simple, 0, &st});
            temporaries(st.expr);
            declare(st.symbol);
            return;
        case Stmt::Assign:
        case Stmt::Expression:
        case Stmt::Discard:
        case Stmt::Defer:
            emit({Step::Simple, 0, &st});
            temporaries(st.place);
            temporaries(st.expr);
            // H2.1d: a `never` call ends the path; no return-time obligation checks run, the
            // following code starts in a block without predecessors (unreachable).
            if (st.kind == Stmt::Expression && st.expr->kind == Expr::Call && st.expr->terminates) {
                current = block();
            }
            return;
        case Stmt::Return:
            emit({Step::Return, 0, &st});
            current = block();
            return;
        case Stmt::Break:
            jump(target_loop(loops, st).exit, target_loop(loops, st).level);
            return;
        case Stmt::Continue:
            jump(target_loop(loops, st).next, target_loop(loops, st).level);
            return;
        case Stmt::If:
        case Stmt::IfLet: {
            branch(ForwardBlock::If, st);
            temporaries(st.condition);
            const uint32_t from = current, yes = block(), join = block();
            edge(from, yes);
            current = yes;
            if (st.kind == Stmt::IfLet) {
                open();
                declare(st.symbol);
                statements(*st.body);
                close();
            } else {
                statement(*st.body);
            }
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
            emit({Step::Prune, 0, &st});
            return;
        }
        case Stmt::Match: {
            branch(ForwardBlock::Match, st);
            temporaries(*st.expr->args[0]);
            const uint32_t from = current, join = block();
            for (const auto& arm : st.expr->arms) {
                current = block();
                edge(from, current);
                open();
                for (int symbol : arm->symbols) {
                    declare(symbol);
                }
                if (arm->guard) {
                    Step guard{Step::ArmGuard};
                    guard.arm = arm.get();
                    emit(guard);
                    temporaries(*arm->guard);
                }
                if (arm->body) {
                    statements(*arm->body);
                } else {
                    Step step{Step::ArmExpr};
                    step.arm = arm.get();
                    emit(step);
                    temporaries(*arm->expr);
                }
                close();
                edge(current, join);
            }
            current = join;
            emit({Step::Prune, 0, &st});
            return;
        }
        case Stmt::While:
        case Stmt::For: {
            open();
            if (st.init) {
                statement(*st.init);
            }
            const uint32_t head = block();
            edge(current, head);
            current = head;
            graph.blocks[head].loop_head = true;
            branch(ForwardBlock::Loop, st);
            temporaries(st.condition);
            const uint32_t body = block(), exit = block();
            const uint32_t next = st.increment ? block() : head;
            edge(head, body);
            const auto& condition = st.condition;
            if (condition && (!condition->constant || !*condition->constant)) {
                edge(head, exit);
            }
            loops.push_back({exit, next, level});
            current = body;
            statement(*st.body);
            emit({Step::ClearHeld});
            edge(current, next);
            if (st.increment) {
                current = next;
                statement(*st.increment);
                emit({Step::ClearHeld});
                edge(current, head);
            }
            loops.pop_back();
            current = exit;
            close();
            emit({Step::Prune, 0, &st});
            return;
        }
        }
    }
};
} // namespace

Forward build_forward(const Stmt& body) {
    Forward graph;
    ForwardBuilder(graph).body(body);
    return graph;
}

std::vector<uint32_t> forward_rank(const Forward& graph) {
    const auto count = static_cast<uint32_t>(graph.blocks.size());
    std::vector<uint32_t> order;
    std::vector<bool> seen(count, false);
    std::vector<std::pair<uint32_t, size_t>> stack{{0, 0}};
    seen[0] = true;
    while (!stack.empty()) {
        auto& [at, child] = stack.back();
        const auto& successors = graph.blocks[at].successors;
        if (child < successors.size()) {
            const uint32_t to = successors[successors.size() - 1 - child++];
            if (!seen[to]) {
                seen[to] = true;
                stack.emplace_back(to, 0);
            }
            continue;
        }
        order.push_back(at);
        stack.pop_back();
    }
    std::vector<uint32_t> rank(count, UINT32_MAX);
    for (size_t i = 0; i < order.size(); ++i) {
        rank[order[i]] = static_cast<uint32_t>(order.size() - 1 - i);
    }
    return rank;
}

} // namespace crux::borrow_cfg
