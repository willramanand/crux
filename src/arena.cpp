#include "arena.hpp"

#include "crux.hpp"
#include "stack.hpp"

#include <algorithm>
#include <stdexcept>

namespace crux {

static_assert(sizeof(AstPtr<Expr>) == sizeof(void*), "AstPtr<Expr> must be 8 bytes");
static_assert(sizeof(AstPtr<Stmt>) == sizeof(void*), "AstPtr<Stmt> must be 8 bytes");
static_assert(sizeof(AstPtr<MatchArm>) == sizeof(void*), "AstPtr<MatchArm> must be 8 bytes");
static_assert(alignof(Expr) >= 8, "Expr alignment must leave AstPtr tag bit 0 clear");
static_assert(alignof(Stmt) >= 8, "Stmt alignment must leave AstPtr tag bit 0 clear");
static_assert(alignof(MatchArm) >= 8, "MatchArm alignment must leave AstPtr tag bit 0 clear");
#if defined(_MSVC_STL_VERSION) && defined(_WIN64) && _ITERATOR_DEBUG_LEVEL == 2
static_assert(sizeof(Expr) == 624,
              "Expr changed: copy new fields in clone_expr_heap and update sizeof pins");
static_assert(sizeof(Stmt) == 312,
              "Stmt changed: copy new fields in clone_stmt_heap and update sizeof pins");
static_assert(sizeof(MatchArm) == 464,
              "MatchArm changed: copy new fields in clone_arm_heap and update sizeof pins");
#endif

AstArena::AstArena() = default;

AstArena::~AstArena() {
    arms.destroy_all();
    stmts.destroy_all();
    exprs.destroy_all();
}

size_t AstArena::allocated_bytes() const noexcept {
    return exprs.allocated_bytes() + stmts.allocated_bytes() + arms.allocated_bytes();
}

namespace {

size_t max_clone_depth() {
    const DepthLimits limits = depth_limits();
    return std::max<size_t>(256, std::max(limits.expression, limits.nesting) * 4);
}

void check_depth(size_t depth, size_t max_depth) {
    if (depth > max_depth) {
        throw std::runtime_error("AST recursion depth limit exceeded in to_shared_expr");
    }
}

bool pattern_has_arena_nodes(const MatchPattern* p, size_t depth, size_t max_depth);

bool stmt_has_arena_nodes(const Stmt* s, size_t depth, size_t max_depth);

bool expr_has_arena_nodes(const Expr* e, size_t depth, size_t max_depth) {
    if (!e) {
        return false;
    }
    check_depth(depth, max_depth);
    for (const auto& arg : e->args) {
        if (arg.is_arena() || expr_has_arena_nodes(arg.get(), depth + 1, max_depth)) {
            return true;
        }
    }
    for (const auto& arm : e->arms) {
        if (!arm) {
            continue;
        }
        if (arm.is_arena()) {
            return true;
        }
        for (const auto& vp : arm->values) {
            if (vp.low.is_arena() || expr_has_arena_nodes(vp.low.get(), depth + 1, max_depth) ||
                vp.high.is_arena() || expr_has_arena_nodes(vp.high.get(), depth + 1, max_depth)) {
                return true;
            }
        }
        if (pattern_has_arena_nodes(arm->pattern.get(), depth + 1, max_depth)) {
            return true;
        }
        for (const auto& pp : arm->payload_patterns) {
            if (pattern_has_arena_nodes(pp.get(), depth + 1, max_depth)) {
                return true;
            }
        }
        if (arm->guard.is_arena() || expr_has_arena_nodes(arm->guard.get(), depth + 1, max_depth) ||
            arm->expr.is_arena() || expr_has_arena_nodes(arm->expr.get(), depth + 1, max_depth) ||
            arm->body.is_arena() || stmt_has_arena_nodes(arm->body.get(), depth + 1, max_depth)) {
            return true;
        }
    }
    return false;
}

bool pattern_has_arena_nodes(const MatchPattern* p, size_t depth, size_t max_depth) {
    if (!p) {
        return false;
    }
    check_depth(depth, max_depth);
    for (const auto& entry : p->entries) {
        if (pattern_has_arena_nodes(entry.sub.get(), depth + 1, max_depth)) {
            return true;
        }
    }
    for (const auto& vp : p->values) {
        if (vp.low.is_arena() || expr_has_arena_nodes(vp.low.get(), depth + 1, max_depth) ||
            vp.high.is_arena() || expr_has_arena_nodes(vp.high.get(), depth + 1, max_depth)) {
            return true;
        }
    }
    return false;
}

bool stmt_has_arena_nodes(const Stmt* s, size_t depth, size_t max_depth) {
    if (!s) {
        return false;
    }
    check_depth(depth, max_depth);
    if (s->expr.is_arena() || expr_has_arena_nodes(s->expr.get(), depth + 1, max_depth) ||
        s->condition.is_arena() || expr_has_arena_nodes(s->condition.get(), depth + 1, max_depth) ||
        s->place.is_arena() || expr_has_arena_nodes(s->place.get(), depth + 1, max_depth)) {
        return true;
    }
    for (const auto& sub : s->statements) {
        if (sub.is_arena() || stmt_has_arena_nodes(sub.get(), depth + 1, max_depth)) {
            return true;
        }
    }
    return s->body.is_arena() || stmt_has_arena_nodes(s->body.get(), depth + 1, max_depth) ||
           s->otherwise.is_arena() ||
           stmt_has_arena_nodes(s->otherwise.get(), depth + 1, max_depth) || s->init.is_arena() ||
           stmt_has_arena_nodes(s->init.get(), depth + 1, max_depth) || s->increment.is_arena() ||
           stmt_has_arena_nodes(s->increment.get(), depth + 1, max_depth);
}

E clone_expr_heap(const Expr& src, size_t depth, size_t max_depth);
S clone_stmt_heap(const Stmt& src, size_t depth, size_t max_depth);

std::shared_ptr<MatchPattern> clone_pattern_heap(const MatchPattern* src, size_t depth,
                                                 size_t max_depth) {
    if (!src) {
        return nullptr;
    }
    check_depth(depth, max_depth);
    auto out = std::make_shared<MatchPattern>();
    out->kind = src->kind;
    out->span = src->span;
    out->name = src->name;
    out->struct_type = src->struct_type;
    out->entries.reserve(src->entries.size());
    for (const auto& entry : src->entries) {
        out->entries.push_back(MatchPattern::Entry{
            entry.key, entry.span, clone_pattern_heap(entry.sub.get(), depth + 1, max_depth)});
    }
    out->values.reserve(src->values.size());
    for (const auto& vp : src->values) {
        MatchValuePattern copy;
        copy.low = vp.low ? clone_expr_heap(*vp.low, depth + 1, max_depth) : nullptr;
        copy.high = vp.high ? clone_expr_heap(*vp.high, depth + 1, max_depth) : nullptr;
        copy.span = vp.span;
        copy.exclusive = vp.exclusive;
        out->values.push_back(std::move(copy));
    }
    out->bool_val = src->bool_val;
    out->arity = src->arity;
    out->rest = src->rest;
    return out;
}

AstPtr<MatchArm> clone_arm_heap(const MatchArm& src, size_t depth, size_t max_depth) {
    check_depth(depth, max_depth);
    auto out = AstPtr<MatchArm>::from_heap(new MatchArm{});
    out->span = src.span;
    out->variant = src.variant;
    out->fields = src.fields;
    out->bindings = src.bindings;
    out->field_indices = src.field_indices;
    out->symbols = src.symbols;
    out->types = src.types;
    out->variant_index = src.variant_index;
    out->wildcard = src.wildcard;
    out->terminates = src.terminates;
    out->positional = src.positional;
    out->is_struct_pattern = src.is_struct_pattern;
    out->values.reserve(src.values.size());
    for (const auto& vp : src.values) {
        MatchValuePattern copy;
        copy.low = vp.low ? clone_expr_heap(*vp.low, depth + 1, max_depth) : nullptr;
        copy.high = vp.high ? clone_expr_heap(*vp.high, depth + 1, max_depth) : nullptr;
        copy.span = vp.span;
        copy.exclusive = vp.exclusive;
        out->values.push_back(std::move(copy));
    }
    out->pattern = clone_pattern_heap(src.pattern.get(), depth + 1, max_depth);
    out->payload_patterns.reserve(src.payload_patterns.size());
    for (const auto& pp : src.payload_patterns) {
        out->payload_patterns.push_back(clone_pattern_heap(pp.get(), depth + 1, max_depth));
    }
    out->field_paths = src.field_paths;
    out->field_tests = src.field_tests;
    out->drop_paths = src.drop_paths;
    out->target_conditions = src.target_conditions;
    out->guard = src.guard ? clone_expr_heap(*src.guard, depth + 1, max_depth) : nullptr;
    out->expr = src.expr ? clone_expr_heap(*src.expr, depth + 1, max_depth) : nullptr;
    out->body = src.body ? clone_stmt_heap(*src.body, depth + 1, max_depth) : nullptr;
    return out;
}

E clone_expr_heap(const Expr& src, size_t depth, size_t max_depth) {
    check_depth(depth, max_depth);
    auto out = AstPtr<Expr>::from_heap(new Expr{});
    out->kind = src.kind;
    out->span = src.span;
    out->text = src.text;
    out->args.reserve(src.args.size());
    for (const auto& arg : src.args) {
        out->args.push_back(arg ? clone_expr_heap(*arg, depth + 1, max_depth) : nullptr);
    }
    out->arms.reserve(src.arms.size());
    for (const auto& arm : src.arms) {
        out->arms.push_back(arm ? clone_arm_heap(*arm, depth + 1, max_depth) : nullptr);
    }
    out->count = src.count;
    out->type = src.type;
    out->cast_type = src.cast_type;
    out->constant = src.constant;
    out->floating_constant = src.floating_constant;
    out->symbol = src.symbol;
    out->dyn_slot = src.dyn_slot;
    out->parenthesized = src.parenthesized;
    out->raw_value_read = src.raw_value_read;
    out->range_index = src.range_index;
    out->rest_defaults = src.rest_defaults;
    out->literal = src.literal;
    out->type_args_on_type = src.type_args_on_type;
    out->self_spelled = src.self_spelled;
    out->params_pack = src.params_pack;
    out->tree_depth = src.tree_depth;
    out->module_segments = src.module_segments;
    out->type_args = src.type_args;
    out->instance_call = src.instance_call;
    out->link_name = src.link_name;
    out->bound_interface = src.bound_interface;
    out->dyn_interface = src.dyn_interface;
    out->dyn_slot_calls = src.dyn_slot_calls;
    out->bound_arguments = src.bound_arguments;
    out->borrow_source = src.borrow_source;
    out->borrow_field = src.borrow_field;
    out->borrow_sources_more = src.borrow_sources_more;
    out->packed_align = src.packed_align;
    out->bit_width = src.bit_width;
    out->store_into = src.store_into;
    out->wrap = src.wrap;
    out->borrow_carried = src.borrow_carried;
    out->is_place = src.is_place;
    out->mutable_place = src.mutable_place;
    out->yield_value = src.yield_value;
    out->redundant_cast = src.redundant_cast;
    out->union_member = src.union_member;
    out->terminates = src.terminates;
    out->statement_match = src.statement_match;
    out->operands_first = src.operands_first;
    out->fresh_loan = src.fresh_loan;
    out->carried_view = src.carried_view;
    out->store_result = src.store_result;
    out->scoped_spawn = src.scoped_spawn;
    out->interpolation = src.interpolation;
    out->prechecked = src.prechecked;
    out->result_constructor = src.result_constructor;
    out->layout_query = src.layout_query;
    out->embed_pending = src.embed_pending;
    out->field_names = src.field_names;
    out->field_indices = src.field_indices;
    return out;
}

S clone_stmt_heap(const Stmt& src, size_t depth, size_t max_depth) {
    check_depth(depth, max_depth);
    auto out = AstPtr<Stmt>::from_heap(new Stmt{});
    out->kind = src.kind;
    out->mutable_binding = src.mutable_binding;
    out->value_first = src.value_first;
    out->unsafe_block = src.unsafe_block;
    out->if_let_pattern = src.if_let_pattern;
    out->range_for = src.range_for;
    out->for_in = src.for_in;
    out->for_exclusive = src.for_exclusive;
    out->for_enumerate = src.for_enumerate;
    out->destructure_part = src.destructure_part;
    out->destructure_end = src.destructure_end;
    out->symbol = src.symbol;
    out->loop_depth = src.loop_depth;
    out->span = src.span;
    out->name = src.name;
    out->op = src.op;
    out->label = src.label;
    out->destructure = src.destructure;
    out->const_for = src.const_for;
    out->annotation = src.annotation;
    out->type = src.type;
    out->expr = src.expr ? clone_expr_heap(*src.expr, depth + 1, max_depth) : nullptr;
    out->condition =
        src.condition ? clone_expr_heap(*src.condition, depth + 1, max_depth) : nullptr;
    out->place = src.place ? clone_expr_heap(*src.place, depth + 1, max_depth) : nullptr;
    out->statements.reserve(src.statements.size());
    for (const auto& sub : src.statements) {
        out->statements.push_back(sub ? clone_stmt_heap(*sub, depth + 1, max_depth) : nullptr);
    }
    out->body = src.body ? clone_stmt_heap(*src.body, depth + 1, max_depth) : nullptr;
    out->otherwise =
        src.otherwise ? clone_stmt_heap(*src.otherwise, depth + 1, max_depth) : nullptr;
    out->init = src.init ? clone_stmt_heap(*src.init, depth + 1, max_depth) : nullptr;
    out->increment =
        src.increment ? clone_stmt_heap(*src.increment, depth + 1, max_depth) : nullptr;
    return out;
}

} // namespace

std::shared_ptr<Expr> to_shared_expr(AstPtr<Expr>&& root) {
    if (!root) {
        return nullptr;
    }
    const size_t max_depth = max_clone_depth();
    if (!root.is_arena() && !expr_has_arena_nodes(root.get(), 0, max_depth)) {
        return std::shared_ptr<Expr>(root.release_heap_raw());
    }
    AstArenaPauseGuard pause;
    E cloned = clone_expr_heap(*root, 0, max_depth);
    root.reset();
    return std::shared_ptr<Expr>(cloned.release_heap_raw());
}

} // namespace crux
