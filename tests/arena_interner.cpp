#include "arena.hpp"
#include "borrow_cfg.hpp"
#include "crux.hpp"
#include "interner.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace crux;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::cerr << "FAIL at line " << __LINE__ << ": " #cond "\n";                           \
            std::abort();                                                                          \
        }                                                                                          \
    } while (false)

namespace {

void check_preseeded_builtins() {
    static_assert(sizeof(InternedString) == 4);
    static_assert(sizeof(TypeName) == sizeof(uintptr_t));
    static_assert(sizeof(CompactString) == 4);
    static_assert(sizeof(AstPtr<Expr>) == sizeof(void*));
    static_assert(sizeof(AstPtr<Stmt>) == sizeof(void*));
    static_assert(sizeof(AstPtr<MatchArm>) == sizeof(void*));

    const InternedString empty;
    CHECK(empty.empty());
    CHECK(empty.id() == kEmptySymbolId);
    CHECK(empty == "");
    CHECK(empty.str().empty());

    const TypeName& v = TypeName::void_name();
    CHECK(v.is_interned());
    CHECK(v.symbol_id() == kVoidSymbolId);
    CHECK(v == "void");
    CHECK(v.shares(TypeName("void")));
    CHECK(v == InternedString("void"));

    const char* builtins[] = {"void", "bool", "i8",   "i16",   "i32",  "i64", "i128",
                              "u8",   "u16",  "u32",  "u64",   "u128", "f16", "bf16",
                              "f32",  "f64",  "char", "isize", "usize"};
    for (uint32_t i = 0; i < 19; ++i) {
        const TypeName tn(builtins[i]);
        CHECK(tn.is_interned());
        CHECK(tn.symbol_id() == i + 1);
        CHECK(tn == builtins[i]);
    }
    CHECK(StringInterner::instance().size() >= 1 + kBuiltinSymbolCount);

    // StringUnorderedMap transparent lookup compatibility with InternedString & TypeName.
    StringUnorderedMap<int> map;
    map["alpha"] = 42;
    const InternedString alpha("alpha");
    CHECK(map.find(alpha) != map.end());
    CHECK(map.find(alpha)->second == 42);
    CHECK(alpha.starts_with("al") && alpha.ends_with("pha"));
    CHECK(alpha.starts_with('a') && alpha.ends_with('a'));
    CHECK(alpha + "_tail" == "alpha_tail");
}

void check_pointer_stability_and_pages() {
    constexpr size_t count = 10000; // Spans multiple 4096-slot pages
    std::vector<InternedString> handles;
    std::vector<const std::string*> addrs;
    handles.reserve(count);
    addrs.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        const std::string text = "phase9_stable_sym_" + std::to_string(i);
        const InternedString s(text);
        handles.push_back(s);
        addrs.push_back(&s.str());
    }
    for (size_t i = 0; i < count; ++i) {
        const std::string text = "phase9_stable_sym_" + std::to_string(i);
        const InternedString again(text);
        CHECK(again.id() == handles[i].id());
        CHECK(&again.str() == addrs[i]);
        CHECK(*addrs[i] == text);
    }
}

void check_multithread_interner() {
    constexpr int kThreads = 8;
    constexpr int kShared = 600;
    constexpr int kPerThreadUnique =
        4500; // > kTlsCacheSize to force TLS evictions + page expansion

    std::vector<std::vector<SymbolId>> shared_ids(kThreads, std::vector<SymbolId>(kShared, 0));
    std::atomic<bool> start{false};
    std::vector<std::thread> workers;
    workers.reserve(kThreads);

    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t]() {
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            std::vector<std::pair<SymbolId, std::string>> unique_records;
            unique_records.reserve(kPerThreadUnique);
            for (int i = 0; i < kPerThreadUnique; ++i) {
                const int s_idx = (i * 7 + t) % kShared;
                const std::string shared_str = "mt_shared_" + std::to_string(s_idx);
                const InternedString sh(shared_str);
                if (shared_ids[static_cast<size_t>(t)][static_cast<size_t>(s_idx)] == 0) {
                    shared_ids[static_cast<size_t>(t)][static_cast<size_t>(s_idx)] = sh.id();
                } else {
                    CHECK(shared_ids[static_cast<size_t>(t)][static_cast<size_t>(s_idx)] ==
                          sh.id());
                }
                CHECK(sh.str() == shared_str);

                const std::string uniq_str =
                    "mt_uniq_" + std::to_string(t) + "_" + std::to_string(i);
                const InternedString uq(uniq_str);
                CHECK(uq.str() == uniq_str);
                unique_records.emplace_back(uq.id(), uniq_str);
            }
            for (const auto& [id, text] : unique_records) {
                CHECK(StringInterner::instance().str(id) == text);
                CHECK(InternedString(text).id() == id);
            }
        });
    }
    start.store(true, std::memory_order_release);
    for (auto& w : workers) {
        w.join();
    }
    for (int i = 0; i < kShared; ++i) {
        const SymbolId expected = shared_ids[0][static_cast<size_t>(i)];
        CHECK(expected != 0);
        for (int t = 1; t < kThreads; ++t) {
            CHECK(shared_ids[static_cast<size_t>(t)][static_cast<size_t>(i)] == expected);
        }
    }
}

void check_arena_and_to_shared_expr() {
    std::shared_ptr<Expr> surviving_from_arena;
    std::shared_ptr<Expr> surviving_mixed;
    std::shared_ptr<Expr> surviving_zero_copy;
    const Expr* zero_copy_raw = nullptr;

    {
        auto arena = std::make_shared<AstArena>();
        Module m;
        m.arena = arena;
        {
            AstArenaScope scope(arena.get());
            // Allocate > 300 nodes across multiple 128-entry slabs.
            auto root = make_stmt();
            root->kind = Stmt::Block;
            CHECK(root.is_arena());
            for (int i = 0; i < 300; ++i) {
                auto st = make_stmt();
                st->kind = Stmt::Expression;
                auto ex = make_expr();
                ex->kind = Expr::Integer;
                ex->text = std::to_string(i);
                CHECK(st.is_arena() && ex.is_arena());
                st->expr = std::move(ex);
                root->statements.push_back(std::move(st));
            }
            const Expr* raw_before_move = root->statements[0]->expr.get();
            m.embeds.push_back({const_cast<Expr*>(raw_before_move), 0});
            Module moved = std::move(m);
            CHECK(moved.embeds[0].node == raw_before_move);
            CHECK(moved.embeds[0].node->text == "0");

            // Arena Expr -> to_shared_expr must deep-clone to heap.
            auto a_parent = make_expr();
            a_parent->kind = Expr::Call;
            a_parent->link_name = "callee_link";
            auto a_child = make_expr();
            a_child->kind = Expr::Name;
            a_child->text = "x";
            auto arm = make_match_arm();
            arm->variant = ".ok";
            arm->target_conditions = {{"os", "linux", Span{1, 5}, {}, TargetPredicate::Leaf}};
            arm->expr = make_expr();
            arm->expr->kind = Expr::Boolean;
            arm->expr->text = "true";
            a_parent->args.push_back(std::move(a_child));
            a_parent->arms.push_back(std::move(arm));
            CHECK(a_parent.is_arena());
            surviving_from_arena = to_shared_expr(std::move(a_parent));
            CHECK(surviving_from_arena != nullptr);
            CHECK(!surviving_from_arena->args[0].is_arena());
            CHECK(!surviving_from_arena->arms[0].is_arena());
            CHECK(!surviving_from_arena->arms[0]->expr.is_arena());
            CHECK(surviving_from_arena->arms[0]->target_conditions.size() == 1);
            CHECK(surviving_from_arena->arms[0]->target_conditions[0].value == "linux");

            // Heap root with arena child -> to_shared_expr must clone subtree cleanly.
            E mixed;
            {
                AstArenaPauseGuard pause;
                mixed = make_expr();
                CHECK(!mixed.is_arena());
            }
            mixed->kind = Expr::Binary;
            mixed->text = "+";
            auto arena_rhs = make_expr();
            arena_rhs->kind = Expr::Integer;
            arena_rhs->text = "7";
            CHECK(arena_rhs.is_arena());
            mixed->args.push_back(std::move(arena_rhs));
            surviving_mixed = to_shared_expr(std::move(mixed));
            CHECK(surviving_mixed && !surviving_mixed->args[0].is_arena());
            CHECK(surviving_mixed->args[0]->text == "7");

            // Heap root with heap child -> zero-copy transfer.
            {
                AstArenaPauseGuard pause;
                auto pure_heap = make_expr();
                pure_heap->kind = Expr::Integer;
                pure_heap->text = "99";
                zero_copy_raw = pure_heap.get();
                surviving_zero_copy = to_shared_expr(std::move(pure_heap));
                CHECK(surviving_zero_copy.get() == zero_copy_raw);
            }

            moved.functions.push_back(Function{});
            moved.functions.back().body = std::move(root);
        }
        // Scope exits & moved Module + arena destroy cleanly here.
    }

    // Surviving shared_ptr<Expr>s must remain valid after arena is destroyed.
    CHECK(surviving_from_arena->link_name == "callee_link");
    CHECK(surviving_from_arena->args[0]->text == "x");
    CHECK(surviving_from_arena->arms[0]->expr->text == "true");
    CHECK(surviving_mixed->args[0]->text == "7");
    CHECK(surviving_zero_copy->text == "99");
}

void check_borrow_cfg_csr() {
    auto body = make_stmt();
    body->kind = Stmt::Block;

    auto b0 = make_stmt();
    b0->kind = Stmt::Binding;
    b0->name = "x";
    b0->symbol = 0;
    b0->type = Type{"i32"};
    b0->expr = make_expr();
    b0->expr->kind = Expr::Integer;
    b0->expr->text = "1";
    body->statements.push_back(std::move(b0));

    auto cond = make_expr();
    cond->kind = Expr::Boolean;
    cond->text = "true";

    auto then_blk = make_stmt();
    then_blk->kind = Stmt::Block;
    auto ret = make_stmt();
    ret->kind = Stmt::Return;
    then_blk->statements.push_back(std::move(ret));

    auto else_blk = make_stmt();
    else_blk->kind = Stmt::Block;

    auto if_st = make_stmt();
    if_st->kind = Stmt::If;
    if_st->condition = std::move(cond);
    if_st->body = std::move(then_blk);
    if_st->otherwise = std::move(else_blk);
    body->statements.push_back(std::move(if_st));

    borrow_cfg::Graph g;
    borrow_cfg::build_into(*body, g);
    CHECK(g.blocks.size() >= 4);
    size_t instr_sum = 0;
    for (uint32_t b = 0; b < g.blocks.size(); ++b) {
        instr_sum += g.block_instructions(b).size();
        for (const uint32_t succ : g.block_successors(b)) {
            const auto preds = g.block_predecessors(succ);
            bool found = false;
            for (const uint32_t p : preds) {
                if (p == b) {
                    found = true;
                }
            }
            CHECK(found);
        }
    }
    CHECK(instr_sum == g.instructions.size());

    // Reuse the same Graph via build_into.
    borrow_cfg::build_into(*body, g);
    CHECK(g.blocks.size() >= 4);

    borrow_cfg::Forward f;
    borrow_cfg::build_forward_into(*body, f);
    CHECK(f.blocks.size() >= 4);
    CHECK(f.scope_counts.size() >= 1);
    const auto ranks = borrow_cfg::forward_rank(f);
    CHECK(ranks.size() == f.blocks.size());
    CHECK(ranks[0] == 0);
    CHECK(f.scope_symbols(99999).empty());
}

void check_ast_ptr_self_child_move() {
    // Heap parent -> heap child self-reassignment: must not delete parent before moving child!
    AstArenaPauseGuard pause;
    E child = make_expr();
    child->kind = Expr::Name;
    child->text = "inner_expr";
    E parent = make_expr();
    parent->kind = Expr::Call;
    parent->args.push_back(std::move(child));
    CHECK(!parent.is_arena() && !parent->args[0].is_arena());
    parent = std::move(parent->args[0]);
    CHECK(parent && !parent.is_arena() && parent->text == "inner_expr");

    S inner_stmt = make_stmt();
    inner_stmt->kind = Stmt::Return;
    inner_stmt->name = "ret_stmt";
    S outer_stmt = make_stmt();
    outer_stmt->kind = Stmt::If;
    outer_stmt->body = std::move(inner_stmt);
    CHECK(!outer_stmt.is_arena() && !outer_stmt->body.is_arena());
    outer_stmt = std::move(outer_stmt->body);
    CHECK(outer_stmt && !outer_stmt.is_arena() && outer_stmt->name == "ret_stmt");
}

struct ThrowingNode {
    alignas(8) int id = 0;
    static inline int constructed = 0;
    static inline int destroyed = 0;

    ThrowingNode(int v, bool should_throw) : id(v) {
        if (should_throw) {
            throw std::runtime_error("boom");
        }
        ++constructed;
    }
    ~ThrowingNode() {
        ++destroyed;
    }
};

void check_typed_slab_pool_exception_safety() {
    ThrowingNode::constructed = 0;
    ThrowingNode::destroyed = 0;
    {
        TypedSlabPool<ThrowingNode, 4> pool;
        pool.create(1, false);
        pool.create(2, false);
        CHECK(pool.allocated_count() == 2);
        bool caught = false;
        try {
            pool.create(3, true);
        } catch (const std::runtime_error&) {
            caught = true;
        }
        CHECK(caught);
        CHECK(pool.allocated_count() == 2);
        CHECK(ThrowingNode::constructed == 2);
        CHECK(ThrowingNode::destroyed == 0);
        pool.create(4, false);
        CHECK(pool.allocated_count() == 3);
    }
    // ~TypedSlabPool must destroy all 3 successfully constructed nodes and zero unconstructed ones.
    CHECK(ThrowingNode::constructed == 3);
    CHECK(ThrowingNode::destroyed == 3);
}

void check_hybrid_long_type_name() {
    const uint32_t size_before = StringInterner::instance().size();
    const std::string long_a(700, 'a');
    const std::string long_b(700, 'b');
    {
        TypeName a1(long_a);
        TypeName a2(a1);
        TypeName a3(long_a);
        TypeName b1(long_b);
        CHECK(!a1.is_interned());
        CHECK(!a1.symbol_id().has_value());
        CHECK(a1.shares(a2));
        CHECK(!a1.shares(a3));
        CHECK(a1.memo_key() == a2.memo_key());
        CHECK((a1.memo_key() & 1ULL) == 0ULL);
        CHECK(a1 == a2);
        CHECK(a1 == a3);
        CHECK(a1 == long_a);
        CHECK(a1 != b1);
        CHECK((a1 <=> b1) < 0);
        CHECK((a1 <=> std::string_view(long_a)) == 0);
        CHECK((a1 <=> long_b.c_str()) < 0);

        TypeName moved = std::move(a3);
        CHECK(a3.empty()); // NOLINT(bugprone-use-after-move): intentional test of moved-from
                           // TypeName
        CHECK(moved == long_a);
        a2 = b1;
        CHECK(a2 == long_b);
        a2 = std::move(moved);
        CHECK(a2 == long_a);
    }
    // Long (>512B) names must never leak into StringInterner.
    CHECK(StringInterner::instance().size() == size_before);
}

} // namespace

int main() {
    try {
        check_preseeded_builtins();
        check_pointer_stability_and_pages();
        check_multithread_interner();
        check_arena_and_to_shared_expr();
        check_borrow_cfg_csr();
        check_ast_ptr_self_child_move();
        check_typed_slab_pool_exception_safety();
        check_hybrid_long_type_name();
        std::cout << "arena_interner tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "arena_interner failed: %s\n", error.what());
        return 1;
    } catch (...) {
        std::fputs("arena_interner failed: unknown exception\n", stderr);
        return 1;
    }
}
