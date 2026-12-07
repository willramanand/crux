// P3.2 AST dump (docs/architecture/frontend-crux.md "Differential harness"): the test-only
// CRUX_INTERNAL_DUMP=ast:<path> appends, per parse(), a deterministic text dump of the Module the
// parser produced (and per successful lazy body, the body), so scripts/frontend_diff.py can diff
// the C++ parser against the Crux parser, whose output is imported into the same structs.
//
// Block: `file <path> <what> <frontend>` (what = file | lazy; frontend = cxx | crux), the header
// `crux-ast-1`, then one line per field, indented two spaces per nesting level. Rules that make it
// comparable:
//  - A field at its default (empty string / list, false, 0, -1 for a symbol) prints nothing, so a
//    default and an absent field agree; every list prints its count first, null list elements print
//    `null`.
//  - Strings are quoted, every byte outside printable ASCII (and `"` `\`) as \xNN: one line each.
//  - Spans are `start..end`. Pointers into other units (Interface*, Structure*, ...) are checker
//    state and skipped; identity of shared children never prints, only values.
//  - Module::embeds / condition_blocks hold raw pointers into the tree: they print the preorder
//    ordinal of the Expr / Stmt / MatchArm they point to (assigned as the dump walks the tree).
#include "crux.hpp"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>

namespace crux {
namespace {
const std::string& dump_path() {
    static const std::string path = [] {
        const auto value = environment_value("CRUX_INTERNAL_DUMP").value_or("");
        return value.starts_with("ast:") ? value.substr(4) : std::string();
    }();
    return path;
}

std::string wide_text(Wide value) {
    using Unsigned = unsigned _BitInt(256);
    const bool negative = value < 0;
    Unsigned magnitude = negative ? static_cast<Unsigned>(0) - static_cast<Unsigned>(value)
                                  : static_cast<Unsigned>(value);
    std::string digits;
    do {
        digits += static_cast<char>('0' + static_cast<int>(magnitude % 10));
        magnitude /= 10;
    } while (magnitude != 0);
    if (negative) {
        digits += '-';
    }
    std::reverse(digits.begin(), digits.end());
    return digits;
}

std::string quote(std::string_view text) {
    static constexpr char hex[] = "0123456789abcdef";
    std::string out = "\"";
    for (const char c : text) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte >= 0x20 && byte < 0x7f && c != '"' && c != '\\') {
            out += c;
        } else {
            out += "\\x";
            out += hex[byte >> 4];
            out += hex[byte & 15];
        }
    }
    return out + '"';
}

const char* form_name(Type::Form form) {
    switch (form) {
    case Type::Named:
        return "Named";
    case Type::Optional:
        return "Optional";
    case Type::SharedReference:
        return "SharedReference";
    case Type::MutableReference:
        return "MutableReference";
    case Type::Owner:
        return "Owner";
    case Type::Result:
        return "Result";
    case Type::Array:
        return "Array";
    case Type::Parameter:
        return "Parameter";
    case Type::Pointer:
        return "Pointer";
    case Type::ConstPointer:
        return "ConstPointer";
    case Type::Interface:
        return "Interface";
    case Type::FnPointer:
        return "FnPointer";
    case Type::Tuple:
        return "Tuple";
    }
    return "?";
}

const char* expr_kind_name(Expr::Kind kind) {
    switch (kind) {
    case Expr::Integer:
        return "Integer";
    case Expr::Float:
        return "Float";
    case Expr::Boolean:
        return "Boolean";
    case Expr::Name:
        return "Name";
    case Expr::Call:
        return "Call";
    case Expr::Unary:
        return "Unary";
    case Expr::Binary:
        return "Binary";
    case Expr::Cast:
        return "Cast";
    case Expr::Initializer:
        return "Initializer";
    case Expr::Member:
        return "Member";
    case Expr::Null:
        return "Null";
    case Expr::Present:
        return "Present";
    case Expr::OptionalTest:
        return "OptionalTest";
    case Expr::Borrow:
        return "Borrow";
    case Expr::Dereference:
        return "Dereference";
    case Expr::Move:
        return "Move";
    case Expr::MethodCall:
        return "MethodCall";
    case Expr::Temporary:
        return "Temporary";
    case Expr::PlaceValue:
        return "PlaceValue";
    case Expr::New:
        return "New";
    case Expr::Variant:
        return "Variant";
    case Expr::Match:
        return "Match";
    case Expr::Try:
        return "Try";
    case Expr::Await:
        return "Await";
    case Expr::ArrayLiteral:
        return "ArrayLiteral";
    case Expr::ArrayRepeat:
        return "ArrayRepeat";
    case Expr::Index:
        return "Index";
    case Expr::Length:
        return "Length";
    case Expr::Subslice:
        return "Subslice";
    case Expr::RawAddress:
        return "RawAddress";
    case Expr::PointerMethod:
        return "PointerMethod";
    }
    return "?";
}

const char* stmt_kind_name(Stmt::Kind kind) {
    switch (kind) {
    case Stmt::Block:
        return "Block";
    case Stmt::Binding:
        return "Binding";
    case Stmt::Expression:
        return "Expression";
    case Stmt::Assign:
        return "Assign";
    case Stmt::If:
        return "If";
    case Stmt::IfLet:
        return "IfLet";
    case Stmt::While:
        return "While";
    case Stmt::For:
        return "For";
    case Stmt::ConstFor:
        return "ConstFor";
    case Stmt::Return:
        return "Return";
    case Stmt::Break:
        return "Break";
    case Stmt::Continue:
        return "Continue";
    case Stmt::Defer:
        return "Defer";
    case Stmt::Match:
        return "Match";
    case Stmt::Discard:
        return "Discard";
    }
    return "?";
}

const char* literal_name(Expr::Literal literal) {
    switch (literal) {
    case Expr::Literal::Number:
        return "Number";
    case Expr::Literal::Char:
        return "Char";
    case Expr::Literal::Byte:
        return "Byte";
    case Expr::Literal::Text:
        return "Text";
    case Expr::Literal::Bytes:
        return "Bytes";
    case Expr::Literal::CText:
        return "CText";
    case Expr::Literal::WText:
        return "WText";
    case Expr::Literal::DirEntries:
        return "DirEntries";
    }
    return "?";
}

const char* c_abi_name(Function::CAbi kind) {
    switch (kind) {
    case Function::CAbi::None:
        return "None";
    case Function::CAbi::Extern:
        return "Extern";
    case Function::CAbi::Export:
        return "Export";
    case Function::CAbi::Local:
        return "Local";
    }
    return "?";
}

const char* predicate_kind_name(TargetPredicate::Kind kind) {
    switch (kind) {
    case TargetPredicate::Leaf:
        return "Leaf";
    case TargetPredicate::Any:
        return "Any";
    case TargetPredicate::All:
        return "All";
    case TargetPredicate::Not:
        return "Not";
    }
    return "?";
}

// A Type equal to a default-constructed one (`void`, nothing attached): not worth a line.
bool plain_default(const Type& t) {
    return t.form == Type::Named && t.name == "void" && t.length == 0 && t.length_text.empty() &&
           !t.length_expr && t.spelling.empty() && !t.element && !t.error && !t.traits && !t.args &&
           !t.self_spelled && !t.params;
}

class Dumper {
  public:
    std::string out;

    // The block of one parsed module.
    void module(const Module& m) {
        text("name", m.name);
        span("doc", m.doc);
        conditions("target_conditions", m.target_conditions);
        flag("inactive", m.inactive);
        list("std_only", m.std_only, [&](const auto& label, const auto& entry) {
            line(label + " " + quote(entry.first) + " " + spans(entry.second));
        });
        list("pkg_only", m.pkg_only, [&](const auto& label, const auto& entry) {
            line(label + " " + quote(entry.first) + " " + spans(entry.second));
        });
        list("imports", m.imports, [&](const auto& l, const auto& v) { import_decl(l, v); });
        list("constants", m.constants, [&](const auto& l, const auto& v) { constant(l, v); });
        list("aliases", m.aliases, [&](const auto& l, const auto& v) { alias(l, v); });
        list("structures", m.structures, [&](const auto& l, const auto& v) { structure(l, v); });
        list("enumerations", m.enumerations,
             [&](const auto& l, const auto& v) { enumeration(l, v); });
        list("globals", m.globals, [&](const auto& l, const auto& v) { global(l, v); });
        list("interfaces", m.interfaces, [&](const auto& l, const auto& v) { interface(l, v); });
        list("functions", m.functions, [&](const auto& l, const auto& v) { function(l, v); });
        list("statement_records", m.statement_records,
             [&](const auto& l, const auto& v) { statement_record(l, v); });
        list("conformances", m.conformances,
             [&](const auto& l, const auto& v) { conformance(l, v); });
        list("associated_definitions", m.associated_definitions,
             [&](const auto& l, const auto& v) { associated_definition(l, v); });
        list("explicit_owner_args", m.explicit_owner_args, [&](const auto& l, const auto& v) {
            line(l + " " + spans(v.span));
            ++depth;
            text("owner", v.owner);
            text("suggestion", v.suggestion);
            strings("respell", v.respell);
            --depth;
        });
        list("static_asserts", m.static_asserts, [&](const auto& l, const auto& v) {
            line(l + " " + spans(v.span));
            ++depth;
            expr_field("expr", v.expr.get());
            conditions("target_conditions", v.target_conditions);
            --depth;
        });
        strings("condition_inputs", m.condition_inputs);
        list("embeds", m.embeds, [&](const auto& l, const auto& v) {
            line(l + " node " + ordinal(v.node) + " start " + std::to_string(v.start));
        });
        list("condition_blocks", m.condition_blocks, [&](const auto& l, const auto& v) {
            line(l + " start " + std::to_string(v.start) + " block " + ordinal(v.block) +
                 " match " + ordinal(v.match) + " arm " + ordinal(v.arm));
            ++depth;
            conditions("conditions", v.conditions);
            --depth;
        });
    }

    // The block of one lazily parsed fn body.
    void lazy_body(const Function& f) {
        text("function", f.name);
        line("span " + spans(f.span));
        stmt_field("body", f.body.get());
    }

  private:
    int depth = 0;
    size_t next_id = 0;
    std::unordered_map<const void*, size_t> ids;

    void line(const std::string& value) {
        out.append(static_cast<size_t>(depth) * 2, ' ');
        out += value;
        out += '\n';
    }
    static std::string spans(Span s) {
        return std::to_string(s.start) + ".." + std::to_string(s.end);
    }
    std::string ordinal(const void* node) const {
        const auto at = ids.find(node);
        return at == ids.end() ? std::string("?") : std::to_string(at->second);
    }
    void text(const char* key, const std::string& value) {
        if (!value.empty()) {
            line(std::string(key) + " " + quote(value));
        }
    }
    void flag(const char* key, bool value) {
        if (value) {
            line(key);
        }
    }
    template <class T> void num(const char* key, T value, T fallback = T{}) {
        if (value != fallback) {
            line(std::string(key) + " " + std::to_string(value));
        }
    }
    void span(const char* key, Span value) {
        if (value.start != 0 || value.end != 0) {
            line(std::string(key) + " " + spans(value));
        }
    }
    void strings(const char* key, const std::vector<std::string>& values) {
        if (values.empty()) {
            return;
        }
        std::string row = std::string(key) + " " + std::to_string(values.size());
        for (const auto& value : values) {
            row += ' ' + quote(value);
        }
        line(row);
    }
    template <class T> void numbers(const char* key, const std::vector<T>& values) {
        if (values.empty()) {
            return;
        }
        std::string row = std::string(key) + " " + std::to_string(values.size());
        for (const auto& value : values) {
            row += ' ' + std::to_string(value);
        }
        line(row);
    }
    // `key count` then the elements as `[i]` children.
    template <class T, class F> void list(const char* key, const std::vector<T>& items, F&& each) {
        if (items.empty()) {
            return;
        }
        line(std::string(key) + " " + std::to_string(items.size()));
        ++depth;
        for (size_t i = 0; i < items.size(); ++i) {
            each("[" + std::to_string(i) + "]", items[i]);
        }
        --depth;
    }

    void predicate(const std::string& label, const TargetPredicate& p) {
        line(label + " " + predicate_kind_name(p.kind) + " " + quote(p.predicate) + " " +
             quote(p.value) + " " + spans(p.span));
        ++depth;
        conditions("children", p.children);
        --depth;
    }
    void conditions(const char* key, const std::vector<TargetPredicate>& values) {
        list(key, values, [&](const auto& l, const auto& v) { predicate(l, v); });
    }
    void builtins(const char* key, const std::vector<BuiltinAnnotation>& values) {
        list(key, values, [&](const std::string& label, const BuiltinAnnotation& a) {
            line(label + " " + quote(a.space) + " " + quote(a.name) + " " + spans(a.span));
            ++depth;
            if (a.number) {
                line("number " + std::to_string(*a.number));
            }
            if (a.text) {
                line("text " + quote(*a.text));
            }
            strings("more_texts", a.more_texts);
            if (a.constant) {
                line("constant " + quote(*a.constant));
            }
            span("constant_span", a.constant_span);
            --depth;
        });
    }

    void type_arguments(const std::string& key, const TypeArguments& args) {
        line(key + " " + std::to_string(args.size()));
        ++depth;
        for (size_t i = 0; i < args.size(); ++i) {
            const auto& a = args[i];
            line("[" + std::to_string(i) + "] " + spans(a.span) + (a.resolved ? " resolved" : ""));
            ++depth;
            type("type", a.type);
            if (a.value) {
                expr("value", *a.value);
            }
            --depth;
        }
        --depth;
    }
    void types(const char* key, const std::vector<Type>& values) {
        list(key, values, [&](const auto& l, const Type& t) { type(l, t); });
    }
    void type_if(const char* key, const Type& t) {
        if (!plain_default(t)) {
            type(key, t);
        }
    }
    void optional_type(const char* key, const std::optional<Type>& t) {
        if (t) {
            type(key, *t);
        }
    }
    void optional_type(const char* key, const OptionalType& t) {
        if (t) {
            type(key, *t);
        }
    }
    void type(const std::string& key, const Type& t) {
        line(key + " Type " + form_name(t.form) + " " + quote(t.name.str()));
        ++depth;
        if (t.length != 0) {
            line("length " + std::to_string(t.length));
        }
        text("length_text", t.length_text);
        if (t.length_expr) {
            expr("length_expr", *t.length_expr);
        }
        text("spelling", t.spelling);
        if (t.element) {
            type("element", *t.element);
        }
        if (t.error) {
            type("error", *t.error);
        }
        if (t.traits) {
            const auto& x = *t.traits;
            std::string row = "traits";
            const auto add = [&](const char* name, bool value) {
                row += std::string(" ") + name + "=" + (value ? "1" : "0");
            };
            add("copyable", x.copyable);
            add("cleanup", x.cleanup);
            add("destructor", x.destructor);
            add("enumeration", x.enumeration);
            add("results", x.results);
            add("parametric", x.parametric);
            add("never_drops", x.never_drops);
            add("interior_root", x.interior_root);
            add("interior", x.interior);
            add("borrows", x.borrows);
            add("mutable_borrows", x.mutable_borrows);
            add("loan_drop", x.loan_drop);
            add("linear_root", x.linear_root);
            add("linear", x.linear);
            add("released_linear", x.released_linear);
            line(row);
        }
        if (t.args) {
            type_arguments("args", *t.args);
        }
        flag("self_spelled", t.self_spelled);
        if (t.params) {
            line("params " + std::to_string(t.params->size()));
            ++depth;
            for (size_t i = 0; i < t.params->size(); ++i) {
                type("[" + std::to_string(i) + "]", (*t.params)[i]);
            }
            --depth;
        }
        --depth;
    }

    void generic(const std::string& label, const GenericParam& g) {
        line(label + " " + quote(g.name) + " " + spans(g.span));
        ++depth;
        strings("bounds", g.bounds);
        optional_type("const_type", g.const_type);
        flag("linear", g.linear);
        flag("ref", g.ref);
        optional_type("default_type", g.default_type);
        type_if("type", g.type);
        flag("copy_bound", g.copy_bound);
        flag("linear_bound", g.linear_bound);
        flag("plain_bound", g.plain_bound);
        flag("share_bound", g.share_bound);
        flag("transfer_bound", g.transfer_bound);
        list("bound_args", g.bound_args, [&](const std::string& l, const auto& args) {
            if (args) {
                type_arguments(l, *args);
            } else {
                line(l + " null");
            }
        });
        list("interface_args", g.interface_args, [&](const std::string& l, const auto& row) {
            line(l + " " + std::to_string(row.size()));
            ++depth;
            for (size_t i = 0; i < row.size(); ++i) {
                type("[" + std::to_string(i) + "]", row[i]);
            }
            --depth;
        });
        optional_type("fn_bound", g.fn_bound);
        optional_type("fn_signature", g.fn_signature);
        flag("fn_bound_mutable", g.fn_bound_mutable);
        flag("fn_bound_once", g.fn_bound_once);
        generics("projections", g.projections);
        --depth;
    }
    void generics(const char* key, const std::vector<GenericParam>& values) {
        list(key, values, [&](const auto& l, const auto& v) { generic(l, v); });
    }

    void expr_field(const char* key, const Expr* e) {
        if (e) {
            expr(key, *e);
        }
    }
    void expr_item(const std::string& label, const Expr* e) {
        if (e) {
            expr(label, *e);
        } else {
            line(label + " null");
        }
    }
    void expr(const std::string& key, const Expr& e) {
        ids.emplace(&e, next_id++);
        line(key + " Expr " + expr_kind_name(e.kind) + " " + spans(e.span));
        ++depth;
        text("text", e.text);
        list("args", e.args, [&](const std::string& l, const auto& a) { expr_item(l, a.get()); });
        list("arms", e.arms, [&](const std::string& l, const auto& a) {
            if (a) {
                arm(l, *a);
            } else {
                line(l + " null");
            }
        });
        if (e.count) {
            expr("count", *e.count);
        }
        type_if("type", e.type);
        type_if("cast_type", e.cast_type);
        if (e.constant) {
            line("constant " + wide_text(*e.constant));
        }
        if (e.floating_constant) {
            char buffer[64];
            std::snprintf(buffer, sizeof buffer, "%a", *e.floating_constant);
            line(std::string("floating_constant ") + buffer);
        }
        num("symbol", e.symbol, -1);
        num("dyn_slot", e.dyn_slot, -1);
        flag("parenthesized", e.parenthesized);
        flag("raw_value_read", e.raw_value_read);
        flag("range_index", e.range_index);
        flag("rest_defaults", e.rest_defaults);
        if (e.literal != Expr::Literal::Number) {
            line(std::string("literal ") + literal_name(e.literal));
        }
        flag("type_args_on_type", e.type_args_on_type);
        flag("self_spelled", e.self_spelled);
        flag("params_pack", e.params_pack);
        num("tree_depth", e.tree_depth, size_t{1});
        num("module_segments", e.module_segments);
        if (e.type_args) {
            type_arguments("type_args", *e.type_args);
        }
        text("link_name", e.link_name);
        if (e.bound_arguments) {
            types("bound_arguments", *e.bound_arguments);
        }
        if (e.borrow_source) {
            line("borrow_source " + std::to_string(*e.borrow_source));
        }
        numbers("borrow_field", e.borrow_field);
        flag("borrow_carried", e.borrow_carried);
        if (e.borrow_sources_more) {
            numbers("borrow_sources_more", *e.borrow_sources_more);
        }
        flag("is_place", e.is_place);
        flag("mutable_place", e.mutable_place);
        flag("yield_value", e.yield_value);
        flag("redundant_cast", e.redundant_cast);
        flag("union_member", e.union_member);
        num("packed_align", e.packed_align);
        num("bit_width", e.bit_width);
        flag("terminates", e.terminates);
        flag("statement_match", e.statement_match);
        flag("operands_first", e.operands_first);
        flag("fresh_loan", e.fresh_loan);
        flag("carried_view", e.carried_view);
        flag("store_result", e.store_result);
        flag("scoped_spawn", e.scoped_spawn);
        flag("interpolation", e.interpolation);
        flag("prechecked", e.prechecked);
        flag("result_constructor", e.result_constructor);
        num("wrap", e.wrap, -1);
        flag("layout_query", e.layout_query);
        flag("embed_pending", e.embed_pending);
        strings("field_names", e.field_names);
        numbers("field_indices", e.field_indices);
        --depth;
    }

    void stmt_field(const char* key, const Stmt* s) {
        if (s) {
            stmt(key, *s);
        }
    }
    void stmt(const std::string& key, const Stmt& s) {
        ids.emplace(&s, next_id++);
        line(key + " Stmt " + stmt_kind_name(s.kind) + " " + spans(s.span));
        ++depth;
        text("name", s.name);
        text("op", s.op);
        text("label", s.label);
        flag("mutable_binding", s.mutable_binding);
        flag("value_first", s.value_first);
        flag("unsafe_block", s.unsafe_block);
        flag("if_let_pattern", s.if_let_pattern);
        flag("range_for", s.range_for);
        flag("for_in", s.for_in);
        flag("for_exclusive", s.for_exclusive);
        flag("for_enumerate", s.for_enumerate);
        flag("destructure_part", s.destructure_part);
        flag("destructure_end", s.destructure_end);
        if (s.destructure) {
            const auto& d = *s.destructure;
            line("destructure");
            ++depth;
            type("type", d.type);
            strings("fields", d.fields);
            strings("names", d.names);
            list("spans", d.spans, [&](const std::string& l, Span v) { line(l + " " + spans(v)); });
            flag("rest", d.rest);
            numbers("indices", d.indices);
            num("arity", d.arity);
            flag("tuple", d.tuple);
            flag("allow_ref", d.allow_ref);
            --depth;
        }
        optional_type("annotation", s.annotation);
        type_if("type", s.type);
        num("symbol", s.symbol, -1);
        num("loop_depth", s.loop_depth, -1);
        expr_field("expr", s.expr.get());
        expr_field("condition", s.condition.get());
        expr_field("place", s.place.get());
        list("statements", s.statements, [&](const std::string& l, const auto& c) {
            if (c) {
                stmt(l, *c);
            } else {
                line(l + " null");
            }
        });
        stmt_field("body", s.body.get());
        stmt_field("otherwise", s.otherwise.get());
        stmt_field("init", s.init.get());
        stmt_field("increment", s.increment.get());
        --depth;
    }

    void value_patterns(const char* key, const std::vector<MatchValuePattern>& values) {
        list(key, values, [&](const std::string& l, const MatchValuePattern& v) {
            line(l + " " + spans(v.span) + (v.exclusive ? " exclusive" : ""));
            ++depth;
            expr_field("low", v.low.get());
            expr_field("high", v.high.get());
            --depth;
        });
    }
    static const char* pattern_kind_name(MatchPattern::Kind kind) {
        switch (kind) {
        case MatchPattern::Kind::Wildcard:
            return "Wildcard";
        case MatchPattern::Kind::Binding:
            return "Binding";
        case MatchPattern::Kind::Tuple:
            return "Tuple";
        case MatchPattern::Kind::Struct:
            return "Struct";
        case MatchPattern::Kind::Value:
            return "Value";
        case MatchPattern::Kind::Bool:
            return "Bool";
        case MatchPattern::Kind::Variant:
            return "Variant";
        }
        return "?";
    }
    void pattern(const std::string& key, const MatchPattern& p) {
        line(key + " MatchPattern " + pattern_kind_name(p.kind) + " " + spans(p.span));
        ++depth;
        text("name", p.name);
        optional_type("struct_type", p.struct_type);
        list("entries", p.entries, [&](const std::string& l, const MatchPattern::Entry& e) {
            line(l + " " + quote(e.key) + " " + spans(e.span));
            if (e.sub) {
                ++depth;
                pattern("sub", *e.sub);
                --depth;
            }
        });
        value_patterns("values", p.values);
        flag("bool_val", p.bool_val);
        num("arity", p.arity);
        flag("rest", p.rest);
        --depth;
    }
    void arm(const std::string& key, const MatchArm& a) {
        ids.emplace(&a, next_id++);
        line(key + " MatchArm " + spans(a.span));
        ++depth;
        text("variant", a.variant);
        strings("fields", a.fields);
        strings("bindings", a.bindings);
        numbers("field_indices", a.field_indices);
        numbers("symbols", a.symbols);
        types("types", a.types);
        num("variant_index", a.variant_index);
        flag("wildcard", a.wildcard);
        flag("terminates", a.terminates);
        flag("positional", a.positional);
        flag("is_struct_pattern", a.is_struct_pattern);
        value_patterns("values", a.values);
        if (a.pattern) {
            pattern("pattern", *a.pattern);
        }
        list("payload_patterns", a.payload_patterns, [&](const std::string& l, const auto& p) {
            if (p) {
                pattern(l, *p);
            } else {
                line(l + " null");
            }
        });
        expr_field("guard", a.guard.get());
        expr_field("expr", a.expr.get());
        stmt_field("body", a.body.get());
        conditions("target_conditions", a.target_conditions);
        --depth;
    }

    void parameter(const std::string& label, const Parameter& p) {
        line(label + " " + quote(p.name) + " " + spans(p.span));
        ++depth;
        type("type", p.type);
        flag("mutable_binding", p.mutable_binding);
        num("symbol", p.symbol, -1);
        flag("raw_address", p.raw_address);
        flag("params", p.params);
        --depth;
    }

    void function(const std::string& label, const Function& f) {
        line(label + " Function " + quote(f.name) + " " + spans(f.span));
        ++depth;
        text("link_name", f.link_name);
        builtins("annotations", f.annotations);
        text("inline_hint", f.inline_hint);
        text("destructor_target", f.destructor_target);
        text("borrow_from", f.borrow_from);
        strings("borrow_from_fields", f.borrow_from_fields);
        numbers("borrow_field", f.borrow_field);
        flag("borrow_carried", f.borrow_carried);
        flag("c_variadic", f.c_variadic);
        if (f.abi != Abi::C) {
            line(std::string("abi ") + abi_name(f.abi));
        }
        num("dyn_slot", f.dyn_slot, -1);
        if (f.borrow_source) {
            line("borrow_source " + std::to_string(*f.borrow_source));
        }
        strings("borrow_from_more", f.borrow_from_more);
        if (f.borrow_sources_more) {
            numbers("borrow_sources_more", *f.borrow_sources_more);
        }
        flag("public_symbol", f.public_symbol);
        flag("package_only", f.package_only);
        flag("receiver", f.receiver);
        flag("linear_consumer", f.linear_consumer);
        flag("fresh_loan", f.fresh_loan);
        flag("carried_view", f.carried_view);
        flag("foreign_symbol", f.foreign_symbol);
        flag("foreign_table", f.foreign_table);
        flag("reflect_query", f.reflect_query);
        flag("store_result", f.store_result);
        flag("scoped_spawn", f.scoped_spawn);
        flag("scope_entry", f.scope_entry);
        flag("scope_body", f.scope_body);
        flag("unsafe_function", f.unsafe_function);
        flag("const_fn", f.const_fn);
        flag("const_ready", f.const_ready);
        strings("target_features", f.target_features);
        strings("inherited_target_features", f.inherited_target_features);
        if (f.c_abi != Function::CAbi::None) {
            line(std::string("c_abi ") + c_abi_name(f.c_abi));
        }
        flag("never_result", f.never_result);
        flag("instance", f.instance);
        flag("async_function", f.async_function);
        flag("generator", f.generator);
        generics("generics", f.generics);
        generics("owner_bounds", f.owner_bounds);
        span("owner_bounds_span", f.owner_bounds_span);
        num("owner_generics", f.owner_generics);
        optional_type("method_type", f.method_type);
        if (f.conformance_statement) {
            line("conformance_statement " + std::to_string(*f.conformance_statement));
        }
        numbers("also_implements", f.also_implements);
        optional_type("receiver_path", f.receiver_path);
        optional_type("conformance_qualifier", f.conformance_qualifier);
        if (f.bound_arguments) {
            types("bound_arguments", *f.bound_arguments);
        }
        type("result", f.result);
        list("parameters", f.parameters, [&](const auto& l, const auto& p) { parameter(l, p); });
        if (!f.replaces_parameters.empty()) {
            std::string row = "replaces_parameters " + std::to_string(f.replaces_parameters.size());
            for (const bool value : f.replaces_parameters) {
                row += value ? " 1" : " 0";
            }
            line(row);
        }
        list("replacement_spans", f.replacement_spans,
             [&](const std::string& l, Span v) { line(l + " " + spans(v)); });
        list("replacement_calls", f.replacement_calls,
             [&](const std::string& l, const ReplacementCall& c) {
                 line(l + " " + quote(c.callee) + " " + std::to_string(c.callee_parameter) + " " +
                      std::to_string(c.parameter) + " " + spans(c.span));
             });
        stmt_field("body", f.body.get());
        span("lazy_body", f.lazy_body);
        flag("body_portable", f.body_portable);
        flag("summary_skipped", f.summary_skipped);
        conditions("target_conditions", f.target_conditions);
        flag("poisoned", f.poisoned);
        flag("sealed_builtin", f.sealed_builtin);
        flag("builtin", f.builtin);
        flag("placeholder", f.placeholder);
        flag("partial_body", f.partial_body);
        flag("expression_body", f.expression_body);
        flag("closure", f.closure);
        strings("closure_outer", f.closure_outer);
        strings("closure_moves", f.closure_moves);
        list("closure_captures", f.closure_captures,
             [&](const std::string& l, const Function::Capture& c) {
                 line(l + " " + quote(c.name));
                 ++depth;
                 flag("assigned", c.assigned);
                 flag("receiver", c.receiver);
                 flag("called", c.called);
                 flag("by_copy", c.by_copy);
                 flag("written_through", c.written_through);
                 num("reborrow", static_cast<unsigned>(c.reborrow));
                 flag("moved", c.moved);
                 flag("consumed", c.consumed);
                 strings("methods", c.methods);
                 list("passed", c.passed, [&](const std::string& pl, const auto& entry) {
                     line(pl + " " + quote(entry.first) + " " + std::to_string(entry.second));
                 });
                 --depth;
             });
        flag("closure_scanned", f.closure_scanned);
        flag("closure_rewritten", f.closure_rewritten);
        list("partial_moves", f.partial_moves, [&](const std::string& l, const auto& entry) {
            line(l + " " + std::to_string(entry.first));
            ++depth;
            numbers("path", entry.second);
            --depth;
        });
        span("doc", f.doc);
        flag("test", f.test);
        flag("test_serial", f.test_serial);
        text("test_name", f.test_name);
        text("test_panics", f.test_panics);
        strings("test_tags", f.test_tags);
        --depth;
    }

    void constant(const std::string& label, const Constant& c) {
        line(label + " Constant " + quote(c.name) + " " + spans(c.span));
        ++depth;
        text("link_name", c.link_name);
        type("type", c.type);
        expr_field("expr", c.expr.get());
        flag("public_symbol", c.public_symbol);
        num("symbol", c.symbol, -1);
        conditions("target_conditions", c.target_conditions);
        flag("poisoned", c.poisoned);
        flag("placeholder", c.placeholder);
        flag("late", c.late);
        span("doc", c.doc);
        --depth;
    }
    void import_decl(const std::string& label, const Import& i) {
        line(label + " Import " + quote(i.path) + " " + quote(i.alias) + " " + spans(i.span));
        ++depth;
        conditions("target_conditions", i.target_conditions);
        flag("public_symbol", i.public_symbol);
        --depth;
    }
    void field(const std::string& label, const Field& f) {
        line(label + " Field " + quote(f.name) + " " + spans(f.span));
        ++depth;
        type("type", f.type);
        flag("public_symbol", f.public_symbol);
        flag("package_only", f.package_only);
        span("doc", f.doc);
        builtins("annotations", f.annotations);
        flag("has_default", f.has_default);
        --depth;
    }
    void fields(const char* key, const std::vector<Field>& values) {
        list(key, values, [&](const auto& l, const auto& v) { field(l, v); });
    }
    void structure(const std::string& label, const Structure& s) {
        line(label + " Structure " + quote(s.name) + " " + spans(s.span));
        ++depth;
        text("module_name", s.module_name);
        num("instance_depth", s.instance_depth);
        list("async_slots", s.async_slots, [&](const std::string& l, const auto& slot) {
            line(l + " " + std::to_string(slot.symbol) + " " + std::to_string(slot.value) + " " +
                 std::to_string(slot.flag));
        });
        num("async_states", s.async_states);
        span("doc", s.doc);
        fields("fields", s.fields);
        generics("generics", s.generics);
        types("written_fields", s.written_fields);
        types("instance_args", s.instance_args);
        conditions("target_conditions", s.target_conditions);
        builtins("annotations", s.annotations);
        list("c_enum_members", s.c_enum_members,
             [&](const std::string& l, const Structure::CEnumMember& m) {
                 line(l + " " + quote(m.name) + " " + quote(m.value) + " " + spans(m.span));
             });
        strings("linear_consumers", s.linear_consumers);
        type_if("type", s.type);
        flag("public_symbol", s.public_symbol);
        flag("root_made", s.root_made);
        flag("poisoned", s.poisoned);
        flag("placeholder", s.placeholder);
        flag("c_layout", s.c_layout);
        flag("reflect", s.reflect);
        flag("c_union", s.c_union);
        flag("ref_struct", s.ref_struct);
        flag("linear", s.linear);
        flag("closure_mutable", s.closure_mutable);
        flag("closure_once", s.closure_once);
        flag("distinct", s.distinct);
        flag("c_enum", s.c_enum);
        flag("c_opaque", s.c_opaque);
        flag("unsafe_share", s.unsafe_share);
        flag("unsafe_transfer", s.unsafe_transfer);
        numbers("share_needs", s.share_needs);
        numbers("transfer_needs", s.transfer_needs);
        --depth;
    }
    void enumeration(const std::string& label, const Enumeration& e) {
        line(label + " Enumeration " + quote(e.name) + " " + spans(e.span));
        ++depth;
        text("module_name", e.module_name);
        type_if("type", e.type);
        optional_type("repr_type", e.repr_type);
        span("repr_span", e.repr_span);
        flag("public_symbol", e.public_symbol);
        list("variants", e.variants, [&](const std::string& l, const Variant& v) {
            line(l + " Variant " + quote(v.name) + " " + spans(v.span));
            ++depth;
            fields("fields", v.fields);
            span("doc", v.doc);
            flag("wraps", v.wraps);
            expr_field("discriminant", v.discriminant.get());
            conditions("target_conditions", v.target_conditions);
            flag("inactive", v.inactive);
            --depth;
        });
        generics("generics", e.generics);
        list("written_fields", e.written_fields, [&](const std::string& l, const auto& row) {
            line(l + " " + std::to_string(row.size()));
            ++depth;
            for (size_t i = 0; i < row.size(); ++i) {
                type("[" + std::to_string(i) + "]", row[i]);
            }
            --depth;
        });
        types("instance_args", e.instance_args);
        num("instance_depth", e.instance_depth);
        flag("root_made", e.root_made);
        conditions("target_conditions", e.target_conditions);
        flag("ref_enum", e.ref_enum);
        flag("linear", e.linear);
        flag("poisoned", e.poisoned);
        flag("placeholder", e.placeholder);
        num("import_phase", e.import_phase, 5);
        flag("reclaim", e.reclaim);
        flag("root_seen", e.root_seen);
        span("doc", e.doc);
        flag("unsafe_share", e.unsafe_share);
        flag("unsafe_transfer", e.unsafe_transfer);
        numbers("share_needs", e.share_needs);
        numbers("transfer_needs", e.transfer_needs);
        --depth;
    }
    void global(const std::string& label, const GlobalDeclaration& g) {
        line(label + " Global " + quote(g.name) + " " + spans(g.span));
        ++depth;
        optional_type("annotation", g.annotation);
        expr_field("initializer", g.initializer.get());
        type_if("type", g.type);
        text("link_name", g.link_name);
        conditions("target_conditions", g.target_conditions);
        builtins("annotations", g.annotations);
        span("doc", g.doc);
        flag("mutable_binding", g.mutable_binding);
        flag("public_symbol", g.public_symbol);
        flag("c_extern", g.c_extern);
        flag("dllimport", g.dllimport);
        flag("poisoned", g.poisoned);
        flag("is_static", g.is_static);
        flag("writable", g.writable);
        flag("per_thread", g.per_thread);
        num("size", g.size);
        num("align", g.align, std::uint64_t{1});
        text("image", g.image);
        num("unit", g.unit);
        --depth;
    }
    void associated_type(const std::string& label, const AssociatedType& a) {
        line(label + " AssociatedType " + quote(a.name) + " " + spans(a.span));
        ++depth;
        optional_type("type", a.type);
        optional_type("resolved", a.resolved);
        flag("ref", a.ref);
        span("doc", a.doc);
        if (a.head != std::string::npos) {
            line("head " + std::to_string(a.head));
        }
        generics("bound", a.bound);
        flag("bound_resolved", a.bound_resolved);
        --depth;
    }
    void interface(const std::string& label, const Interface& i) {
        line(label + " Interface " + quote(i.name) + " " + spans(i.span));
        ++depth;
        text("module_name", i.module_name);
        flag("public_symbol", i.public_symbol);
        generics("generics", i.generics);
        list("requirements", i.requirements, [&](const auto& l, const auto& v) { function(l, v); });
        list("types", i.types, [&](const auto& l, const auto& v) { associated_type(l, v); });
        list("constants", i.constants, [&](const std::string& l, const AssociatedConst& c) {
            line(l + " AssociatedConst " + quote(c.name) + " " + spans(c.span));
            ++depth;
            type("type", c.type);
            span("doc", c.doc);
            if (c.head != std::string::npos) {
                line("head " + std::to_string(c.head));
            }
            optional_type("resolved", c.resolved);
            --depth;
        });
        conditions("target_conditions", i.target_conditions);
        flag("poisoned", i.poisoned);
        flag("placeholder", i.placeholder);
        flag("unsafe_interface", i.unsafe_interface);
        span("doc", i.doc);
        --depth;
    }
    void alias(const std::string& label, const TypeAlias& a) {
        line(label + " TypeAlias " + quote(a.name) + " " + spans(a.span));
        ++depth;
        type("target", a.target);
        flag("public_symbol", a.public_symbol);
        conditions("target_conditions", a.target_conditions);
        generics("generics", a.generics);
        optional_type("resolved", a.resolved);
        flag("active", a.active);
        num("level", a.level);
        num("depth", a.depth);
        num("result_positions", a.result_positions);
        flag("poisoned", a.poisoned);
        flag("placeholder", a.placeholder);
        span("doc", a.doc);
        --depth;
    }
    void statement_record(const std::string& label, const StatementRecord& r) {
        line(label + " StatementRecord " + spans(r.span));
        ++depth;
        type("interface_type", r.interface_type);
        type("target", r.target);
        line("interface_span " + spans(r.interface_span));
        line("target_span " + spans(r.target_span));
        list("types", r.types, [&](const auto& l, const auto& v) { associated_type(l, v); });
        conditions("target_conditions", r.target_conditions);
        optional_type("resolved_target", r.resolved_target);
        flag("poisoned", r.poisoned);
        flag("unsafe_marker", r.unsafe_marker);
        --depth;
    }
    void conformance(const std::string& label, const ConformanceDecl& c) {
        line(label + " ConformanceDecl " + spans(c.span));
        ++depth;
        type("interface_type", c.interface_type);
        type("target", c.target);
        line("interface_span " + spans(c.interface_span));
        line("target_span " + spans(c.target_span));
        flag("unsafe_marker", c.unsafe_marker);
        flag("statement", c.statement);
        conditions("target_conditions", c.target_conditions);
        generics("statement_generics", c.statement_generics);
        span("doc", c.doc);
        optional_type("resolved_target", c.resolved_target);
        if (c.statement_record) {
            line("statement_record " + std::to_string(*c.statement_record));
        }
        if (c.owner) {
            line("owner " + std::to_string(*c.owner));
        }
        flag("owner_enumeration", c.owner_enumeration);
        flag("poisoned", c.poisoned);
        --depth;
    }
    void associated_definition(const std::string& label, const AssociatedDefinition& a) {
        line(label + " AssociatedDefinition " + quote(a.name) + " " + spans(a.span));
        ++depth;
        type("owner", a.owner);
        optional_type("interface", a.interface);
        type("type", a.type);
        conditions("target_conditions", a.target_conditions);
        optional_type("resolved", a.resolved);
        flag("statement", a.statement);
        flag("poisoned", a.poisoned);
        --depth;
    }
};

void emit(const Source& source, const char* what, const std::string& body) {
    std::string block =
        "file " + source.path + " " + what + (parse_hooked() ? " crux\n" : " cxx\n");
    block += "crux-ast-1\n";
    block += body;
    static std::mutex lock;
    const std::lock_guard<std::mutex> held(lock);
    std::ofstream out(dump_path(), std::ios::binary | std::ios::app);
    out.write(block.data(), static_cast<std::streamsize>(block.size()));
}
} // namespace

namespace {
thread_local bool ast_dump_paused = false;
} // namespace

bool dumps_paused() {
    return ast_dump_paused;
}
DumpPause::DumpPause() : previous(ast_dump_paused) {
    ast_dump_paused = true;
}
DumpPause::~DumpPause() {
    ast_dump_paused = previous;
}

void dump_module(const Source& source, const Module& module, const char* what) {
    if (dump_path().empty() || ast_dump_paused) {
        return;
    }
    Dumper dumper;
    dumper.module(module);
    emit(source, what, dumper.out);
}

void dump_lazy_body(const Source& source, const Function& function) {
    if (dump_path().empty()) {
        return;
    }
    Dumper dumper;
    dumper.lazy_body(function);
    emit(source, "lazy", dumper.out);
}
} // namespace crux
