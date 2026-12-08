// The AST arena schema (P3.2, compiler/src/syntax/ast.cx "Encoding"): one `schema(v, X&)` per
// C++ AST struct, listing its fields once for both directions. ast_export.cpp's Writer turns a C++
// Module into the arena (the round-trip proof, CRUX_INTERNAL_AST_ROUNDTRIP=1); ast_import.cpp's
// Reader rebuilds the Module from the Crux parser's arena. Tag = the field's own name
// (`CxfTag_<field>`, scripts/gen_cxf_tags.py), so this file is the contract made concrete.
//
// Visitor calls (V = Writer or Reader; X& is read by the Writer, filled by the Reader):
//   span / text / kind     the node's span, text and sub columns
//   str flag num wide      a string, bool, <= 32-bit number / enum, 64-bit number (`_hi` word)
//   opt_wide strs nums     optional 64-bit number, vector<string>, vector of <= 32-bit numbers
//   bools span_field spans vector<bool>, Span (`x`, `x_end`), vector<Span>
//   type opt_type types    a Type node (omitted when plain), optional, vector
//   type_rows              vector<vector<Type>> (k_list rows of `item`)
//   type_args(_list)       shared TypeArguments (a k_list of k_type_argument), vector of them
//   expr shared_expr exprs stmt stmts arms   tree children (a null vector entry = value 0)
//   nodes / shared_node    vector / shared_ptr of a nested struct with its own node kind
//   pattern / patterns     an owned (unshared) MatchPattern tree child, vector of them
//   ref                    Module::embeds / condition_blocks pointers into the tree (a node id)
//   unencoded              a checker-only field: the Writer refuses a non-default value
#pragma once

#include "crux.hpp"
#include "cxf_abi.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace crux::frontend_cx::ast {
// Node kinds (ast.cx k_*).
enum Kind : uint8_t {
    k_none = 0,
    k_module = 1,
    k_function = 2,
    k_constant = 3,
    k_alias = 4,
    k_import = 5,
    k_structure = 6,
    k_enumeration = 7,
    k_global = 8,
    k_interface = 9,
    k_statement_record = 10,
    k_conformance = 11,
    k_associated_definition = 12,
    k_static_assert = 13,
    k_variant = 14,
    k_field = 15,
    k_parameter = 16,
    k_generic = 17,
    k_type = 18,
    k_type_argument = 19,
    k_expr = 20,
    k_stmt = 21,
    k_arm = 22,
    k_value_pattern = 23,
    k_predicate = 24,
    k_annotation = 25,
    k_associated_type = 26,
    k_associated_const = 27,
    k_destructure = 28,
    k_c_enum_member = 29,
    k_owner_args = 30,
    k_condition_block = 31,
    k_embed = 32,
    k_std_only = 33,
    k_match_pattern = 34,
    k_pattern_entry = 35,
    k_list = 36,
    k_const_for = 37, // the last kind (check/view.cx bounds kinds by k_last)
    k_last = k_const_for,
};
// Type node subs (ast.cx ty_*): the constructor the Reader replays.
enum TypeRecipe : uint8_t {
    ty_named = 0,
    ty_compose = 1,
    ty_array = 2,
    ty_result = 3,
    ty_fn_pointer = 4,
    ty_fn_interface = 5,
    ty_tuple = 6,
};

using StdOnly = std::pair<std::string, Span>;

template <class X> struct KindOf;
#define CRUX_AST_KIND(X, K)                                                                        \
    template <> struct KindOf<X> {                                                                 \
        static constexpr Kind value = K;                                                           \
    };
CRUX_AST_KIND(Module, k_module)
CRUX_AST_KIND(Function, k_function)
CRUX_AST_KIND(Constant, k_constant)
CRUX_AST_KIND(TypeAlias, k_alias)
CRUX_AST_KIND(Import, k_import)
CRUX_AST_KIND(Structure, k_structure)
CRUX_AST_KIND(Enumeration, k_enumeration)
CRUX_AST_KIND(GlobalDeclaration, k_global)
CRUX_AST_KIND(Interface, k_interface)
CRUX_AST_KIND(StatementRecord, k_statement_record)
CRUX_AST_KIND(ConformanceDecl, k_conformance)
CRUX_AST_KIND(AssociatedDefinition, k_associated_definition)
CRUX_AST_KIND(StaticAssertion, k_static_assert)
CRUX_AST_KIND(Variant, k_variant)
CRUX_AST_KIND(Field, k_field)
CRUX_AST_KIND(Parameter, k_parameter)
CRUX_AST_KIND(GenericParam, k_generic)
CRUX_AST_KIND(TypeArgument, k_type_argument)
CRUX_AST_KIND(Expr, k_expr)
CRUX_AST_KIND(Stmt, k_stmt)
CRUX_AST_KIND(MatchArm, k_arm)
CRUX_AST_KIND(MatchArm::ValuePattern, k_value_pattern)
CRUX_AST_KIND(TargetPredicate, k_predicate)
CRUX_AST_KIND(BuiltinAnnotation, k_annotation)
CRUX_AST_KIND(AssociatedType, k_associated_type)
CRUX_AST_KIND(AssociatedConst, k_associated_const)
CRUX_AST_KIND(Stmt::Destructure, k_destructure)
CRUX_AST_KIND(Structure::CEnumMember, k_c_enum_member)
CRUX_AST_KIND(Module::ExplicitOwnerArgs, k_owner_args)
CRUX_AST_KIND(Module::ConditionBlock, k_condition_block)
CRUX_AST_KIND(Module::EmbedSite, k_embed)
CRUX_AST_KIND(StdOnly, k_std_only)
CRUX_AST_KIND(MatchPattern, k_match_pattern)
CRUX_AST_KIND(MatchPattern::Entry, k_pattern_entry)
CRUX_AST_KIND(Stmt::ConstForInfo, k_const_for)
#undef CRUX_AST_KIND

// A Type equal to a default-constructed one: omitted (frontend_dump.cpp plain_default).
inline bool plain_type(const Type& t) {
    return t.form == Type::Named && t.name == "void" && t.length == 0 && t.length_text.empty() &&
           !t.length_expr && t.spelling.empty() && !t.element && !t.error && !t.traits && !t.args &&
           !t.self_spelled && !t.params;
}

template <class V> void schema(V& v, TargetPredicate& p) {
    v.span(p.span);
    v.str(CxfTag_predicate, p.predicate);
    v.str(CxfTag_value, p.value);
    v.num(CxfTag_kind, p.kind, TargetPredicate::Leaf);
    v.nodes(CxfTag_children, p.children);
}
template <class V> void schema(V& v, BuiltinAnnotation& a) {
    v.span(a.span);
    v.text(a.name);
    v.str(CxfTag_space, a.space);
    v.opt_wide(CxfTag_number, CxfTag_number_hi, a.number);
    v.opt_str(CxfTag_text, a.text);
    v.strs(CxfTag_more_texts, a.more_texts);
    v.opt_str(CxfTag_constant, a.constant);
    v.span_field(CxfTag_constant_span, CxfTag_constant_span_end, a.constant_span);
}
template <class V> void schema(V& v, TypeArgument& a) {
    v.span(a.span);
    v.type(CxfTag_type_, a.type);
    v.shared_expr(CxfTag_value, a.value);
    v.flag(CxfTag_resolved, a.resolved);
}
template <class V> void schema(V& v, GenericParam& g) {
    v.span(g.span);
    v.text(g.name);
    v.strs(CxfTag_bounds, g.bounds);
    v.opt_type(CxfTag_const_type, g.const_type);
    v.flag(CxfTag_linear, g.linear);
    v.flag(CxfTag_ref, g.ref);
    v.opt_type(CxfTag_default_type, g.default_type);
    v.type(CxfTag_type_, g.type);
    v.unencoded(g.interfaces.empty() && !g.reload_safe_bound && !g.record_bound && !g.enum_bound,
                "GenericParam unencoded state");
    v.flag(CxfTag_copy_bound, g.copy_bound);
    v.flag(CxfTag_linear_bound, g.linear_bound);
    v.flag(CxfTag_plain_bound, g.plain_bound);
    v.flag(CxfTag_share_bound, g.share_bound);
    v.flag(CxfTag_transfer_bound, g.transfer_bound);
    v.type_args_list(CxfTag_bound_args, g.bound_args);
    v.type_rows(CxfTag_interface_args, g.interface_args);
    v.opt_type(CxfTag_fn_bound, g.fn_bound);
    v.opt_type(CxfTag_fn_signature, g.fn_signature);
    v.flag(CxfTag_fn_bound_mutable, g.fn_bound_mutable);
    v.flag(CxfTag_fn_bound_once, g.fn_bound_once);
    v.nodes(CxfTag_projections, g.projections);
}
template <class V> void schema(V& v, Expr& e) {
    v.span(e.span);
    v.text(e.text);
    v.kind(e.kind);
    v.exprs(CxfTag_args, e.args);
    v.arms(CxfTag_arms, e.arms);
    v.shared_expr(CxfTag_count, e.count);
    v.type(CxfTag_type_, e.type);
    v.type(CxfTag_cast_type, e.cast_type);
    v.unencoded(!e.constant, "Expr.constant");
    v.unencoded(!e.floating_constant, "Expr.floating_constant");
    v.num(CxfTag_symbol, e.symbol, -1);
    v.num(CxfTag_dyn_slot, e.dyn_slot, -1);
    v.flag(CxfTag_parenthesized, e.parenthesized);
    v.flag(CxfTag_raw_value_read, e.raw_value_read);
    v.flag(CxfTag_range_index, e.range_index);
    v.flag(CxfTag_rest_defaults, e.rest_defaults);
    v.num(CxfTag_literal, e.literal, Expr::Literal::Number);
    v.flag(CxfTag_type_args_on_type, e.type_args_on_type);
    v.flag(CxfTag_self_spelled, e.self_spelled);
    v.flag(CxfTag_params_pack, e.params_pack);
    v.wide(CxfTag_tree_depth, CxfTag_tree_depth_hi, e.tree_depth, size_t{1});
    v.wide(CxfTag_module_segments, CxfTag_module_segments_hi, e.module_segments, size_t{0});
    v.type_args(CxfTag_type_args, e.type_args);
    v.unencoded(!e.instance_call && !e.bound_interface && !e.dyn_interface && !e.dyn_slot_calls &&
                    !e.bound_arguments && !e.borrow_sources_more && !e.store_into,
                "Expr checker pointers");
    v.str(CxfTag_link_name, e.link_name);
    v.opt_wide(CxfTag_borrow_source, CxfTag_borrow_source_hi, e.borrow_source);
    v.nums(CxfTag_borrow_field, e.borrow_field);
    v.flag(CxfTag_borrow_carried, e.borrow_carried);
    v.flag(CxfTag_is_place, e.is_place);
    v.flag(CxfTag_mutable_place, e.mutable_place);
    v.flag(CxfTag_yield_value, e.yield_value);
    v.flag(CxfTag_redundant_cast, e.redundant_cast);
    v.flag(CxfTag_union_member, e.union_member);
    v.wide(CxfTag_packed_align, CxfTag_packed_align_hi, e.packed_align, uint64_t{0});
    v.wide(CxfTag_bit_width, CxfTag_bit_width_hi, e.bit_width, uint64_t{0});
    v.flag(CxfTag_terminates, e.terminates);
    v.flag(CxfTag_statement_match, e.statement_match);
    v.flag(CxfTag_operands_first, e.operands_first);
    v.flag(CxfTag_fresh_loan, e.fresh_loan);
    v.flag(CxfTag_carried_view, e.carried_view);
    v.flag(CxfTag_store_result, e.store_result);
    v.flag(CxfTag_scoped_spawn, e.scoped_spawn);
    v.flag(CxfTag_interpolation, e.interpolation);
    v.flag(CxfTag_prechecked, e.prechecked);
    v.flag(CxfTag_result_constructor, e.result_constructor);
    v.num(CxfTag_wrap, e.wrap, -1);
    v.flag(CxfTag_layout_query, e.layout_query);
    v.flag(CxfTag_embed_pending, e.embed_pending);
    v.strs(CxfTag_field_names, e.field_names);
    v.nums(CxfTag_field_indices, e.field_indices);
}
template <class V> void schema(V& v, Stmt::Destructure& d) {
    v.type(CxfTag_type_, d.type);
    v.strs(CxfTag_fields, d.fields);
    v.strs(CxfTag_names, d.names);
    v.spans(CxfTag_spans, CxfTag_spans_end, d.spans);
    v.flag(CxfTag_rest, d.rest);
    v.nums(CxfTag_indices, d.indices);
    v.wide(CxfTag_arity, CxfTag_arity_hi, d.arity, size_t{0});
    v.flag(CxfTag_tuple, d.tuple);
    v.flag(CxfTag_allow_ref, d.allow_ref);
}
template <class V> void schema(V& v, Stmt::ConstForInfo& c) {
    v.span(c.var_span);
    v.text(c.var_name);
    v.nodes(CxfTag_bounds, c.bounds);
    v.unencoded(c.kind == Stmt::ConstForInfo::Kind::Fields && c.param_name.empty() &&
                    c.prefix_types.empty() && plain_type(c.target_type) &&
                    plain_type(c.field_type) && c.parent_variant_symbol == -1,
                "ConstForInfo checker state");
}
template <class V> void schema(V& v, Stmt& s) {
    v.span(s.span);
    v.text(s.name);
    v.kind(s.kind);
    v.str(CxfTag_op, s.op);
    v.str(CxfTag_label, s.label);
    v.flag(CxfTag_mutable_binding, s.mutable_binding);
    v.flag(CxfTag_value_first, s.value_first);
    v.flag(CxfTag_unsafe_block, s.unsafe_block);
    v.flag(CxfTag_if_let_pattern, s.if_let_pattern);
    v.flag(CxfTag_range_for, s.range_for);
    v.flag(CxfTag_for_in, s.for_in);
    v.flag(CxfTag_for_exclusive, s.for_exclusive);
    v.flag(CxfTag_for_enumerate, s.for_enumerate);
    v.flag(CxfTag_destructure_part, s.destructure_part);
    v.flag(CxfTag_destructure_end, s.destructure_end);
    v.shared_node(CxfTag_destructure, s.destructure);
    v.opt_type(CxfTag_annotation, s.annotation);
    v.type(CxfTag_type_, s.type);
    v.num(CxfTag_symbol, s.symbol, -1);
    v.num(CxfTag_loop_depth, s.loop_depth, -1);
    v.expr(CxfTag_expr, s.expr);
    v.expr(CxfTag_condition, s.condition);
    v.expr(CxfTag_place, s.place);
    v.stmts(CxfTag_statements, s.statements);
    v.stmt(CxfTag_body, s.body);
    v.stmt(CxfTag_otherwise, s.otherwise);
    v.stmt(CxfTag_init, s.init);
    v.stmt(CxfTag_increment, s.increment);
    v.shared_node(CxfTag_bound, s.const_for);
}
template <class V> void schema(V& v, MatchArm::ValuePattern& p) {
    v.span(p.span);
    v.expr(CxfTag_low, p.low);
    v.expr(CxfTag_high, p.high);
    v.flag(CxfTag_exclusive, p.exclusive);
}
template <class V> void schema(V& v, MatchPattern& p);
template <class V> void schema(V& v, MatchPattern::Entry& e) {
    v.span(e.span);
    v.text(e.key);
    v.pattern(CxfTag_sub, e.sub);
}
template <class V> void schema(V& v, MatchPattern& p) {
    v.span(p.span);
    v.text(p.name);
    v.kind(p.kind);
    v.opt_type(CxfTag_struct_type, p.struct_type);
    v.nodes(CxfTag_entries, p.entries);
    v.nodes(CxfTag_values, p.values);
    v.flag(CxfTag_bool_val, p.bool_val);
    v.wide(CxfTag_arity, CxfTag_arity_hi, p.arity, size_t{0});
    v.flag(CxfTag_rest, p.rest);
}
template <class V> void schema(V& v, MatchArm& a) {
    v.span(a.span);
    v.str(CxfTag_variant, a.variant);
    v.strs(CxfTag_fields, a.fields);
    v.strs(CxfTag_bindings, a.bindings);
    v.nums(CxfTag_field_indices, a.field_indices);
    v.nums(CxfTag_symbols, a.symbols);
    v.types(CxfTag_types, a.types);
    v.wide(CxfTag_variant_index, CxfTag_variant_index_hi, a.variant_index, size_t{0});
    v.flag(CxfTag_wildcard, a.wildcard);
    v.flag(CxfTag_terminates, a.terminates);
    v.flag(CxfTag_positional, a.positional);
    v.flag(CxfTag_is_struct_pattern, a.is_struct_pattern);
    v.nodes(CxfTag_values, a.values);
    v.pattern(CxfTag_pattern, a.pattern);
    v.patterns(CxfTag_payload_patterns, a.payload_patterns);
    v.unencoded(a.field_paths.empty() && a.field_tests.empty() && a.drop_paths.empty(),
                "MatchArm checker state");
    v.expr(CxfTag_guard, a.guard);
    v.expr(CxfTag_expr, a.expr);
    v.stmt(CxfTag_body, a.body);
    v.nodes(CxfTag_target_conditions, a.target_conditions);
}
template <class V> void schema(V& v, Parameter& p) {
    v.span(p.span);
    v.text(p.name);
    v.type(CxfTag_type_, p.type);
    v.flag(CxfTag_mutable_binding, p.mutable_binding);
    v.num(CxfTag_symbol, p.symbol, -1);
    v.flag(CxfTag_raw_address, p.raw_address);
    v.flag(CxfTag_params, p.params);
}
template <class V> void schema(V& v, Function& f) {
    v.span(f.span);
    v.text(f.name);
    v.str(CxfTag_link_name, f.link_name);
    v.nodes(CxfTag_annotations, f.annotations);
    v.str(CxfTag_inline_hint, f.inline_hint);
    v.str(CxfTag_destructor_target, f.destructor_target);
    v.str(CxfTag_borrow_from, f.borrow_from);
    v.strs(CxfTag_borrow_from_fields, f.borrow_from_fields);
    v.nums(CxfTag_borrow_field, f.borrow_field);
    v.flag(CxfTag_borrow_carried, f.borrow_carried);
    v.flag(CxfTag_c_variadic, f.c_variadic);
    v.num(CxfTag_abi, f.abi, Abi::C);
    v.num(CxfTag_dyn_slot, f.dyn_slot, -1);
    v.opt_wide(CxfTag_borrow_source, CxfTag_borrow_source_hi, f.borrow_source);
    v.strs(CxfTag_borrow_from_more, f.borrow_from_more);
    v.flag(CxfTag_receiver_view_written, f.receiver_view_written);
    v.span_field(CxfTag_receiver_view_span, CxfTag_receiver_view_span_end, f.receiver_view_span);
    v.strs(CxfTag_receiver_view_entries, f.receiver_view_entries);
    v.unencoded(!f.borrow_sources_more && !f.bound_interface && !f.dyn_interface && !f.async_op &&
                    !f.async_poll && !f.async_body && !f.bound_arguments && !f.store_into &&
                    !f.exported_receiver_view.active && f.exported_receiver_view.entries.empty() &&
                    !f.inferred_receiver_view.active && f.inferred_receiver_view.entries.empty() &&
                    f.replacement_calls.empty() && f.closure_captures.empty() &&
                    f.partial_moves.empty() && f.user_annotations.empty() && !f.has_default_body &&
                    !f.default_body_template && !f.default_needs_record && !f.default_needs_enum &&
                    !f.default_template && !f.bench && !f.panic_hook,
                "Function unencoded state");
    v.flag(CxfTag_public_symbol, f.public_symbol);
    v.flag(CxfTag_package_only, f.package_only);
    v.flag(CxfTag_receiver, f.receiver);
    v.flag(CxfTag_linear_consumer, f.linear_consumer);
    v.flag(CxfTag_fresh_loan, f.fresh_loan);
    v.flag(CxfTag_carried_view, f.carried_view);
    v.flag(CxfTag_foreign_symbol, f.foreign_symbol);
    v.flag(CxfTag_foreign_table, f.foreign_table);
    v.flag(CxfTag_reflect_query, f.reflect_query);
    v.flag(CxfTag_store_result, f.store_result);
    v.flag(CxfTag_scoped_spawn, f.scoped_spawn);
    v.flag(CxfTag_scope_entry, f.scope_entry);
    v.flag(CxfTag_scope_body, f.scope_body);
    v.flag(CxfTag_unsafe_function, f.unsafe_function);
    v.flag(CxfTag_const_fn, f.const_fn);
    v.flag(CxfTag_const_ready, f.const_ready);
    v.strs(CxfTag_target_features, f.target_features);
    v.strs(CxfTag_inherited_target_features, f.inherited_target_features);
    v.num(CxfTag_c_abi, f.c_abi, Function::CAbi::None);
    v.flag(CxfTag_never_result, f.never_result);
    v.flag(CxfTag_instance, f.instance);
    v.flag(CxfTag_async_function, f.async_function);
    v.flag(CxfTag_generator, f.generator);
    v.nodes(CxfTag_generics, f.generics);
    v.nodes(CxfTag_owner_bounds, f.owner_bounds);
    v.span_field(CxfTag_owner_bounds_span, CxfTag_owner_bounds_span_end, f.owner_bounds_span);
    v.wide(CxfTag_owner_generics, CxfTag_owner_generics_hi, f.owner_generics, size_t{0});
    v.opt_type(CxfTag_method_type, f.method_type);
    v.opt_wide(CxfTag_conformance_statement, CxfTag_conformance_statement_hi,
               f.conformance_statement);
    v.nums(CxfTag_also_implements, f.also_implements);
    v.opt_type(CxfTag_receiver_path, f.receiver_path);
    v.opt_type(CxfTag_conformance_qualifier, f.conformance_qualifier);
    v.type(CxfTag_result, f.result);
    v.nodes(CxfTag_parameters, f.parameters);
    v.bools(CxfTag_replaces_parameters, f.replaces_parameters);
    v.spans(CxfTag_replacement_spans, CxfTag_replacement_spans_end, f.replacement_spans);
    v.stmt(CxfTag_body, f.body);
    v.span_field(CxfTag_lazy_body, CxfTag_lazy_body_end, f.lazy_body);
    v.flag(CxfTag_body_portable, f.body_portable);
    v.flag(CxfTag_summary_skipped, f.summary_skipped);
    v.nodes(CxfTag_target_conditions, f.target_conditions);
    v.flag(CxfTag_poisoned, f.poisoned);
    v.flag(CxfTag_sealed_builtin, f.sealed_builtin);
    v.flag(CxfTag_builtin, f.builtin);
    v.flag(CxfTag_placeholder, f.placeholder);
    v.flag(CxfTag_partial_body, f.partial_body);
    v.flag(CxfTag_expression_body, f.expression_body);
    v.flag(CxfTag_closure, f.closure);
    v.strs(CxfTag_closure_outer, f.closure_outer);
    v.strs(CxfTag_closure_moves, f.closure_moves);
    v.flag(CxfTag_closure_scanned, f.closure_scanned);
    v.flag(CxfTag_closure_rewritten, f.closure_rewritten);
    v.span_field(CxfTag_doc, CxfTag_doc_end, f.doc);
    v.flag(CxfTag_test, f.test);
    v.flag(CxfTag_test_serial, f.test_serial);
    v.str(CxfTag_test_name, f.test_name);
    v.str(CxfTag_test_panics, f.test_panics);
    v.strs(CxfTag_test_tags, f.test_tags);
}
template <class V> void schema(V& v, Constant& c) {
    v.span(c.span);
    v.text(c.name);
    v.str(CxfTag_link_name, c.link_name);
    v.type(CxfTag_type_, c.type);
    v.expr(CxfTag_expr, c.expr);
    v.flag(CxfTag_public_symbol, c.public_symbol);
    v.num(CxfTag_symbol, c.symbol, -1);
    v.nodes(CxfTag_target_conditions, c.target_conditions);
    v.flag(CxfTag_poisoned, c.poisoned);
    v.flag(CxfTag_placeholder, c.placeholder);
    v.flag(CxfTag_late, c.late);
    v.span_field(CxfTag_doc, CxfTag_doc_end, c.doc);
}
template <class V> void schema(V& v, Import& i) {
    v.span(i.span);
    v.str(CxfTag_path, i.path);
    v.str(CxfTag_alias, i.alias);
    v.nodes(CxfTag_target_conditions, i.target_conditions);
    v.flag(CxfTag_public_symbol, i.public_symbol);
}
template <class V> void schema(V& v, Field& f) {
    v.span(f.span);
    v.text(f.name);
    v.type(CxfTag_type_, f.type);
    v.flag(CxfTag_public_symbol, f.public_symbol);
    v.flag(CxfTag_package_only, f.package_only);
    v.span_field(CxfTag_doc, CxfTag_doc_end, f.doc);
    v.nodes(CxfTag_annotations, f.annotations);
    v.unencoded(f.user_annotations.empty(), "Field.user_annotations");
    v.flag(CxfTag_has_default, f.has_default);
}
template <class V> void schema(V& v, Structure::CEnumMember& m) {
    v.span(m.span);
    v.text(m.name);
    v.str(CxfTag_value, m.value);
}
template <class V> void schema(V& v, Structure& s) {
    v.span(s.span);
    v.text(s.name);
    v.unencoded(!s.destructor && !s.interface_methods && !s.generic_unit && !s.instance_of &&
                    !s.closure && !s.async_fn && s.async_slots.empty() && !s.non_root_used &&
                    s.user_annotations.empty() && s.meta_annotation_targets == 0 &&
                    !s.unsafe_reload_safe && s.reload_safe_needs.empty() && !s.tuple,
                "Structure unencoded state");
    v.str(CxfTag_module_name, s.module_name);
    v.wide(CxfTag_instance_depth, CxfTag_instance_depth_hi, s.instance_depth, size_t{0});
    v.wide(CxfTag_async_states, CxfTag_async_states_hi, s.async_states, size_t{0});
    v.span_field(CxfTag_doc, CxfTag_doc_end, s.doc);
    v.nodes(CxfTag_fields, s.fields);
    v.nodes(CxfTag_generics, s.generics);
    v.types(CxfTag_written_fields, s.written_fields);
    v.types(CxfTag_instance_args, s.instance_args);
    v.nodes(CxfTag_target_conditions, s.target_conditions);
    v.nodes(CxfTag_annotations, s.annotations);
    v.nodes(CxfTag_c_enum_members, s.c_enum_members);
    v.strs(CxfTag_linear_consumers, s.linear_consumers);
    v.type(CxfTag_type_, s.type);
    v.flag(CxfTag_public_symbol, s.public_symbol);
    v.flag(CxfTag_root_made, s.root_made);
    v.flag(CxfTag_poisoned, s.poisoned);
    v.flag(CxfTag_placeholder, s.placeholder);
    v.flag(CxfTag_c_layout, s.c_layout);
    v.flag(CxfTag_reflect, s.reflect);
    v.flag(CxfTag_c_union, s.c_union);
    v.flag(CxfTag_ref_struct, s.ref_struct);
    v.flag(CxfTag_linear, s.linear);
    v.flag(CxfTag_closure_mutable, s.closure_mutable);
    v.flag(CxfTag_closure_once, s.closure_once);
    v.flag(CxfTag_distinct_, s.distinct);
    v.flag(CxfTag_c_enum, s.c_enum);
    v.flag(CxfTag_c_opaque, s.c_opaque);
    v.flag(CxfTag_unsafe_share, s.unsafe_share);
    v.flag(CxfTag_unsafe_transfer, s.unsafe_transfer);
    v.nums(CxfTag_share_needs, s.share_needs);
    v.nums(CxfTag_transfer_needs, s.transfer_needs);
}
template <class V> void schema(V& v, Variant& x) {
    v.span(x.span);
    v.text(x.name);
    v.nodes(CxfTag_fields, x.fields);
    v.span_field(CxfTag_doc, CxfTag_doc_end, x.doc);
    v.flag(CxfTag_wraps, x.wraps);
    v.shared_expr(CxfTag_discriminant, x.discriminant);
    v.nodes(CxfTag_target_conditions, x.target_conditions);
    v.flag(CxfTag_inactive, x.inactive);
    v.unencoded(x.user_annotations.empty() && !x.has_discriminant && x.discriminant_value == 0,
                "Variant unencoded state");
}
template <class V> void schema(V& v, Enumeration& e) {
    v.span(e.span);
    v.text(e.name);
    v.unencoded(!e.generic_unit && !e.instance_of && !e.destructor && !e.non_root_used &&
                    !e.post_check_only && e.user_annotations.empty() && !e.unsafe_reload_safe &&
                    e.reload_safe_needs.empty(),
                "Enumeration unencoded state");
    v.str(CxfTag_module_name, e.module_name);
    v.type(CxfTag_type_, e.type);
    v.flag(CxfTag_public_symbol, e.public_symbol);
    v.opt_type(CxfTag_repr_type, e.repr_type);
    v.span_field(CxfTag_repr_span, CxfTag_repr_span_end, e.repr_span);
    v.nodes(CxfTag_variants, e.variants);
    v.nodes(CxfTag_generics, e.generics);
    v.type_rows(CxfTag_written_fields, e.written_fields);
    v.types(CxfTag_instance_args, e.instance_args);
    v.wide(CxfTag_instance_depth, CxfTag_instance_depth_hi, e.instance_depth, size_t{0});
    v.flag(CxfTag_root_made, e.root_made);
    v.nodes(CxfTag_target_conditions, e.target_conditions);
    v.flag(CxfTag_ref_enum, e.ref_enum);
    v.flag(CxfTag_linear, e.linear);
    v.flag(CxfTag_poisoned, e.poisoned);
    v.flag(CxfTag_placeholder, e.placeholder);
    v.num(CxfTag_import_phase, e.import_phase, 5);
    v.flag(CxfTag_reclaim, e.reclaim);
    v.flag(CxfTag_root_seen, e.root_seen);
    v.span_field(CxfTag_doc, CxfTag_doc_end, e.doc);
    v.flag(CxfTag_unsafe_share, e.unsafe_share);
    v.flag(CxfTag_unsafe_transfer, e.unsafe_transfer);
    v.nums(CxfTag_share_needs, e.share_needs);
    v.nums(CxfTag_transfer_needs, e.transfer_needs);
}
template <class V> void schema(V& v, GlobalDeclaration& g) {
    v.span(g.span);
    v.text(g.name);
    v.opt_type(CxfTag_annotation, g.annotation);
    v.expr(CxfTag_initializer, g.initializer);
    v.type(CxfTag_type_, g.type);
    v.str(CxfTag_link_name, g.link_name);
    v.nodes(CxfTag_target_conditions, g.target_conditions);
    v.nodes(CxfTag_annotations, g.annotations);
    v.span_field(CxfTag_doc, CxfTag_doc_end, g.doc);
    v.flag(CxfTag_mutable_binding, g.mutable_binding);
    v.flag(CxfTag_public_symbol, g.public_symbol);
    v.flag(CxfTag_c_extern, g.c_extern);
    v.flag(CxfTag_dllimport, g.dllimport);
    v.flag(CxfTag_poisoned, g.poisoned);
    v.flag(CxfTag_is_static, g.is_static);
    v.flag(CxfTag_writable, g.writable);
    v.flag(CxfTag_per_thread, g.per_thread);
    v.wide(CxfTag_size, CxfTag_size_hi, g.size, std::uint64_t{0});
    v.wide(CxfTag_align, CxfTag_align_hi, g.align, std::uint64_t{1});
    v.str(CxfTag_image, g.image);
    v.wide(CxfTag_unit, CxfTag_unit_hi, g.unit, size_t{0});
    v.unencoded(g.user_annotations.empty() && g.meta_annotation_targets == 0,
                "GlobalDeclaration unencoded state");
}
template <class V> void schema(V& v, AssociatedType& a) {
    v.span(a.span);
    v.text(a.name);
    v.opt_type(CxfTag_type_, a.type);
    v.opt_type(CxfTag_resolved, a.resolved);
    v.flag(CxfTag_ref, a.ref);
    v.span_field(CxfTag_doc, CxfTag_doc_end, a.doc);
    v.wide(CxfTag_head, CxfTag_head_hi, a.head, std::string::npos);
    v.nodes(CxfTag_bound, a.bound);
    v.flag(CxfTag_bound_resolved, a.bound_resolved);
}
template <class V> void schema(V& v, AssociatedConst& c) {
    v.span(c.span);
    v.text(c.name);
    v.type(CxfTag_type_, c.type);
    v.span_field(CxfTag_doc, CxfTag_doc_end, c.doc);
    v.wide(CxfTag_head, CxfTag_head_hi, c.head, std::string::npos);
    v.opt_type(CxfTag_resolved, c.resolved);
}
template <class V> void schema(V& v, Interface& i) {
    v.span(i.span);
    v.text(i.name);
    v.str(CxfTag_module_name, i.module_name);
    v.flag(CxfTag_public_symbol, i.public_symbol);
    v.nodes(CxfTag_generics, i.generics);
    v.nodes(CxfTag_requirements, i.requirements);
    v.nodes(CxfTag_types, i.types);
    v.nodes(CxfTag_constants, i.constants);
    v.nodes(CxfTag_target_conditions, i.target_conditions);
    v.flag(CxfTag_poisoned, i.poisoned);
    v.flag(CxfTag_placeholder, i.placeholder);
    v.flag(CxfTag_unsafe_interface, i.unsafe_interface);
    v.span_field(CxfTag_doc, CxfTag_doc_end, i.doc);
}
template <class V> void schema(V& v, TypeAlias& a) {
    v.span(a.span);
    v.text(a.name);
    v.type(CxfTag_target, a.target);
    v.flag(CxfTag_public_symbol, a.public_symbol);
    v.nodes(CxfTag_target_conditions, a.target_conditions);
    v.nodes(CxfTag_generics, a.generics);
    v.opt_type(CxfTag_resolved, a.resolved);
    v.flag(CxfTag_active, a.active);
    v.wide(CxfTag_level, CxfTag_level_hi, a.level, size_t{0});
    v.wide(CxfTag_depth, CxfTag_depth_hi, a.depth, size_t{0});
    v.wide(CxfTag_result_positions, CxfTag_result_positions_hi, a.result_positions, size_t{0});
    v.flag(CxfTag_poisoned, a.poisoned);
    v.flag(CxfTag_placeholder, a.placeholder);
    v.span_field(CxfTag_doc, CxfTag_doc_end, a.doc);
}
template <class V> void schema(V& v, StatementRecord& r) {
    v.span(r.span);
    v.type(CxfTag_interface_type, r.interface_type);
    v.type(CxfTag_target, r.target);
    v.span_field(CxfTag_interface_span, CxfTag_interface_span_end, r.interface_span);
    v.span_field(CxfTag_target_span, CxfTag_target_span_end, r.target_span);
    v.nodes(CxfTag_types, r.types);
    v.nodes(CxfTag_target_conditions, r.target_conditions);
    v.unencoded(r.statement_generics.empty(), "StatementRecord.statement_generics");
    v.opt_type(CxfTag_resolved_target, r.resolved_target);
    v.flag(CxfTag_poisoned, r.poisoned);
    v.flag(CxfTag_unsafe_marker, r.unsafe_marker);
}
template <class V> void schema(V& v, ConformanceDecl& c) {
    v.span(c.span);
    v.type(CxfTag_interface_type, c.interface_type);
    v.type(CxfTag_target, c.target);
    v.span_field(CxfTag_interface_span, CxfTag_interface_span_end, c.interface_span);
    v.span_field(CxfTag_target_span, CxfTag_target_span_end, c.target_span);
    v.flag(CxfTag_unsafe_marker, c.unsafe_marker);
    v.flag(CxfTag_statement, c.statement);
    v.nodes(CxfTag_target_conditions, c.target_conditions);
    v.nodes(CxfTag_statement_generics, c.statement_generics);
    v.span_field(CxfTag_doc, CxfTag_doc_end, c.doc);
    v.opt_type(CxfTag_resolved_target, c.resolved_target);
    v.opt_wide(CxfTag_statement_record, CxfTag_statement_record_hi, c.statement_record);
    v.opt_wide(CxfTag_owner, CxfTag_owner_hi, c.owner);
    v.flag(CxfTag_owner_enumeration, c.owner_enumeration);
    v.flag(CxfTag_poisoned, c.poisoned);
}
template <class V> void schema(V& v, AssociatedDefinition& a) {
    v.span(a.span);
    v.text(a.name);
    v.type(CxfTag_owner, a.owner);
    v.opt_type(CxfTag_interface_, a.interface);
    v.type(CxfTag_type_, a.type);
    v.nodes(CxfTag_target_conditions, a.target_conditions);
    v.opt_type(CxfTag_resolved, a.resolved);
    v.flag(CxfTag_statement, a.statement);
    v.flag(CxfTag_poisoned, a.poisoned);
}
template <class V> void schema(V& v, StaticAssertion& a) {
    v.span(a.span);
    v.expr(CxfTag_expr, a.expr);
    v.nodes(CxfTag_target_conditions, a.target_conditions);
}
template <class V> void schema(V& v, Module::ExplicitOwnerArgs& o) {
    v.span(o.span);
    v.str(CxfTag_owner, o.owner);
    v.str(CxfTag_suggestion, o.suggestion);
    v.strs(CxfTag_respell, o.respell);
}
template <class V> void schema(V& v, StdOnly& entry) {
    v.text(entry.first);
    v.span(entry.second);
}
template <class V> void schema(V& v, Module::EmbedSite& e) {
    v.ref(CxfTag_node, e.node);
    v.wide(CxfTag_start, CxfTag_start_hi, e.start, size_t{0});
}
template <class V> void schema(V& v, Module::ConditionBlock& b) {
    v.nodes(CxfTag_conditions, b.conditions);
    v.ref(CxfTag_block, b.block);
    v.ref(CxfTag_match_, b.match);
    v.ref(CxfTag_arm, b.arm);
    v.wide(CxfTag_start, CxfTag_start_hi, b.start, size_t{0});
}
// The tree first; embeds and condition_blocks last, since they point into it. The literal flags
// (`text_literals`, `c_text_literals`) are Module-node tags too, read by the Reader for
// finish_module (Writer::module / Reader::module).
template <class V> void schema(V& v, Module& m) {
    v.text(m.name);
    v.span_field(CxfTag_doc, CxfTag_doc_end, m.doc);
    v.nodes(CxfTag_target_conditions, m.target_conditions);
    v.flag(CxfTag_inactive, m.inactive);
    v.nodes(CxfTag_std_only, m.std_only);
    v.nodes(CxfTag_pkg_only, m.pkg_only); // D1106: same entries as std_only
    v.nodes(CxfTag_imports, m.imports);
    v.nodes(CxfTag_constants, m.constants);
    v.nodes(CxfTag_aliases, m.aliases);
    v.nodes(CxfTag_structures, m.structures);
    v.nodes(CxfTag_enumerations, m.enumerations);
    v.nodes(CxfTag_globals, m.globals);
    v.nodes(CxfTag_interfaces, m.interfaces);
    v.nodes(CxfTag_functions, m.functions);
    v.nodes(CxfTag_statement_records, m.statement_records);
    v.nodes(CxfTag_conformances, m.conformances);
    v.nodes(CxfTag_associated_definitions, m.associated_definitions);
    v.nodes(CxfTag_explicit_owner_args, m.explicit_owner_args);
    v.nodes(CxfTag_static_asserts, m.static_asserts);
    v.strs(CxfTag_condition_inputs, m.condition_inputs);
    v.unencoded(!m.constant_index && !m.alias_index && m.synthesized_methods.empty(),
                "Module checker state");
    v.nodes(CxfTag_embeds, m.embeds);
    v.nodes(CxfTag_condition_blocks, m.condition_blocks);
}

// The Type constructors a Type node replays (ast.cx "Type"), shared by the Reader and the
// Writer's own check that the replay rebuilds the exported Type exactly.
struct TypeParts {
    TypeRecipe recipe = ty_named;
    std::string text;              // ty_named: the name; ty_fn_interface: Fn / FnMut / FnOnce
    Type::Form form = Type::Named; // ty_compose
    std::optional<Type> element;   // compose / array / result / fn: required
    std::optional<Type> error;     // ty_result
    uint64_t length = 0;           // ty_array
    std::string length_text;       // ty_array
    std::vector<Type> params;      // fn pointer / interface
    bool c_abi = false, variadic = false;
    Abi abi = Abi::C;
};
// Nullopt when a required part is missing.
std::optional<Type> replay_type(TypeParts parts);

// One arena in host memory (the Writer's output; view() = the CxfAst the Reader takes).
struct Arena {
    std::vector<uint8_t> kinds{0}, subs{0};
    std::vector<uint32_t> starts{0}, ends{0}, texts{0}, firsts{0}, lens{0};
    std::vector<uint32_t> extra;
    std::string strings;
    std::vector<uint32_t> string_ends;
    std::vector<uint32_t> diags;
    std::string diag_bytes;
    uint32_t diag_count = 0;
    uint32_t root = 0;
    CxfAst view() const;
};

// A C++ value the arena format cannot carry (a checker-only field set, a span past u32, a Type
// no constructor replays): the round trip reports it as E9000.
struct Unencodable : std::runtime_error {
    using std::runtime_error::runtime_error;
};
// A view that breaks the format (an id or index out of bounds, a wrong child kind, an unknown or
// duplicated tag, a cycle, a missing Type part): the Reader reports it as E9000, never UB.
struct Malformed : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// ast_export.cpp. The literal flags become the Module tags `text_literals` / `c_text_literals`.
void export_module(const Module& m, bool text_literals, bool c_text_literals, Arena& out);
void export_lazy_body(const Stmt& body, Arena& out);
// Diagnostics in order (code `Ennnn` -> nnnn; the location is rebuilt from the span on import).
void export_diagnostics(const std::vector<Diagnostic>& diagnostics, Arena& out);

// ast_import.cpp. `limits` bound the Reader's recursion (nesting + expression + 256).
struct ImportLimits {
    size_t depth = 0;
    size_t source_size = 0;
};
struct ImportedModule {
    Module module;
    bool text_literals = false, c_text_literals = false;
};
ImportedModule import_module(const CxfAst& view, const ImportLimits& limits);
S import_lazy_body(const CxfAst& view, const ImportLimits& limits);
// Checks every diagnostic record first (Malformed), then reports them on `source` in order
// (Source::fail numbering, each caught), so a malformed list adds nothing.
void replay_diagnostics(Source& source, const CxfAst& view);
} // namespace crux::frontend_cx::ast
