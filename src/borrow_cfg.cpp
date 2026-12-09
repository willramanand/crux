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

int chain_root(const Expr& e) {
    const Expr* at = &e;
    while ((at->kind == Expr::Member || at->kind == Expr::Index || at->kind == Expr::Dereference) &&
           !at->args.empty() && at->args[0]) {
        at = at->args[0].get();
    }
    return at->kind == Expr::Name && at->link_name.empty() ? at->symbol : -1;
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
        collect_referents(st);
        statement(st);
        edge(current, exit_block);
        finalize();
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
    std::vector<std::pair<uint32_t, Instruction>> staged_instrs;
    std::vector<std::pair<uint32_t, uint32_t>> staged_edges;
    // DF.3b K20 (D763): per open level (block, `if let` binding, `match` arm, loop), the bindings
    // and call temporaries whose destructor may read their loans. Levels mirror ForwardBuilder's
    // scopes, so each use sits where the value is dropped.
    std::vector<std::vector<int>> drops;
    // The level a call temporary (Expr::Temporary) of the current statement drops with: the
    // statement's own level, or a `match` statement arm's (D764).
    size_t temp_level = 0;
    // D765: the root local of the current assignment's place (written, not read, under `&`).
    const Expr* assign_root = nullptr;
    // DF.3b slice 7 (D769): per borrow-carrying local, the borrow-carrying locals it may refer to
    // (`let rr = &r`, also through copies `let r2 = rr`): each use of it also uses them, so the
    // loans r holds stay live while rr can reach them. Collected before the walk (loops).
    std::vector<std::vector<int>> referents;

    // Adds to `out` the locals a value of `e` may refer to: the borrow-carrying roots of its `&`
    // operands and the referents of every local it reads.
    void referent_roots(const Expr& e, std::vector<int>& out) const {
        const auto add = [&out](int symbol) {
            if (std::find(out.begin(), out.end(), symbol) == out.end()) {
                out.push_back(symbol);
            }
        };
        // A view of a place (`xs[a..b]`, `&xs[..]`, the `for (x in xs)` view) borrows its base
        // like `&xs` does: without it, reads through the view never kept xs's loans live.
        if ((e.kind == Expr::Borrow || e.kind == Expr::Subslice) && !e.args.empty() && e.args[0]) {
            const Expr* root = e.args[0].get();
            while ((root->kind == Expr::Member || root->kind == Expr::Index ||
                    root->kind == Expr::Subslice) &&
                   !root->args.empty() && root->args[0]) {
                root = root->args[0].get();
            }
            if (root->kind == Expr::Name && root->link_name.empty() && root->symbol >= 0 &&
                root->type.contains_borrow()) {
                add(root->symbol);
            }
        }
        if (e.kind == Expr::Name && e.link_name.empty() && e.symbol >= 0 &&
            static_cast<size_t>(e.symbol) < referents.size()) {
            for (const int symbol : referents[static_cast<size_t>(e.symbol)]) {
                add(symbol);
            }
        }
        if (e.kind == Expr::Integer) {
            return;
        }
        for (const auto& arg : e.args) {
            if (arg) {
                referent_roots(*arg, out);
            }
        }
        for (const auto& arm : e.arms) {
            if (arm && arm->expr) {
                referent_roots(*arm->expr, out);
            }
        }
    }
    // The (target, value) pairs of borrow-carrying bindings and assignments to a local, in `st`.
    static void referent_sources(Stmt& st, std::vector<std::pair<int, const Expr*>>& out) {
        if (st.kind == Stmt::Binding && st.symbol >= 0 && st.expr && st.type.contains_borrow()) {
            out.emplace_back(st.symbol, st.expr.get());
        } else if (st.kind == Stmt::Assign && st.place && st.place->kind == Expr::Name &&
                   st.place->symbol >= 0 && st.expr && st.place->type.contains_borrow()) {
            out.emplace_back(st.place->symbol, st.expr.get());
        }
        for (auto& inner : st.statements) {
            referent_sources(*inner, out);
        }
        for (Stmt* child : {st.body.get(), st.otherwise.get(), st.init.get(), st.increment.get()}) {
            if (child) {
                referent_sources(*child, out);
            }
        }
        // Arm bodies of every `match` in the statement's expressions (RF2.d.2, D1068: a value
        // match's leaving block arm may bind or assign a local too).
        for (Expr* e : {st.expr.get(), st.condition.get(), st.place.get()}) {
            if (e) {
                arm_sources(*e, out);
            }
        }
    }
    static void arm_sources(Expr& e, std::vector<std::pair<int, const Expr*>>& out) {
        for (auto& arg : e.args) {
            if (arg) {
                arm_sources(*arg, out);
            }
        }
        for (auto& arm : e.arms) {
            if (!arm) {
                continue;
            }
            if (arm->body) {
                referent_sources(*arm->body, out);
            }
            if (arm->guard) {
                arm_sources(*arm->guard, out);
            }
            if (arm->expr) {
                arm_sources(*arm->expr, out);
            }
        }
    }
    void collect_referents(Stmt& body) {
        std::vector<std::pair<int, const Expr*>> sources;
        referent_sources(body, sources);
        bool changed = !sources.empty();
        while (changed) { // a fixpoint: a loop body may copy rr before its later `rr = &r`
            changed = false;
            for (const auto& [target, value] : sources) {
                std::vector<int> found;
                referent_roots(*value, found);
                if (referents.size() <= static_cast<size_t>(target)) {
                    referents.resize(static_cast<size_t>(target) + 1);
                }
                auto& slot = referents[static_cast<size_t>(target)];
                for (const int symbol : found) {
                    if (symbol != target &&
                        std::find(slot.begin(), slot.end(), symbol) == slot.end()) {
                        slot.push_back(symbol);
                        changed = true;
                    }
                }
            }
        }
        const size_t ref_count = referents.size();
        graph.referent_offsets.resize(ref_count);
        graph.referent_counts.resize(ref_count);
        uint32_t total_refs = 0;
        for (size_t i = 0; i < ref_count; ++i) {
            graph.referent_offsets[i] = total_refs;
            const auto sz = static_cast<uint32_t>(referents[i].size());
            graph.referent_counts[i] = sz;
            total_refs += sz;
        }
        graph.referent_data.reserve(total_refs);
        for (const auto& row : referents) {
            graph.referent_data.insert(graph.referent_data.end(), row.begin(), row.end());
        }
    }

    // Opens a drop level holding `symbols` (those whose drop reads loans), runs `code`, then uses
    // them at the level's end.
    template <class Code>
    void drop_level(const std::vector<int>& symbols, const std::vector<Type>& types, Code&& code) {
        drops.emplace_back();
        for (size_t i = 0; i < symbols.size() && i < types.size(); ++i) {
            if (symbols[i] >= 0 && drop_reads_loans(types[i])) {
                drops.back().push_back(symbols[i]);
            }
        }
        code();
        drop_uses(drops.size() - 1);
        drops.pop_back();
    }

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
        graph.blocks[from].succ_count++;
        graph.blocks[to].pred_count++;
        staged_edges.emplace_back(from, to);
    }
    void emit(Instruction instruction) {
        graph.blocks[current].instr_count++;
        staged_instrs.emplace_back(current, instruction);
    }
    void finalize() {
        const size_t n_blocks = graph.blocks.size();
        uint32_t instr_total = 0;
        uint32_t succ_total = 0;
        uint32_t pred_total = 0;
        for (size_t b = 0; b < n_blocks; ++b) {
            auto& blk = graph.blocks[b];
            blk.instr_begin = instr_total;
            instr_total += blk.instr_count;
            blk.succ_begin = succ_total;
            succ_total += blk.succ_count;
            blk.pred_begin = pred_total;
            pred_total += blk.pred_count;
        }
        graph.instructions.resize(instr_total);
        graph.successors.resize(succ_total);
        graph.predecessors.resize(pred_total);
        std::vector<uint32_t> instr_cursor(n_blocks);
        std::vector<uint32_t> succ_cursor(n_blocks);
        std::vector<uint32_t> pred_cursor(n_blocks);
        for (size_t b = 0; b < n_blocks; ++b) {
            instr_cursor[b] = graph.blocks[b].instr_begin;
            succ_cursor[b] = graph.blocks[b].succ_begin;
            pred_cursor[b] = graph.blocks[b].pred_begin;
        }
        for (const auto& [b, ins] : staged_instrs) {
            graph.instructions[instr_cursor[b]++] = ins;
        }
        for (const auto& [from, to] : staged_edges) {
            graph.successors[succ_cursor[from]++] = to;
            graph.predecessors[pred_cursor[to]++] = from;
        }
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
    // D764 (K20): an arm's drop-reading bindings are used at the arm's end and before a false
    // guard leaves; a statement arm's temporaries drop with the arm, an expression arm's with
    // the enclosing statement.
    template <class Arm>
    void arms(std::vector<AstPtr<MatchArm>>& all, bool statement_arm, Arm&& arm_code) {
        const uint32_t from = current, join = block();
        std::vector<uint32_t> entries;
        for (size_t i = 0; i < all.size(); ++i) {
            entries.push_back(block());
            edge(from, entries.back());
        }
        const size_t outer_temp_level = temp_level;
        for (size_t i = 0; i < all.size(); ++i) {
            auto& arm = all[i];
            current = entries[i];
            emit({Instruction::Arm, -1, nullptr, nullptr, arm.get()});
            drop_level(arm->symbols, arm->types, [&] {
                if (statement_arm) {
                    temp_level = drops.size() - 1;
                }
                if (arm->guard) {
                    expression(*arm->guard, false);
                    drop_uses(drops.size() - 1);
                    const uint32_t guarded = current;
                    for (size_t j = i + 1; j < all.size(); ++j) {
                        edge(guarded, entries[j]);
                    }
                    current = block();
                    edge(guarded, current);
                }
                arm_code(*arm);
            });
            temp_level = outer_temp_level;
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
        // D764 (K20): a call temporary whose drop reads its loans is used where it drops.
        const bool temporary_drop = e.kind == Expr::Temporary && e.symbol >= 0 &&
                                    temp_level < drops.size() && drop_reads_loans(e.type);
        if (temporary_drop) {
            drops[temp_level].push_back(e.symbol);
        }
        if (e.kind == Expr::Match) {
            if (e.args[0]->type.reference()) {
                address_root(*e.args[0]);
            }
            expression(*e.args[0], false);
            arms(e.arms, false, [&](MatchArm& arm) {
                if (arm.body && arm.expr) {
                    // D1107: an `if` arm's statements, in the arm's drop level, then its value.
                    for (auto& inner : arm.body->statements) {
                        statement(*inner);
                    }
                } else if (arm.body) { // RF2.d.2 (D1068): a leaving block arm
                    statement(*arm.body);
                }
                if (arm.expr) {
                    expression(*arm.expr, false);
                    if (arm.terminates) { // D1107: a `never` call value leaves
                        jump(exit_block);
                    }
                }
            });
            emit({Instruction::Evaluate, -1, &e});
            return;
        }
        if (e.kind == Expr::Integer) {
            emit({Instruction::Evaluate, -1, &e});
            return;
        }
        // A place under `&` (and the base of a member path under it) is addressed, not read.
        const bool child_address = (address && e.kind == Expr::Member) || e.kind == Expr::Borrow;
        // PF1.b (D1036): a borrowed element read takes the array's loans after the index ran, so
        // the base is read (live) until then.
        const bool index_last =
            e.kind == Expr::Index && e.args.size() > 1 && e.type.contains_borrow();
        if ((e.operands_first || index_last) && e.args.size() > 1) { // c7 slice 4: engine order
            for (size_t i = 1; i < e.args.size(); ++i) {
                expression(*e.args[i], child_address);
            }
            expression(*e.args[0], child_address);
        } else {
            for (auto& arg : e.args) {
                expression(*arg, child_address);
            }
        }
        // R4b b7 (D745) + D765: `&t` of any borrow-carrying value (ref struct, reference, view)
        // reads t's loans (the reference carries them); an assignment's target root does not
        // (it is overwritten), unless it is a ref struct (as before).
        const bool reads = e.kind == Expr::Name && e.link_name.empty() &&
                           e.type.contains_borrow() &&
                           (!address || e.type.ref_struct() || &e != assign_root);
        // D769: a read of rr, and every level of a place chain rooted at it (`(*rr).a`), reads
        // r's loans; used before the level's record point, where the forward pass touches r, so
        // r is pruned at the chain's outermost level when that was its last use.
        const int root =
            e.kind == Expr::Name ? (reads ? e.symbol : -1)
            : e.kind == Expr::Member || e.kind == Expr::Dereference || e.kind == Expr::Index
                ? chain_root(e)
                : -1;
        if (root >= 0 && static_cast<size_t>(root) < referents.size()) {
            for (const int symbol : referents[static_cast<size_t>(root)]) {
                emit({Instruction::Evaluate, symbol});
            }
        }
        emit({Instruction::Evaluate, reads ? e.symbol : -1, &e});
        if (e.kind == Expr::Try) { // the failure edge returns; nothing is live at the exit
            const uint32_t next = block();
            edge(current, exit_block);
            edge(current, next);
            current = next;
        }
    }

    // An assignment's place; its member-path root is written, not read (D765).
    void assign_place(Stmt& st) {
        const Expr* root = st.place.get();
        while (root && root->kind == Expr::Member && !root->args.empty()) {
            root = root->args[0].get();
        }
        assign_root = root;
        value(st.place, st.op == "=");
        assign_root = nullptr;
    }
    void statement(Stmt& st) {
        const size_t outer_temp_level = temp_level;
        if (!drops.empty()) {
            temp_level = drops.size() - 1;
        }
        statement_body(st);
        temp_level = outer_temp_level;
    }
    void statement_body(Stmt& st) {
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
                assign_place(st);
            } else {
                assign_place(st);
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
            // D764: a statement arm's bindings and its guard / expression temporaries drop with
            // the arm (ForwardBuilder opens one scope per arm).
            arms(st.expr->arms, true, [&](MatchArm& arm) {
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
                // D764: the binding drops at the body's end (its own level).
                drop_level({st.symbol}, {st.type}, [&] { statement(*st.body); });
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
            break;
        }
        case Stmt::While:
        case Stmt::For: {
            // D764: the init binding and condition temporaries drop at the loop exit (one level).
            drops.emplace_back();
            temp_level = drops.size() - 1;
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
            drop_uses(drops.size() - 1);
            drops.pop_back();
            break;
        }
        case Stmt::ConstFor: {
            if (st.body) {
                drops.emplace_back();
                temp_level = drops.size() - 1;
                const uint32_t head = block();
                graph.blocks[head].loop_head = true;
                edge(current, head);
                current = head;
                const uint32_t body = block(), exit = block();
                edge(current, body);
                edge(current, exit);
                loops.push_back({exit, head});
                current = body;
                emit({Instruction::Kill, st.symbol});
                drop_level({st.symbol}, {st.type}, [&] { statement(*st.body); });
                edge(current, head);
                loops.pop_back();
                current = exit;
                drop_uses(drops.size() - 1);
                drops.pop_back();
                break;
            }
            drops.emplace_back();
            temp_level = drops.size() - 1;
            const uint32_t exit = block();
            for (size_t i = 0; i < st.statements.size(); ++i) {
                const bool last = i + 1 == st.statements.size();
                const uint32_t next = last ? exit : block();
                loops.push_back({exit, next});
                statement(*st.statements[i]);
                edge(current, next);
                loops.pop_back();
                if (!last) {
                    current = next;
                }
            }
            if (st.statements.empty()) {
                edge(current, exit);
            }
            current = exit;
            drop_uses(drops.size() - 1);
            drops.pop_back();
            break;
        }
        }
        emit({Instruction::After, -1, nullptr, &st});
    }
};

} // namespace

void build_into(Stmt& body, Graph& out) {
    out.clear();
    Builder(out).body(body);
}

Graph build(Stmt& body) {
    Graph graph;
    build_into(body, graph);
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
        finalize();
    }

  private:
    struct Loop {
        uint32_t exit, next;
        int level;
    };
    struct StagedEdge {
        uint32_t from, to, index;
    };
    Forward& graph;
    uint32_t current = 0;
    int level = -1;
    std::vector<uint32_t> open_scopes; // scope index per level
    std::vector<uint32_t> scope_counts;
    std::vector<std::pair<uint32_t, int>> staged_scopes;
    std::vector<std::pair<uint32_t, Step>> staged_steps;
    std::vector<StagedEdge> staged_edges;
    std::vector<Loop> loops;

    uint32_t block() {
        graph.blocks.emplace_back();
        return static_cast<uint32_t>(graph.blocks.size() - 1);
    }
    void edge(uint32_t from, uint32_t to) {
        const uint32_t index = graph.blocks[from].succ_count++;
        graph.blocks[to].pred_count++;
        staged_edges.push_back({from, to, index});
    }
    void emit(Step step) {
        step.level = level;
        graph.blocks[current].step_count++;
        staged_steps.emplace_back(current, step);
    }
    void open() {
        ++level;
        scope_counts.push_back(0);
        open_scopes.push_back(static_cast<uint32_t>(scope_counts.size() - 1));
    }
    void declare(int symbol) {
        if (symbol >= 0) {
            const uint32_t scope = open_scopes.back();
            scope_counts[scope]++;
            staged_scopes.emplace_back(scope, symbol);
        }
    }
    // The call temporaries `e` materializes (Expr::Temporary) live in the scope that holds the
    // statement, as a binding does, so its Close step drops them (D105). Arms of a `match`
    // expression are walked too: their payload bindings close with the arm, their temporaries
    // with this scope.
    void temporaries(const Expr& e) {
        if (e.kind == Expr::Integer) {
            return;
        }
        for (const auto& arg : e.args) {
            temporaries(*arg);
        }
        for (const auto& arm : e.arms) {
            if (arm->guard) {
                temporaries(*arm->guard);
            }
            // RF2.d.2 (D1068): a leaving block arm of a value match (straight-line statements
            // ending in `return` / panic): its bindings and temporaries join this scope. D1107:
            // an `if` arm's statements run before its value.
            if (arm->body) {
                for (const auto& st : arm->body->statements) {
                    if (!st) {
                        continue;
                    }
                    temporaries(st->place);
                    temporaries(st->expr);
                    if (st->kind == Stmt::Binding) {
                        declare(st->symbol);
                    }
                }
            }
            if (arm->expr) {
                temporaries(*arm->expr);
            }
        }
        if (e.kind == Expr::Temporary) {
            declare(e.symbol);
        }
    }
    void temporaries(const E& e) {
        if (e) {
            temporaries(*e);
        }
    }
    void close_to(int target) { // closes levels (target, level], innermost first
        for (int at = level; at > target; --at) {
            const uint32_t scope = open_scopes[static_cast<size_t>(at)];
            Step step{Step::Close};
            step.scope = scope;
            step.count = scope_counts[scope];
            step.level = at;
            graph.blocks[current].step_count++;
            staged_steps.emplace_back(current, step);
        }
    }
    void finalize() {
        const size_t n_blocks = graph.blocks.size();
        uint32_t step_total = 0;
        uint32_t succ_total = 0;
        uint32_t pred_total = 0;
        for (size_t b = 0; b < n_blocks; ++b) {
            auto& blk = graph.blocks[b];
            blk.step_begin = step_total;
            step_total += blk.step_count;
            blk.succ_begin = succ_total;
            succ_total += blk.succ_count;
            blk.pred_begin = pred_total;
            pred_total += blk.pred_count;
        }
        graph.steps.resize(step_total);
        graph.successors.resize(succ_total);
        graph.predecessors.resize(pred_total);
        std::vector<uint32_t> step_cursor(n_blocks);
        std::vector<uint32_t> succ_cursor(n_blocks);
        std::vector<uint32_t> pred_cursor(n_blocks);
        for (size_t b = 0; b < n_blocks; ++b) {
            step_cursor[b] = graph.blocks[b].step_begin;
            succ_cursor[b] = graph.blocks[b].succ_begin;
            pred_cursor[b] = graph.blocks[b].pred_begin;
        }
        for (const auto& [b, step] : staged_steps) {
            graph.steps[step_cursor[b]++] = step;
        }
        for (const auto& e : staged_edges) {
            graph.successors[succ_cursor[e.from]++] = e.to;
            graph.predecessors[pred_cursor[e.to]++] = {e.from, e.index};
        }
        const size_t n_scopes = scope_counts.size();
        graph.scope_offsets.resize(n_scopes);
        graph.scope_counts = std::move(scope_counts);
        uint32_t scope_total = 0;
        for (size_t s = 0; s < n_scopes; ++s) {
            graph.scope_offsets[s] = scope_total;
            scope_total += graph.scope_counts[s];
        }
        graph.scope_data.resize(scope_total);
        std::vector<uint32_t> scope_cursor = graph.scope_offsets;
        for (const auto& [sc, sym] : staged_scopes) {
            graph.scope_data[scope_cursor[sc]++] = sym;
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
        case Stmt::ConstFor: {
            if (st.body) {
                open();
                const uint32_t head = block();
                edge(current, head);
                current = head;
                graph.blocks[head].loop_head = true;
                branch(ForwardBlock::Loop, st);
                const uint32_t body = block(), exit = block();
                edge(head, body);
                edge(head, exit);
                loops.push_back({exit, head, level});
                current = body;
                open();
                declare(st.symbol);
                statement(*st.body);
                close();
                emit({Step::ClearHeld});
                edge(current, head);
                loops.pop_back();
                current = exit;
                close();
                emit({Step::Prune, 0, &st});
                return;
            }
            open();
            const uint32_t exit = block();
            for (size_t i = 0; i < st.statements.size(); ++i) {
                const bool last = i + 1 == st.statements.size();
                const uint32_t next = last ? exit : block();
                loops.push_back({exit, next, level});
                statement(*st.statements[i]);
                emit({Step::ClearHeld});
                edge(current, next);
                loops.pop_back();
                if (!last) {
                    current = next;
                }
            }
            if (st.statements.empty()) {
                edge(current, exit);
            }
            current = exit;
            close();
            emit({Step::Prune, 0, &st});
            return;
        }
        }
    }
};
} // namespace

void build_forward_into(const Stmt& body, Forward& out) {
    out.clear();
    ForwardBuilder(out).body(body);
}

Forward build_forward(const Stmt& body) {
    Forward graph;
    build_forward_into(body, graph);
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
        const auto successors = graph.block_successors(at);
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
