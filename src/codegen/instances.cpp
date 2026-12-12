// R4c c4 slice 1 (D116, D117): monomorphization. Each generic fn call a CGU's functions make
// (directly or through other instances) becomes an instance: a clone of the generic fn's checked
// body with every Type::Parameter substituted (D115: never re-checked), linked under its mangled
// name (instance_link_name). partition() places each instance in every CGU that uses it
// (`linkonce_odr hidden` + comdat at O0, `internal` in the O2 whole-program CGU) and records the
// providing units, whose source the CGU's cache key folds (build_cache.cpp cgu_keys).
#include "codegen/instances.hpp"

#include "associated_projection.hpp"
#include "const_eval.hpp"
#include "crux.hpp"
#include "diagnostic_render.hpp"
#include "stack.hpp"
#include "summary.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <stdexcept>
#include <unordered_set>

namespace crux {
namespace {
// HX1.4 (L924 / L878): `Instantiator::clone` copies Expr / Stmt fields by hand and `create`
// copies the generic's Function fields, so a new field silently drops from every instance
// (fresh_loan did: L1437). The sizes pin the field lists on the Windows x64 Debug MSVC STL
// build (the dev / gate host; other layouts skip the pin): a size change fails here, so the new
// field gets copied (or knowingly skipped) and the size updated.
#if defined(_MSVC_STL_VERSION) && defined(_WIN64) && _ITERATOR_DEBUG_LEVEL == 2
// Phase 9: hybrid 8-byte TypeName, 4-byte CompactString/InternedString, link_name/Stmt::name
// -> 4-byte InternedString, and E/S -> 8-byte AstPtr (Expr 672 -> 624, Stmt 368 -> 312, Function
// 1512 -> 1496).
static_assert(sizeof(Expr) == 624, "Expr changed: copy the new field in Instantiator::clone");
static_assert(sizeof(Stmt) == 312, "Stmt changed: copy the new field in Instantiator::clone");
// H7.4 slice 2: inherited_target_features is checker-only (skipped). R9 s5: async_function /
// async_op / async_poll are set per instance by async_instance (async_body on its poll).
// P2 b4 slice 2: lazy_body / body_portable are skipped (a generic body is never lazy).
// D1106: package_only is checker-only visibility (skipped, like public_symbol).
// UA.1: user_annotations (+32 bytes) copied in create().
// test_serial / test_tags (+32 bytes) are only on non-generic `test` declarations (skipped).
// GE.2: receiver_view_* + exported/inferred_receiver_view copied in create() (+128 bytes).
// LC2: builtin_slot belongs to the declaration. create() rejects bodiless builtins,
// so instances keep the unbound sentinel.
static_assert(sizeof(Function) == 1496,
              "Function changed: copy the new field in Instantiator::create if the borrow "
              "check or lowering reads it on instances");
#endif

static std::optional<bool> eval_meta_const_bool(const Expr& e) {
    if (e.kind == Expr::Boolean && e.constant) {
        return *e.constant != 0;
    }
    if (e.kind == Expr::Unary && e.text == "!" && e.args.size() == 1 && e.args[0]) {
        if (const auto inner = eval_meta_const_bool(*e.args[0])) {
            return !*inner;
        }
        return std::nullopt;
    }
    if (e.kind == Expr::Binary && e.args.size() == 2 && e.args[0] && e.args[1]) {
        if (e.text == "&&") {
            const auto l = eval_meta_const_bool(*e.args[0]);
            if (l && !*l) {
                return false;
            }
            const auto r = eval_meta_const_bool(*e.args[1]);
            if (l && r) {
                return *l && *r;
            }
            return std::nullopt;
        }
        if (e.text == "||") {
            const auto l = eval_meta_const_bool(*e.args[0]);
            if (l && *l) {
                return true;
            }
            const auto r = eval_meta_const_bool(*e.args[1]);
            if (l && r) {
                return *l || *r;
            }
            return std::nullopt;
        }
        const auto is_int_or_bool = [](const Expr& x) {
            return (x.kind == Expr::Integer || x.kind == Expr::Boolean) && x.constant;
        };
        if (is_int_or_bool(*e.args[0]) && is_int_or_bool(*e.args[1])) {
            const Wide& l = *e.args[0]->constant;
            const Wide& r = *e.args[1]->constant;
            if (e.text == "==") {
                return l == r;
            }
            if (e.text == "!=") {
                return l != r;
            }
            if (e.text == "<") {
                return l < r;
            }
            if (e.text == "<=") {
                return l <= r;
            }
            if (e.text == ">") {
                return l > r;
            }
            if (e.text == ">=") {
                return l >= r;
            }
        }
    }
    return std::nullopt;
}
// CRUX_INTERNAL_RECHECK_INSTANCES: "1" = recheck each instance (D466), "fault" = also break the
// first instance's substitution so a test sees the recheck fire; anything else = off.
const std::string& recheck_mode() {
    static const std::string mode = [] {
        auto value = environment_value("CRUX_INTERNAL_RECHECK_INSTANCES").value_or("");
        return value == "1" || value == "fault" ? value : std::string();
    }();
    return mode;
}
size_t type_depth(const Type& t) {
    size_t depth = 1;
    if (t.element) {
        depth = std::max(depth, 1 + type_depth(*t.element));
    }
    if (t.error) {
        depth = std::max(depth, 1 + type_depth(*t.error));
    }
    if (t.params) {
        for (const auto& p : *t.params) {
            depth = std::max(depth, 1 + type_depth(p));
        }
    }
    return depth;
}
template <class F> void walk_expr(const Expr& e, F& visit);
template <class F> void walk_stmt(const Stmt& s, F& visit) {
    // A visitor that also takes statements sees each one (declared types: `let x: T`).
    if constexpr (requires { visit(s); }) {
        visit(s);
    }
    for (const E* e : {&s.expr, &s.condition, &s.place}) {
        if (*e) {
            walk_expr(**e, visit);
        }
    }
    for (const auto& child : s.statements) {
        walk_stmt(*child, visit);
    }
    for (const S* child : {&s.body, &s.otherwise, &s.init, &s.increment}) {
        if (*child) {
            walk_stmt(**child, visit);
        }
    }
}
int max_symbol_in_stmt(const Stmt& s);
int max_symbol_in_expr(const Expr& e) {
    int m = e.kind == Expr::Variant ? -1 : e.symbol;
    for (const auto& a : e.args) {
        if (a) {
            m = std::max(m, max_symbol_in_expr(*a));
        }
    }
    for (const auto& arm : e.arms) {
        for (int sym : arm->symbols) {
            m = std::max(m, sym);
        }
        if (arm->guard) {
            m = std::max(m, max_symbol_in_expr(*arm->guard));
        }
        if (arm->expr) {
            m = std::max(m, max_symbol_in_expr(*arm->expr));
        }
        if (arm->body) {
            m = std::max(m, max_symbol_in_stmt(*arm->body));
        }
    }
    return m;
}
int max_symbol_in_stmt(const Stmt& s) {
    int m = s.symbol;
    for (const E* e : {&s.expr, &s.condition, &s.place}) {
        if (*e) {
            m = std::max(m, max_symbol_in_expr(**e));
        }
    }
    for (const auto& child : s.statements) {
        if (child) {
            m = std::max(m, max_symbol_in_stmt(*child));
        }
    }
    for (const S* child : {&s.body, &s.otherwise, &s.init, &s.increment}) {
        if (*child) {
            m = std::max(m, max_symbol_in_stmt(**child));
        }
    }
    if (s.expr) {
        for (const auto& arm : s.expr->arms) {
            if (arm->body) {
                m = std::max(m, max_symbol_in_stmt(*arm->body));
            }
        }
    }
    return m;
}
int max_symbol_in_fn(const Function& f) {
    int m = -1;
    for (const auto& p : f.parameters) {
        m = std::max(m, p.symbol);
    }
    if (f.body) {
        m = std::max(m, max_symbol_in_stmt(*f.body));
    }
    return m;
}
template <class F> void walk_expr(const Expr& e, F& visit) {
    visit(e);
    for (const auto& a : e.args) {
        walk_expr(*a, visit);
    }
    for (const auto& arm : e.arms) {
        for (const auto& v : arm->values) {
            if (v.low) {
                walk_expr(*v.low, visit);
            }
            if (v.high) {
                walk_expr(*v.high, visit);
            }
        }
        if (arm->guard) {
            walk_expr(*arm->guard, visit);
        }
        if (arm->expr) {
            walk_expr(*arm->expr, visit);
        }
        if (arm->body) {
            walk_stmt(*arm->body, visit);
        }
    }
}

// One pending instance: the call (args concrete), where its span lives, its chain depth.
struct Request {
    std::shared_ptr<const InstanceCall> call;
    Span span;
    size_t span_unit;
    size_t depth;
    // UA2: the concrete call outside every generic body that started this chain (the site a
    // deferred `static_assert` failure is reported at); unset = this request is that call.
    std::optional<std::pair<Span, size_t>> root = std::nullopt;
};

void collect_parameters(const Function& f, const Type& t, std::set<size_t>& out) {
    if (t.form == Type::Parameter) {
        for (size_t i = 0; i < f.generics.size(); ++i) {
            if (f.generics[i].name == t.name) {
                out.insert(i);
            }
        }
    }
    if (t.element) {
        collect_parameters(f, *t.element, out);
    }
    if (t.error) {
        collect_parameters(f, *t.error, out);
    }
    if (t.params) {
        for (const auto& p : *t.params) {
            collect_parameters(f, p, out);
        }
    }
}
// D117 fast path: the generic fns on an expanding cycle (ECMA-335 II.9.2): nodes are (fn, type
// parameter); a call `g<.., A_j, ..>` in f's body links (f, i) -> (g, j) for each parameter i that
// A_j mentions, expanding when A_j is not the bare parameter. A cycle through an expanding edge
// instantiates forever (every call in a body is instantiated), so its fns fail at once (E0002)
// instead of after type_nesting_limit clones.
std::unordered_set<const Function*> expanding_generics(const Program& program) {
    using Node = std::pair<const Function*, size_t>;
    std::map<Node, std::vector<std::pair<Node, bool>>> edges;
    for (const auto& unit : program.units) {
        auto add_edges = [&](const Function& f) {
            if (f.generics.empty() || !f.body) {
                return;
            }
            auto visit = [&](const Expr& e) {
                if (!e.instance_call) {
                    return;
                }
                const auto& call = *e.instance_call;
                for (size_t j = 0; j < call.args.size(); ++j) {
                    std::set<size_t> mentioned;
                    collect_parameters(f, call.args[j], mentioned);
                    for (size_t i : mentioned) {
                        edges[{&f, i}].push_back(
                            {{call.generic, j}, call.args[j].form != Type::Parameter});
                    }
                }
            };
            walk_stmt(*f.body, visit);
        };
        for (const auto& f : unit->module.functions) {
            add_edges(f);
        }
        for (const auto& fp : unit->module.synthesized_methods) {
            add_edges(*fp);
        }
    }
    std::unordered_set<const Function*> expanding;
    for (const auto& [from, out] : edges) {
        for (const auto& [to, grows] : out) {
            if (!grows) {
                continue;
            }
            // Does `to` reach `from`?
            std::set<Node> seen{to};
            std::vector<Node> stack{to};
            bool cycle = false;
            while (!stack.empty() && !cycle) {
                const Node at = stack.back();
                stack.pop_back();
                cycle = at == from;
                if (const auto next = edges.find(at); !cycle && next != edges.end()) {
                    for (const auto& edge : next->second) {
                        if (seen.insert(edge.first).second) {
                            stack.push_back(edge.first);
                        }
                    }
                }
            }
            if (cycle) {
                expanding.insert(from.first);
            }
        }
    }
    return expanding;
}

class Instantiator {
  public:
    Instantiator(const Program& program, Partition& result)
        : program(program), result(result), expanding(expanding_generics(program)) {
        for (size_t u = 0; u < program.units.size(); ++u) {
            for (const auto& f : program.units[u]->module.functions) {
                unit_of.emplace(&f, u);
                unit_of_link.emplace(f.link_name, u);
                if (f.async_poll) {
                    // R9 step 4: an async fn's poll belongs to the fn's unit.
                    has_generic_frames = has_generic_frames || !f.generics.empty();
                    unit_of.emplace(f.async_poll, u);
                    unit_of_link.emplace(f.async_poll->link_name, u);
                }
            }
            for (const auto& fp : program.units[u]->module.synthesized_methods) {
                unit_of.emplace(fp.get(), u);
                unit_of_link.emplace(fp->link_name, u);
            }
        }
    }
    // The instance a concrete call names (created with its nested instances on first use).
    size_t instance(const std::shared_ptr<const InstanceCall>& call, Span span, size_t span_unit) {
        const size_t index = create({call, span, span_unit, 1});
        while (!pending.empty()) {
            auto [parent, request] = std::move(pending.back());
            pending.pop_back();
            const size_t callee = create(request);
            callees[parent].push_back(callee);
        }
        return index;
    }
    std::vector<std::vector<size_t>> callees;   // per instance: the instances it calls
    std::vector<std::set<size_t>> callee_units; // per instance: units of every function it calls
    std::vector<size_t> owners;                 // per instance: the unit declaring the generic
    std::vector<const Function*> templates;     // per instance: the generic template Function*
    std::vector<std::vector<Type>> args_of;     // per instance: its concrete type arguments
    size_t unit_declaring(const Function* f) const {
        return unit_of.at(f);
    }
    std::optional<size_t> maybe_unit_of(const Function* f) const {
        if (const auto it = unit_of.find(f); it != unit_of.end()) {
            return it->second;
        }
        return std::nullopt;
    }
    std::optional<size_t> maybe_unit_of_link(std::string_view link) const {
        if (const auto it = unit_of_link.find(link); it != unit_of_link.end()) {
            return it->second;
        }
        return std::nullopt;
    }
    const Function* expand_concrete(const Function& g, size_t unit) {
        generic = nullptr;
        arguments = nullptr;
        current = 0;
        current_depth = 1;
        current_unit = unit;
        request_span = g.span;
        request_unit = unit;
        struct ConcreteGuard {
            bool& flag;
            bool prev;
            ~ConcreteGuard() {
                flag = prev;
            }
        } concrete_guard{expanding_concrete, expanding_concrete};
        expanding_concrete = true;
        auto f = std::make_unique<Function>();
        f->name = g.name;
        f->link_name = g.link_name;
        f->inline_hint = g.inline_hint;
        f->borrow_from = g.borrow_from;
        f->borrow_source = g.borrow_source;
        f->borrow_from_fields = g.borrow_from_fields;
        f->borrow_from_more = g.borrow_from_more;
        f->borrow_sources_more = g.borrow_sources_more;
        f->borrow_field = g.borrow_field;
        f->borrow_carried = g.borrow_carried;
        f->receiver_view_written = g.receiver_view_written;
        f->receiver_view_span = g.receiver_view_span;
        f->receiver_view_entries = g.receiver_view_entries;
        f->exported_receiver_view = g.exported_receiver_view;
        f->inferred_receiver_view = g.inferred_receiver_view;
        f->span = g.span;
        f->receiver = g.receiver;
        f->unsafe_function = g.unsafe_function;
        f->user_annotations = g.user_annotations;
        f->target_features = g.target_features;
        f->c_abi = g.c_abi;
        f->abi = g.abi;
        f->never_result = g.never_result;
        f->fresh_loan = g.fresh_loan;
        f->carried_view = g.carried_view;
        f->linear_consumer = g.linear_consumer;
        f->scope_body = g.scope_body;
        f->test = g.test;
        f->bench = g.bench;
        f->result = g.result;
        f->parameters = g.parameters;
        f->replaces_parameters = g.replaces_parameters;
        f->replacement_spans = g.replacement_spans;
        f->replacement_calls = g.replacement_calls;
        f->partial_moves = g.partial_moves;
        next_symbol = max_symbol_in_fn(g) + 1;
        active_partial_moves = &f->partial_moves;
        f->body = clone(*g.body);
        active_partial_moves = nullptr;
        const Function* ptr = f.get();
        result.expanded_functions.push_back(std::move(f));
        result.expanded_units.push_back(unit);
        return ptr;
    }

  private:
    const Program& program;
    Partition& result;
    std::unordered_set<const Function*> expanding;
    std::unordered_map<const Function*, size_t> unit_of;
    std::unordered_map<std::string_view, size_t> unit_of_link;
    std::unordered_map<std::string, size_t> by_name;
    std::vector<std::pair<size_t, Request>> pending;
    // The instance being cloned (substitution context).
    const Function* generic = nullptr;
    const std::vector<Type>* arguments = nullptr;
    size_t current = 0, current_depth = 0, current_unit = 0;
    // The call site that asked for the instance being cloned (E0860 span).
    Span request_span{};
    size_t request_unit = 0;
    std::pair<Span, size_t> root_request{};
    bool expanding_concrete = false;
    bool preserve_place = false;
    bool in_unsafe_block = false;
    std::map<int, const Expr*> const_struct_bindings;
    // UA.2 / UA.5 / M3: active `const for` expansion scopes and per-iteration symbol remapping.
    struct MetaScope {
        enum class Kind : uint8_t { StructField, Variant, VariantField, Method, MethodSig };
        Kind kind = Kind::StructField;
        int var_symbol = -1;
        std::string param_name;
        Type target_type;
        const Structure* structure = nullptr;
        const Enumeration* enumeration = nullptr;
        size_t variant_index = 0;
        size_t field_index = 0;
        Type field_type;
        std::string site_module;
        GenericParam bound_param;
        const Function* method = nullptr;
        size_t method_index = 0;
        std::string method_short_name;
        size_t method_unit = 0;
        std::vector<std::pair<std::string, Type>> type_bindings;
        std::vector<GenericParam> bound_params;
    };
    std::vector<MetaScope> meta_scopes;
    std::vector<std::unordered_map<int, int>> symbol_remaps;
    int next_symbol = 0;
    std::vector<std::pair<int, std::vector<size_t>>>* active_partial_moves = nullptr;
    std::vector<std::string> instantiation_stack;

    int remap_symbol(int sym) const {
        if (sym < 0) {
            return sym;
        }
        for (auto it = symbol_remaps.rbegin(); it != symbol_remaps.rend(); ++it) {
            if (const auto found = it->find(sym); found != it->end()) {
                return found->second;
            }
        }
        return sym;
    }
    int declare_remapped_symbol(int sym) {
        if (symbol_remaps.empty() || sym < 0) {
            return sym;
        }
        const int fresh = next_symbol++;
        symbol_remaps.back()[sym] = fresh;
        if (active_partial_moves) {
            const size_t n = active_partial_moves->size();
            for (size_t i = 0; i < n; ++i) {
                if ((*active_partial_moves)[i].first == sym) {
                    active_partial_moves->emplace_back(fresh, (*active_partial_moves)[i].second);
                }
            }
        }
        return fresh;
    }

    Type substitute(const Type& t) const {
        return substitute_in(t, generic, arguments, true);
    }
    // A standalone T[N] or T? has no entry in the nominal layout graph.
    // Retain one site per concrete type until generic frames have their fields.
    struct StructuralStorage {
        Type type;
        size_t unit;
        Span span;
    };
    mutable std::map<std::string, StructuralStorage> structural_storage;
    bool has_generic_frames = false;
    void remember_storage(const Type& type) const {
        if (!has_generic_frames) {
            return;
        }
        const auto* child = &type;
        while (child->form == Type::Array || child->form == Type::Optional) {
            child = child->element.get();
        }
        if (child->traits && !child->traits->parametric) {
            structural_storage.try_emplace(type.name.str(), type, request_unit, request_span);
        }
    }
    void check_storage(const Type& type, size_t unit, Span span) const {
        if (storage_layout(program, type).size > storage_limit) {
            fail(unit, "E0002",
                 "implementation limit: a value may occupy at most 1 MiB (" +
                     std::to_string(storage_limit) + " bytes)",
                 span);
        }
    }
    Type substitute_projection(const GenericParam& owner, const Type& argument, const Type& t,
                               const std::string& path) const {
        const auto step = [&](const GenericParam& bound, const Type& receiver,
                              const std::string& member) {
            if (receiver.form == Type::Parameter) {
                return projection_type(receiver, member, t.borrow_parameter(), t.copyable());
            }
            Type projected = member == path
                                 ? project_associated(program, bound, receiver, t)
                                 : project_associated(program, bound, receiver,
                                                      projection_type(owner.type, member));
            // D1014: check template-dependent definitions at each concrete step.
            if (const auto why = associated_bound_miss(program, bound, receiver, member, projected);
                !why.empty()) {
                fail(request_unit, "E0414", why, request_span);
            }
            return projected;
        };
        return project_members(owner, argument, path, step).value_or(t);
    }
    Type substitute_in(const Type& t, const Function* g, const std::vector<Type>* args,
                       bool use_meta_scopes) const {
        if (t.form == Type::Parameter) {
            // D475: a projection `T.Name` maps through T's argument's impl.
            const auto parts = projection_parts(t);
            if (use_meta_scopes) {
                for (auto it = meta_scopes.rbegin(); it != meta_scopes.rend(); ++it) {
                    if (it->kind == MetaScope::Kind::Variant ||
                        it->kind == MetaScope::Kind::Method) {
                        continue;
                    }
                    if (it->kind == MetaScope::Kind::MethodSig) {
                        for (size_t k = 0; k < it->type_bindings.size(); ++k) {
                            if (parts && it->type_bindings[k].first == parts->first) {
                                return substitute_projection(it->bound_params[k],
                                                             it->type_bindings[k].second, t,
                                                             parts->second);
                            }
                            if (it->type_bindings[k].first == t.name) {
                                return it->type_bindings[k].second;
                            }
                        }
                        continue;
                    }
                    if (parts && it->param_name == parts->first) {
                        return substitute_projection(it->bound_param, it->field_type, t,
                                                     parts->second);
                    }
                    if (it->param_name == t.name) {
                        return it->field_type;
                    }
                }
            }
            if (g && args) {
                for (size_t i = 0; i < g->generics.size() && i < args->size(); ++i) {
                    if (parts && g->generics[i].name == parts->first) {
                        return substitute_projection(g->generics[i], (*args)[i], t, parts->second);
                    }
                    if (g->generics[i].name == t.name) {
                        return (*args)[i];
                    }
                }
            }
            return t;
        }
        if (!type_mentions_any_parameter(t)) {
            return t;
        }
        if (t.traits && t.traits->parametric) {
            // R4c c5 (D473): `Pair<T, u8>` -> the concrete instance (the checker makes it once;
            // partition runs on one thread before lowering reads the type maps).
            Type made =
                substitute_instance_type(const_cast<Program&>(program), t, [&](const Type& arg) {
                    return substitute_in(arg, g, args, use_meta_scopes);
                });
            // H4.2: `Atomic<T>` formed in a generic body, T bound to a non-lock-free type.
            if (const auto why = atomic_instance_lock_free(program, made); !why.empty()) {
                fail(request_unit, "E0860", why, request_span);
            }
            return made;
        }
        if (t.signature_leaf()) { // RF2.d.2 (F-035): `fn(&mut Boxed<T>)` / `Fn(T): R`
            return t.map_signature(
                [&](const Type& p) { return substitute_in(p, g, args, use_meta_scopes); });
        }
        auto element = substitute_in(*t.element, g, args, use_meta_scopes);
        if (t.form == Type::Result) {
            Type made =
                Type::result(std::move(element), substitute_in(*t.error, g, args, use_meta_scopes));
            if (!type_mentions_any_parameter(made)) {
                made = instance_result_shape(const_cast<Program&>(program), request_unit, made);
            }
            return made;
        }
        if (t.form == Type::Array) {
            Type made = substitute_array_length(
                program, std::move(element), t,
                [&](std::string_view param_name) -> const Type* {
                    if (g && args) {
                        for (size_t i = 0; i < g->generics.size() && i < args->size(); ++i) {
                            if (g->generics[i].name == param_name) {
                                return &(*args)[i];
                            }
                        }
                    }
                    return nullptr;
                },
                program.units[request_unit]->source, request_span);
            if (!made.length_expr && made.length != Type::unsized) {
                check_storage(made, request_unit, request_span);
                remember_storage(made);
            }
            return made;
        }
        auto made = Type::compose(t.form, std::move(element));
        if (made.form == Type::Optional) {
            check_storage(made, request_unit, request_span);
            remember_storage(made);
        }
        return made;
    }
    [[noreturn]] void fail(size_t unit, const std::string& code, const std::string& message,
                           Span span) const {
        program.units[unit]->source->fail(code, message, span);
    }
    size_t create(const Request& request) {
        const auto& call = *request.call;
        if (call.generic->builtin) {
            // SA.6 slice 3: the checker binds a builtin by its direct call only; no body to clone.
            fail(request.span_unit, "E9000",
                 "internal compiler error: instance of @runtime::builtin fn '" +
                     call.generic->name + "' requested; please report",
                 request.span);
        }
        const auto link = instance_link_name(call.generic->link_name, call.args);
        if (const auto found = by_name.find(link); found != by_name.end()) {
            return found->second;
        }
        if (const Function* body = call.generic->async_body; body && !body->generics.empty()) {
            // R9 s5: `await` on a generic async fn's operation instance names the template's
            // poll; the async fn's instance makes that poll beside itself.
            auto owner = std::make_shared<InstanceCall>();
            owner->generic = body;
            owner->args = call.args;
            create({owner, request.span, request.span_unit, request.depth});
            return by_name.at(link);
        }
        // D117: bounded by the representation limits only; polymorphic recursion (`f<&T>` from
        // `f<T>`) grows the argument types until the type nesting limit stops it: E0002.
        const size_t limit = depth_limits().type;
        for (const auto& argument : call.args) {
            if (expanding.contains(call.generic) || request.depth > limit ||
                type_depth(argument) > limit) {
                fail(request.span_unit, "E0002",
                     "generic instantiation of '" + call.generic->name +
                         "' nests too deeply (polymorphic recursion?): type nesting exceeds the "
                         "compiler's stack-derived limit of " +
                         std::to_string(limit) + " levels",
                     request.span);
            }
        }
        // c4 slice 2 (D465): arguments with cleanup need no instance-side facts: lowering drops
        // and moves by the substituted types (runtime live / moved flags), and the generic body's
        // borrow check already treated each unbounded parameter as a move-only value.
        const size_t index = result.instances.size();
        by_name.emplace(link, index);
        callees.emplace_back();
        callee_units.emplace_back();
        owners.push_back(unit_of.at(call.generic));
        templates.push_back(call.generic);
        args_of.push_back(call.args);
        generic = call.generic;
        arguments = &call.args;
        current = index;
        request_span = request.span;
        request_unit = request.span_unit;
        root_request = request.root.value_or(std::pair{request.span, request.span_unit});
        current_depth = request.depth;
        current_unit = owners.back();
        const auto& g = *call.generic;
        auto f = std::make_unique<Function>();
        f->name = g.name;
        f->link_name = link;
        f->inline_hint = g.inline_hint;
        f->borrow_from = g.borrow_from;
        f->borrow_source = g.borrow_source;
        f->borrow_from_fields = g.borrow_from_fields;
        f->borrow_from_more = g.borrow_from_more;
        f->borrow_sources_more = g.borrow_sources_more;
        f->borrow_field = g.borrow_field;
        f->borrow_carried = g.borrow_carried;
        f->receiver_view_written = g.receiver_view_written;
        f->receiver_view_span = g.receiver_view_span;
        f->receiver_view_entries = g.receiver_view_entries;
        f->exported_receiver_view = g.exported_receiver_view;
        f->inferred_receiver_view = g.inferred_receiver_view;
        f->span = g.span;
        f->receiver = g.receiver;
        f->unsafe_function = g.unsafe_function;
        f->user_annotations = g.user_annotations;
        f->target_features = g.target_features; // H7.4
        f->c_abi = g.c_abi; // H6.1: generic C fns are refused today; keep the convention
        f->abi = g.abi;
        f->never_result = g.never_result;
        // HX1.4 (L1437 / L1438): the borrow check reads these on the instance too (recheck).
        f->fresh_loan = g.fresh_loan;
        f->carried_view = g.carried_view;
        f->linear_consumer = g.linear_consumer;
        f->scope_body = g.scope_body;
        f->instance = true;
        // Fault injection (D466 test): the first instance keeps its generic result type.
        f->result = recheck_mode() == "fault" && index == 0 ? g.result : substitute(g.result);
        for (const auto& p : g.parameters) {
            auto copy = p;
            copy.type = substitute(p.type);
            f->parameters.push_back(std::move(copy));
        }
        // A <linear T> argument can make its owner a linear root only after
        // substitution. A by-value method in the defining module consumes that
        // root. The borrow checker still tracks obligations inside its fields.
        if (!f->linear_consumer && g.receiver && g.owner_generics && !f->parameters.empty()) {
            const auto& self = f->parameters.front().type;
            if (self.form == Type::Named && self.traits && self.traits->linear_root) {
                const auto owner = program.structures->find(self.name);
                if (owner != program.structures->end() && owner->second->instance_of) {
                    const auto& decl = *owner->second->instance_of;
                    f->linear_consumer =
                        !decl.linear && !decl.ref_struct &&
                        decl.module_name == program.units[current_unit]->module.name;
                }
            }
        }
        if (f->receiver_view_written) {
            resolve_receiver_view(*program.units[current_unit]->source, program, *f);
        }
        f->replaces_parameters = g.replaces_parameters;
        f->replacement_spans = g.replacement_spans;
        f->replacement_calls = g.replacement_calls;
        f->partial_moves = g.partial_moves;
        next_symbol = max_symbol_in_fn(g) + 1;
        active_partial_moves = &f->partial_moves;
        instantiation_stack.push_back(g.name);
        struct StackPop {
            std::vector<std::string>& stack;
            ~StackPop() {
                stack.pop_back();
            }
        } stack_pop{instantiation_stack};
        f->body = clone(*g.body);
        active_partial_moves = nullptr;
        auto async_poll = g.async_function && g.async_op && g.async_poll
                              ? async_instance(*f, *g.async_op, *g.async_poll, call.args)
                              : nullptr;
        result.instances.push_back(std::move(f));
        result.instance_units.push_back(current_unit);
        if (async_poll) {
            // The poll is an instance of its own (lowering emits `<f>$op<A..>.poll` from the
            // instance body); placing either places both.
            const size_t poll_index = result.instances.size();
            by_name.emplace(async_poll->link_name, poll_index);
            callees.push_back({index});
            callees[index].push_back(poll_index);
            callee_units.push_back(callee_units[index]);
            owners.push_back(owners[index]);
            templates.push_back(templates[index]);
            args_of.push_back(call.args);
            result.instances.push_back(std::move(async_poll));
            result.instance_units.push_back(current_unit);
        }
        return index;
    }
    // R9 s5: an instance of a generic `async fn` constructs the instance of its operation
    // template (`run$op<Tag>`), whose frame the async transform lays out from the substituted
    // body, and gets a poll over that frame.
    std::unique_ptr<Function> async_instance(Function& f, const Structure& op_template,
                                             const Function& poll, const std::vector<Type>& args) {
        auto& mutable_program = const_cast<Program&>(program);
        mutable_program.partition_mutated_async = true;
        const Type op_type = operation_instance_type(mutable_program, op_template, args);
        auto& op = const_cast<Structure&>(*program.structures->at(op_type.name));
        auto made = std::make_unique<Function>();
        auto& p = *made;
        p.name = poll.name;
        p.link_name = instance_link_name(poll.link_name, args);
        p.span = poll.span;
        p.public_symbol = poll.public_symbol;
        p.receiver = poll.receiver;
        p.method_type = op.type;
        p.instance = true;
        p.parameters = poll.parameters;
        p.parameters[0].type = Type::compose(Type::MutableReference, op.type);
        p.result = substitute(poll.result);
        p.async_body = &f;
        f.async_function = true;
        f.async_op = &op;
        f.async_poll = &p;
        op.async_fn = &f;
        async_transform_instance(mutable_program, *program.units[current_unit]->source, f);
        frames.push_back(&op);
        return made;
    }

    std::vector<const Structure*> frames; // R9 s5: the operation instances laid out here

  public:
    void finish_frame_layouts() {
        if (frames.empty()) {
            return;
        }
        auto& mutable_program = const_cast<Program&>(program);
        mutable_program.partition_mutated_async = true;
        remeasure_async_frames(mutable_program, frames);
        for (const auto& [name, storage] : structural_storage) {
            check_storage(storage.type, storage.unit, storage.span);
        }
    }

  private:
    void note_callee(const std::string& link) {
        if (expanding_concrete) {
            return;
        }
        if (const auto found = unit_of_link.find(link); found != unit_of_link.end()) {
            callee_units[current].insert(found->second);
        }
    }
    void queue_callee(const std::shared_ptr<const InstanceCall>& call, Span span) {
        if (expanding_concrete) {
            return;
        }
        pending.emplace_back(current,
                             Request{call, span, current_unit, current_depth + 1, root_request});
        callee_units[current].insert(unit_of.at(call->generic));
    }
    // A bound method (`x.area()` on `x: &T`, D455) on the substituted receiver: the concrete
    // type's method of that name (inherent or impl, D118: one name per receiver type).
    // A bound method on a generic struct / enum instance: its template's method (inherent or
    // local impl, D479) with the instance's args; nullptr for any other receiver.
    std::shared_ptr<InstanceCall> template_method(const Expr& e, const Type& receiver) const {
        Type type = receiver;
        while (type.reference() || type.form == Type::Owner) {
            type = *type.element;
        }
        std::string module_name, qualified, key;
        const std::vector<Type>* args = nullptr;
        std::vector<Type> opt_args;
        if (type.form == Type::Optional && type.element) {
            key = "Option";
            opt_args.push_back(*type.element);
            args = &opt_args;
        } else if (type.form == Type::Result && type.element && type.error) {
            key = "Result";
            opt_args.push_back(*type.element);
            opt_args.push_back(*type.error);
            args = &opt_args;
        } else if (const auto s = program.structures->find(type.name);
                   s != program.structures->end() && s->second->instance_of) {
            // R9 s5: a generic async fn's operation instance polls through its template's
            // poll (no declared `fn run$op.poll` to find), instantiated with the instance's args.
            if (const Function* body = s->second->instance_of->async_fn;
                body && body->async_poll && !body->generator && e.text == "poll") {
                auto call = std::make_shared<InstanceCall>();
                call->generic = body->async_poll;
                call->args = s->second->instance_args;
                return call;
            }
            module_name = s->second->instance_of->module_name;
            qualified = s->second->instance_of->name + '.' + e.text;
            key = s->second->instance_of->type.name.str();
            args = &s->second->instance_args;
        } else if (const auto en = program.enumerations->find(type.name);
                   en != program.enumerations->end() && en->second->instance_of) {
            module_name = en->second->instance_of->module_name;
            qualified = en->second->instance_of->name + '.' + e.text;
            key = en->second->instance_of->type.name.str();
            args = &en->second->instance_args;
        } else {
            return nullptr;
        }
        if (e.bound_interface && !key.empty()) {
            auto met = program.conformance_methods.find({e.bound_interface, key, "", e.text});
            if (met == program.conformance_methods.end() && !e.bound_interface->generics.empty()) {
                static const std::vector<Type> none;
                met = program.conformance_methods.find(
                    {e.bound_interface, key,
                     bound_arguments_text(*e.bound_interface,
                                          e.bound_arguments ? *e.bound_arguments : none, type),
                     e.text});
            }
            if (met != program.conformance_methods.end() && met->second.first) {
                const Function* f = met->second.first;
                if (f->owner_generics == f->generics.size() && f->owner_generics == args->size()) {
                    auto call = std::make_shared<InstanceCall>();
                    call->generic = f;
                    call->args = *args;
                    return call;
                }
            }
        }
        if (module_name.empty()) {
            return nullptr;
        }
        for (const auto& unit : program.units) {
            if (unit->module.name != module_name) {
                continue;
            }
            for (const auto& f : unit->module.functions) {
                if (f.name == qualified && f.owner_generics == f.generics.size() &&
                    f.owner_generics == args->size()) {
                    auto call = std::make_shared<InstanceCall>();
                    call->generic = &f;
                    call->args = *args;
                    return call;
                }
            }
            for (const auto& fp : unit->module.synthesized_methods) {
                const auto& f = *fp;
                if (f.name == qualified && f.owner_generics == f.generics.size() &&
                    f.owner_generics == args->size()) {
                    auto call = std::make_shared<InstanceCall>();
                    call->generic = &f;
                    call->args = *args;
                    return call;
                }
            }
        }
        return nullptr;
    }
    // R4-11 (D1011): `T.NAME` in an instance = the constant T's argument's conformance gives
    // (checker check_associated_consts), folded like any constant read.
    void associated_constant(Expr& c) const {
        const auto dot = c.text.find('.');
        Type parameter{c.text.substr(0, dot)};
        parameter.form = Type::Parameter;
        const Type self = substitute(parameter);
        std::string key = self.name.str();
        if (auto s = program.structures->find(self.name);
            s != program.structures->end() && s->second->instance_of) {
            key = s->second->instance_of->type.name.str();
        } else if (auto en = program.enumerations->find(self.name);
                   en != program.enumerations->end() && en->second->instance_of) {
            key = en->second->instance_of->type.name.str();
        }
        const auto table = program.associated_consts.find({c.bound_interface, key});
        const auto name = c.text.substr(dot + 1);
        const auto given = table == program.associated_consts.end() ? nullptr
                           : table->second.contains(name)           ? table->second.at(name)
                                                                    : nullptr;
        if (!given) {
            fail(current_unit, "E0412",
                 "no associated constant '" + name + "' of " +
                     display_diagnostic_type(program, self) + " found for this generic instance",
                 c.span);
        }
        c.link_name = given->link_name;
        c.symbol = -1;
        c.constant = given->expr->constant;
        c.floating_constant = given->expr->floating_constant;
        c.bound_interface = nullptr;
    }
    std::string concrete_method(const Expr& e, const Type& receiver) const {
        Type type = receiver;
        while (type.reference() || type.form == Type::Owner) {
            type = *type.element;
        }
        // IS1 A6 slice 2: the method meeting the bound's requirement for this conformance
        // (bounds never name a generic interface, so the args text is empty); this reaches a
        // qualified member `fn T.I.m`, which no `T.m` link name would. A generic instance's
        // conformance is keyed by its template (D479, checker conformance_key).
        if (e.bound_interface) {
            std::string key = type.name.str();
            if (type.form == Type::Optional) {
                key = "Option";
            } else if (type.form == Type::Result) {
                key = "Result";
            } else if (auto s = program.structures->find(type.name);
                       s != program.structures->end() && s->second->instance_of) {
                key = s->second->instance_of->type.name.str();
            } else if (auto en = program.enumerations->find(type.name);
                       en != program.enumerations->end() && en->second->instance_of) {
                key = en->second->instance_of->type.name.str();
            }
            auto met = program.conformance_methods.find({e.bound_interface, key, "", e.text});
            // c7 slice 5 (D737): a bound with interface args (`T: ops::Mul<f32>`) reaches the
            // conformance with exactly those args (a qualified `fn V.ops::Mul<f32>.mul`).
            if (met == program.conformance_methods.end() && !e.bound_interface->generics.empty()) {
                static const std::vector<Type> none;
                met = program.conformance_methods.find(
                    {e.bound_interface, key,
                     bound_arguments_text(*e.bound_interface,
                                          e.bound_arguments ? *e.bound_arguments : none, type),
                     e.text});
            }
            if (met != program.conformance_methods.end() && met->second.first &&
                result.functions.contains(met->second.first->link_name)) {
                return met->second.first->link_name;
            }
        }
        const auto structure = program.structures->find(type.name);
        if (structure == program.structures->end()) {
            return impl_method(e, type);
        }
        // An impl written in the interface's module (foreign type, c2 slice 2) links under that
        // module; otherwise the method lives in the type's own module (inherent or impl).
        std::string link;
        const auto* methods = structure->second->interface_methods.get();
        if (methods && methods->contains(e.text)) {
            link = methods->at(e.text).first->link_name;
        } else {
            link = "crux_fn_" + structure->second->module_name + '$' + structure->second->name +
                   '.' + e.text;
        }
        if (!result.functions.contains(link)) {
            fail(current_unit, "E0901",
                 "no method '" + e.text + "' of " + display_diagnostic_type(program, type) +
                     " found for a bound call in a generic instance",
                 e.span);
        }
        return link;
    }
    // R4d d1b: a `&T` -> `&I` Cast in an instance. One the checker left open (T mentioned a
    // type parameter: empty link_name, "?" slots) takes the substituted type's vtable: its
    // conformance methods, or a generic instance's template methods instantiated with the
    // instance's args. Every slot instance is requested (placed with this instance).
    void dyn_vtable(Expr& c) {
        if (c.link_name.empty()) {
            const Interface& interface = *c.dyn_interface;
            const Type type = *c.args[0]->type.element;
            auto calls = std::make_shared<std::vector<std::shared_ptr<const InstanceCall>>>();
            bool any = false;
            for (size_t i = 0; i < c.field_names.size(); ++i) {
                calls->emplace_back();
                if (c.field_names[i].empty()) {
                    continue;
                }
                Expr probe;
                probe.span = c.span;
                probe.text = interface.requirements[i].name;
                probe.bound_interface = &interface;
                if (auto call = template_method(probe, type)) {
                    c.field_names[i] = instance_link_name(call->generic->link_name, call->args);
                    calls->back() = std::move(call);
                    any = true;
                } else {
                    c.field_names[i] = concrete_method(probe, type);
                    note_callee(c.field_names[i]);
                }
            }
            c.link_name =
                "crux_vt$" + type.name.str() + '$' + interface.module_name + '.' + interface.name;
            if (any) {
                c.dyn_slot_calls = std::move(calls);
            }
        }
        if (c.dyn_slot_calls) {
            for (const auto& call : *c.dyn_slot_calls) {
                if (call) {
                    queue_callee(call, c.span);
                }
            }
        }
    }
    // c4 slice 2 (D467): an enum's or a primitive's methods all come from impls (D570), written
    // in the type's or the interface's module (coherence) and linked `crux_fn_<module>$<T>.<m>`.
    // The one whose receiver is this type is the method (D118: one name per receiver type).
    std::string impl_method(const Expr& e, const Type& type) const {
        // Only a named leaf (enum / primitive) has impl methods: arrays, references and
        // pointers fail at once instead of scanning every unit.
        if (type.form != Type::Named) {
            fail(current_unit, "E0901",
                 "no method '" + e.text + "' of " + display_diagnostic_type(program, type) +
                     " found for a bound call in a generic instance",
                 e.span);
        }
        const std::string& name = type.name;
        const auto dot = name.rfind('.');
        // The impl's link keeps the target as written: bare in the type's own module, qualified
        // (`col.Color`) in the interface's module.
        std::vector<std::string> suffixes{'$' + name + '.' + e.text};
        if (dot != std::string::npos) {
            suffixes.push_back('$' + name.substr(dot + 1) + '.' + e.text);
        }
        std::string found;
        for (const auto& unit : program.units) {
            for (const auto& suffix : suffixes) {
                const auto link = "crux_fn_" + unit->module.name + suffix;
                const auto f = result.functions.find(link);
                if (f == result.functions.end() || f->second->parameters.empty()) {
                    continue;
                }
                Type receiver = f->second->parameters[0].type;
                while (receiver.reference()) {
                    receiver = *receiver.element;
                }
                if (receiver == type) {
                    found = link;
                    break;
                }
            }
            if (!found.empty()) {
                break;
            }
        }
        if (found.empty()) {
            fail(current_unit, "E0901",
                 "no method '" + e.text + "' of " + display_diagnostic_type(program, type) +
                     " found for a bound call in a generic instance",
                 e.span);
        }
        return found;
    }
    // c7 slice 3 (D735): an operator on a type parameter became a bound std::ops call
    // (`a + b` -> `T.add(a, b)`, `a == b` -> `T.eq(&a, &b)`, `a < b` -> `is_lt(T.compare(&a,
    // &b))`); with a builtin scalar for T it turns back into the built-in operator.
    bool std_ops_call(const Expr& e) const {
        // The checker resolves the method call to a Call node.
        return (e.kind == Expr::Call || e.kind == Expr::MethodCall) &&
               e.link_name.starts_with("crux_bound$") &&
               program.operator_role(e.bound_interface) != LangItem::Count;
    }
    static bool scalar_receiver(const Expr& c) {
        if (c.args.empty()) {
            return false;
        }
        Type type = c.args[0]->type;
        while (type.reference()) {
            type = *type.element;
        }
        return type.form == Type::Named &&
               (type.numeric() || type.name == "bool" || type.character());
    }
    // c7 slice 5 review: a scalar T under a bound with args naming another type (`T: ops::Mul<V>`
    // met by `f32 impl ops::Mul<V>;`) calls that conformance's method, not the built-in operator.
    static bool statement_conformance(const Expr& e, const Expr& c) {
        if (!e.bound_arguments) {
            return false;
        }
        Type self = c.args[0]->type;
        while (self.reference()) {
            self = *self.element;
        }
        return std::ranges::any_of(*e.bound_arguments, [&](const Type& a) { return a != self; });
    }
    // The operand value of a by-reference operator argument (`&a` / a borrowed temporary).
    static E operand_value(E e) {
        if (e->kind == Expr::Borrow) {
            e = std::move(e->args[0]);
            if (e->kind == Expr::Temporary) {
                e = std::move(e->args[0]);
            }
            return e;
        }
        while (e->type.reference()) {
            auto deref = make_expr();
            deref->kind = Expr::Dereference;
            deref->span = e->span;
            deref->type = *e->type.element;
            deref->is_place = true;
            deref->args.push_back(std::move(e));
            e = std::move(deref);
        }
        return e;
    }
    static E builtin_operator(E& call, const std::string& op, bool compare) {
        auto b = make_expr();
        b->span = call->span;
        b->text = op;
        for (auto& a : call->args) {
            b->args.push_back(operand_value(std::move(a)));
        }
        b->kind = b->args.size() == 1 ? Expr::Unary : Expr::Binary;
        b->type = compare ? Type{"bool"} : b->args[0]->type;
        return b;
    }
    // The `compare` call an ordering test (`is_lt` ..) of this clone wraps, if any.
    const Expr* ordering_compare = nullptr;
    const MetaScope* find_meta_scope(int symbol) const {
        for (auto it = meta_scopes.rbegin(); it != meta_scopes.rend(); ++it) {
            if (it->var_symbol == symbol) {
                return &*it;
            }
        }
        return nullptr;
    }
    E rewrite_meta_variant_call(const Expr& e, const std::string& method, const MetaScope& scope) {
        const Variant& var = scope.enumeration->variants[scope.variant_index];
        auto make_bool = [&](bool val) {
            auto b = make_expr();
            b->kind = Expr::Boolean;
            b->span = e.span;
            b->text = val ? "true" : "false";
            b->constant = Wide{val ? 1 : 0};
            b->type = Type{"bool"};
            return b;
        };
        if (method == "Variant.name") {
            auto s = make_expr();
            s->kind = Expr::Integer;
            s->literal = Expr::Literal::Text;
            s->span = e.span;
            s->text = var.name;
            s->type = substitute(e.type);
            return s;
        }
        if (method == "Variant.tag") {
            auto u = make_expr();
            u->kind = Expr::Integer;
            u->literal = Expr::Literal::Number;
            u->span = e.span;
            u->text = std::to_string(scope.variant_index);
            u->constant = Wide{scope.variant_index};
            u->type = Type{"usize"};
            return u;
        }
        if (method == "Variant.has") {
            const Type ann = substitute(e.instance_call->args[1]);
            const bool found =
                std::ranges::any_of(var.user_annotations, [&](const UserAnnotation& ua) {
                    return ua.resolved_struct == ann.name.str();
                });
            return make_bool(found);
        }
        if (method == "Variant.annotation") {
            const Type ann = substitute(e.instance_call->args[1]);
            const Type opt_type = substitute(e.type);
            for (const auto& ua : var.user_annotations) {
                if (ua.resolved_struct == ann.name.str() && ua.evaluated) {
                    auto p = make_expr();
                    p->kind = Expr::Present;
                    p->span = e.span;
                    p->type = opt_type;
                    p->args.push_back(clone_constant_expr(*ua.evaluated, e.span));
                    return p;
                }
            }
            auto n = make_expr();
            n->kind = Expr::Null;
            n->span = e.span;
            n->type = opt_type;
            return n;
        }
        // Variant.is(e: &E): bool
        auto p = make_expr();
        p->kind = Expr::PointerMethod;
        p->span = e.span;
        p->text = "meta_variant_is";
        p->type = Type{"bool"};
        p->symbol = static_cast<int>(scope.variant_index);
        p->cast_type = scope.target_type;
        p->args.push_back(clone(*e.args[1]));
        return p;
    }
    E rewrite_meta_field_call(const Expr& e, const std::string& method, const MetaScope& scope) {
        const Field& fld =
            scope.kind == MetaScope::Kind::VariantField
                ? scope.enumeration->variants[scope.variant_index].fields[scope.field_index]
                : scope.structure->fields[scope.field_index];
        auto make_bool = [&](bool val) {
            auto b = make_expr();
            b->kind = Expr::Boolean;
            b->span = e.span;
            b->text = val ? "true" : "false";
            b->constant = Wide{val ? 1 : 0};
            b->type = Type{"bool"};
            return b;
        };
        auto make_usize = [&](uint64_t val) {
            auto u = make_expr();
            u->kind = Expr::Integer;
            u->literal = Expr::Literal::Number;
            u->span = e.span;
            u->text = std::to_string(val);
            u->constant = Wide{val};
            u->type = Type{"usize"};
            return u;
        };
        auto make_borrow = [&](bool is_mut, const Type& ref_type) {
            auto deref = make_expr();
            deref->kind = Expr::Dereference;
            deref->span = e.span;
            deref->type = scope.target_type;
            deref->is_place = true;
            deref->mutable_place = is_mut;
            deref->args.push_back(clone(*e.args[1]));
            auto mem = make_expr();
            mem->kind = Expr::Member;
            mem->span = e.span;
            mem->text = fld.name;
            mem->type = scope.field_type;
            mem->field_indices = {scope.field_index};
            mem->is_place = true;
            mem->mutable_place = is_mut;
            mem->args.push_back(std::move(deref));
            auto brw = make_expr();
            brw->kind = Expr::Borrow;
            brw->span = e.span;
            brw->text = is_mut ? "&mut" : "&";
            brw->type = ref_type;
            brw->mutable_place = is_mut;
            brw->args.push_back(std::move(mem));
            return brw;
        };
        if (method == "Field.name") {
            auto s = make_expr();
            s->kind = Expr::Integer;
            s->literal = Expr::Literal::Text;
            s->span = e.span;
            s->text = fld.name;
            s->type = substitute(e.type);
            return s;
        }
        if (method == "Field.index") {
            return make_usize(scope.field_index);
        }
        if (method == "Field.offset") {
            return make_usize(meta_field_offset(program, scope.target_type, scope.field_index));
        }
        if (method == "Field.has") {
            const Type ann = substitute(e.instance_call->args[2]);
            const bool found =
                std::ranges::any_of(fld.user_annotations, [&](const UserAnnotation& ua) {
                    return ua.resolved_struct == ann.name.str();
                });
            return make_bool(found);
        }
        if (method == "Field.annotation") {
            const Type ann = substitute(e.instance_call->args[2]);
            const Type opt_type = substitute(e.type);
            for (const auto& ua : fld.user_annotations) {
                if (ua.resolved_struct == ann.name.str() && ua.evaluated) {
                    auto p = make_expr();
                    p->kind = Expr::Present;
                    p->span = e.span;
                    p->type = opt_type;
                    p->args.push_back(clone_constant_expr(*ua.evaluated, e.span));
                    return p;
                }
            }
            auto n = make_expr();
            n->kind = Expr::Null;
            n->span = e.span;
            n->type = opt_type;
            return n;
        }
        if (method == "Field.is") {
            const Type want = substitute(e.instance_call->args[2]);
            return make_bool(scope.field_type == want);
        }
        if (method == "Field.get" || method == "Field.get_mut") {
            const bool is_mut = method == "Field.get_mut";
            return make_borrow(is_mut, substitute(e.type));
        }
        if (method == "Field.get_in" || method == "Field.get_mut_in") {
            auto pm = make_expr();
            pm->kind = Expr::PointerMethod;
            pm->span = e.span;
            pm->text =
                method == "Field.get_mut_in" ? "meta_variant_field_mut" : "meta_variant_field";
            pm->type = substitute(e.type);
            pm->symbol = static_cast<int>(scope.variant_index);
            pm->field_indices = {scope.field_index};
            pm->cast_type = scope.target_type;
            pm->args.push_back(clone(*e.args[1]));
            return pm;
        }
        if (method == "Field.get_if_in" || method == "Field.get_mut_if_in") {
            const Type want = substitute(e.instance_call->args[2]);
            const Type opt_type = substitute(e.type);
            if (scope.field_type == want) {
                auto pm = make_expr();
                pm->kind = Expr::PointerMethod;
                pm->span = e.span;
                pm->text = method == "Field.get_mut_if_in" ? "meta_variant_field_mut"
                                                           : "meta_variant_field";
                pm->type = opt_type;
                pm->symbol = static_cast<int>(scope.variant_index);
                pm->field_indices = {scope.field_index};
                pm->cast_type = scope.target_type;
                pm->args.push_back(clone(*e.args[1]));
                return pm;
            }
            auto n = make_expr();
            n->kind = Expr::Null;
            n->span = e.span;
            n->type = opt_type;
            return n;
        }
        const bool is_mut = method == "Field.get_mut_if";
        const Type want = substitute(e.instance_call->args[2]);
        const Type opt_type = substitute(e.type);
        if (scope.field_type == want) {
            auto p = make_expr();
            p->kind = Expr::Present;
            p->span = e.span;
            p->type = opt_type;
            p->args.push_back(make_borrow(is_mut, *opt_type.element));
            return p;
        }
        auto n = make_expr();
        n->kind = Expr::Null;
        n->span = e.span;
        n->type = opt_type;
        return n;
    }
    void resolve_meta_method_sig(const MetaScope& scope, std::vector<Type>& out_params,
                                 Type& out_ret, std::shared_ptr<const InstanceCall>& out_call) {
        const Function* m = scope.method;
        const std::vector<Type>* owner_args = (scope.structure && scope.structure->instance_of &&
                                               !scope.structure->instance_args.empty())
                                                  ? &scope.structure->instance_args
                                                  : nullptr;
        out_params.clear();
        out_params.reserve(m->parameters.size());
        for (const auto& p : m->parameters) {
            out_params.push_back(owner_args ? substitute_in(p.type, m, owner_args, false) : p.type);
        }
        out_ret = owner_args ? substitute_in(m->result, m, owner_args, false) : m->result;
        if (!m->generics.empty() && owner_args) {
            auto c = std::make_shared<InstanceCall>();
            c->generic = m;
            c->args = *owner_args;
            out_call = std::move(c);
        } else {
            out_call.reset();
        }
    }
    E make_fn_ptr_expr(const MetaScope& scope, const Type& fn_ptr_type,
                       const std::shared_ptr<const InstanceCall>& call, Span span) {
        auto fn_expr = make_expr();
        fn_expr->kind = Expr::Name;
        fn_expr->span = span;
        fn_expr->text = scope.method_short_name;
        fn_expr->type = fn_ptr_type;
        fn_expr->symbol = -1;
        fn_expr->dyn_slot = Expr::fn_pointer_slot;
        if (call) {
            fn_expr->link_name = instance_link_name(call->generic->link_name, call->args);
            fn_expr->instance_call = call;
            queue_callee(call, span);
        } else {
            fn_expr->link_name = scope.method->link_name;
            note_callee(fn_expr->link_name);
        }
        return fn_expr;
    }
    bool method_can_become_fn_ptr(const Function& fn, const Type& ret) const {
        if (fn.unsafe_function || fn.store_into || fn.borrow_source || ret.contains_borrow() ||
            std::ranges::find(fn.replaces_parameters, true) != fn.replaces_parameters.end()) {
            return false;
        }
        return true;
    }
    E rewrite_meta_method_call(const Expr& e, const std::string& method, const MetaScope& scope) {
        const Function* m = scope.method;
        auto make_bool = [&](bool val) {
            auto b = make_expr();
            b->kind = Expr::Boolean;
            b->span = e.span;
            b->text = val ? "true" : "false";
            b->constant = Wide{val ? 1 : 0};
            b->type = Type{"bool"};
            return b;
        };
        auto make_usize = [&](uint64_t val) {
            auto u = make_expr();
            u->kind = Expr::Integer;
            u->literal = Expr::Literal::Number;
            u->span = e.span;
            u->text = std::to_string(val);
            u->constant = Wide{val};
            u->type = Type{"usize"};
            return u;
        };
        if (method == "Method.name") {
            auto s = make_expr();
            s->kind = Expr::Integer;
            s->literal = Expr::Literal::Text;
            s->span = e.span;
            s->text = scope.method_short_name;
            s->type = substitute(e.type);
            return s;
        }
        if (method == "Method.index") {
            return make_usize(scope.method_index);
        }
        if (method == "Method.arity") {
            return make_usize(m->parameters.size());
        }
        if (method == "Method.has_receiver") {
            return make_bool(m->receiver);
        }
        if (method == "Method.has") {
            const Type ann = substitute(e.instance_call->args[1]);
            const bool found =
                std::ranges::any_of(m->user_annotations, [&](const UserAnnotation& ua) {
                    return ua.resolved_struct == ann.name.str();
                });
            return make_bool(found);
        }
        if (method == "Method.annotation") {
            const Type ann = substitute(e.instance_call->args[1]);
            const Type opt_type = substitute(e.type);
            for (const auto& ua : m->user_annotations) {
                if (ua.resolved_struct == ann.name.str() && ua.evaluated) {
                    auto p = make_expr();
                    p->kind = Expr::Present;
                    p->span = e.span;
                    p->type = opt_type;
                    p->args.push_back(clone_constant_expr(*ua.evaluated, e.span));
                    return p;
                }
            }
            auto n = make_expr();
            n->kind = Expr::Null;
            n->span = e.span;
            n->type = opt_type;
            return n;
        }
        // Method.as_fn<F>(): F?
        const Type want_fn = substitute(e.instance_call->args[1]);
        const Type opt_type = substitute(e.type);
        std::vector<Type> params;
        Type ret;
        std::shared_ptr<const InstanceCall> call;
        resolve_meta_method_sig(scope, params, ret, call);
        const Type actual_fn = Type::function_pointer(std::move(params), ret);
        if (want_fn.form == Type::FnPointer && actual_fn == want_fn &&
            method_can_become_fn_ptr(*m, ret)) {
            auto p = make_expr();
            p->kind = Expr::Present;
            p->span = e.span;
            p->type = opt_type;
            p->args.push_back(make_fn_ptr_expr(scope, actual_fn, call, e.span));
            return p;
        }
        auto n = make_expr();
        n->kind = Expr::Null;
        n->span = e.span;
        n->type = opt_type;
        return n;
    }
    // UA2: a block `static_assert` the checker deferred (its condition asks `meta::has_hidden`
    // about a type parameter) holds per instance: the cloned condition folds here, for every
    // instance, however it was reached (a generic conformance, a generic caller forwarding its
    // parameter, an interface call through a bound). A failure is reported at the concrete call
    // that started the chain.
    void check_deferred_assert(const Expr& e) {
        const E condition = clone(*e.args[0]);
        const auto outcome = const_eval::expression(
            *condition, [](const Expr&) -> const Function* { return nullptr; });
        std::string where = "in instance '";
        if (generic) {
            where += generic->name;
            if (arguments && !arguments->empty()) {
                where += '<';
                for (size_t i = 0; i < arguments->size(); ++i) {
                    where += (i ? ", " : "") + display_diagnostic_type(program, (*arguments)[i]);
                }
                where += '>';
            }
        }
        where += '\'';
        const std::string message = e.args[1] ? e.args[1]->text : std::string();
        if (!outcome.error.empty() || !outcome.value) {
            fail(root_request.second, "E0835",
                 where + ": static_assert condition is not a constant: " + message,
                 root_request.first);
        }
        if (*outcome.value == 0) {
            fail(root_request.second, "E0835", where + ": static_assert failed: " + message,
                 root_request.first);
        }
    }
    E clone(const Expr& e) {
        const bool keep_place = preserve_place;
        preserve_place = false;
        if (e.kind == Expr::PointerMethod && e.text == "meta_has_hidden") {
            const Type sub_t = substitute(e.cast_type);
            const bool hidden =
                meta_has_hidden(program, sub_t, program.units[current_unit]->module.name);
            auto b = make_expr();
            b->kind = Expr::Boolean;
            b->span = e.span;
            b->text = hidden ? "true" : "false";
            b->constant = Wide{hidden ? 1 : 0};
            b->type = Type{"bool"};
            return b;
        }
        if (e.kind == Expr::Boolean && e.link_name == deferred_static_assert_mark &&
            e.args.size() == 2 && e.args[0]) {
            check_deferred_assert(e);
            auto b = make_expr();
            b->kind = Expr::Boolean;
            b->span = e.span;
            b->text = "true";
            b->constant = Wide{1};
            b->type = Type{"bool"};
            return b;
        }
        if (e.kind == Expr::PointerMethod &&
            (e.text == "meta_fn_annotation" || e.text == "meta_fn_has_annotation")) {
            const Type ann = substitute(e.cast_type);
            const auto found_st = ann.form == Type::Named ? program.structures->find(ann.name)
                                                          : program.structures->end();
            if (!program.structures || found_st == program.structures->end() ||
                found_st->second->meta_annotation_targets == 0) {
                fail(current_unit, "E0801",
                     "type " + display_diagnostic_type(program, ann) +
                         " is not a `@meta::annotation` struct",
                     e.span);
            }
            const UserAnnotation* hit = nullptr;
            for (const auto& u : program.units) {
                for (const auto& fn_item : u->module.functions) {
                    if (fn_item.link_name == e.link_name) {
                        for (const auto& ua : fn_item.user_annotations) {
                            if (ua.resolved_struct == ann.name.str()) {
                                hit = &ua;
                                break;
                            }
                        }
                        break;
                    }
                }
                if (hit) {
                    break;
                }
            }
            if (e.text == "meta_fn_has_annotation") {
                const bool found_ann = hit != nullptr;
                auto b = make_expr();
                b->kind = Expr::Boolean;
                b->span = e.span;
                b->text = found_ann ? "true" : "false";
                b->constant = Wide{found_ann ? 1 : 0};
                b->type = Type{"bool"};
                return b;
            }
            const Type opt_type = Type::compose(Type::Optional, ann);
            if (hit && hit->evaluated) {
                auto p = make_expr();
                p->kind = Expr::Present;
                p->span = e.span;
                p->type = opt_type;
                p->args.push_back(clone_constant_expr(*hit->evaluated, e.span));
                return p;
            }
            auto n = make_expr();
            n->kind = Expr::Null;
            n->span = e.span;
            n->type = opt_type;
            return n;
        }
        if (e.kind == Expr::PointerMethod &&
            (e.text == "reflect_type_annotation" || e.text == "reflect_field_annotation" ||
             e.text == "reflect_variant_annotation")) {
            const Type target = substitute(e.cast_type);
            const Type opt_type = substitute(e.type);
            const Type& ann = *opt_type.element;
            const auto found_st = ann.form == Type::Named ? program.structures->find(ann.name)
                                                          : program.structures->end();
            if (!program.structures || found_st == program.structures->end() ||
                found_st->second->meta_annotation_targets == 0) {
                fail(current_unit, "E0801",
                     "type " + display_diagnostic_type(program, ann) +
                         " is not a `@meta::annotation` struct",
                     e.span);
            }
            if (e.text == "reflect_field_annotation") {
                std::string why;
                if (!reflect_descriptor(program, target, why)) {
                    fail(current_unit, "E0102", why, e.span);
                }
            } else if (e.text == "reflect_variant_annotation" && !is_meta_enum(program, target)) {
                fail(current_unit, "E0102",
                     "type " + display_diagnostic_type(program, target) +
                         " is not an enum (expected an `enum`)",
                     e.span);
            }
        }
        if (e.kind == Expr::Call && e.instance_call && e.instance_call->generic &&
            e.instance_call->generic->builtin) {
            if (program.builtin_family(*e.instance_call->generic) == BuiltinFamily::Meta) {
                if (e.instance_call->generic->name.starts_with("Field.")) {
                    const MetaScope* scope =
                        e.args.empty() ? nullptr : find_meta_scope(e.args[0]->symbol);
                    if (!scope || scope->kind == MetaScope::Kind::Variant) {
                        fail(current_unit, "E0805",
                             "`meta::Field` method has no enclosing `const for` iteration", e.span);
                    }
                    const MetaScope scope_copy = *scope;
                    return rewrite_meta_field_call(e, e.instance_call->generic->name, scope_copy);
                }
                if (e.instance_call->generic->name.starts_with("Variant.")) {
                    const MetaScope* scope =
                        e.args.empty() ? nullptr : find_meta_scope(e.args[0]->symbol);
                    if (!scope || scope->kind != MetaScope::Kind::Variant) {
                        fail(current_unit, "E0805",
                             "`meta::Variant` method has no enclosing `const for` iteration",
                             e.span);
                    }
                    const MetaScope scope_copy = *scope;
                    return rewrite_meta_variant_call(e, e.instance_call->generic->name, scope_copy);
                }
                if (e.instance_call->generic->name.starts_with("Method.")) {
                    const MetaScope* scope =
                        e.args.empty() ? nullptr : find_meta_scope(e.args[0]->symbol);
                    if (!scope || scope->kind != MetaScope::Kind::Method || !scope->method) {
                        fail(current_unit, "E0805",
                             "`meta::Method` method has no enclosing `const for` iteration",
                             e.span);
                    }
                    const MetaScope scope_copy = *scope;
                    return rewrite_meta_method_call(e, e.instance_call->generic->name, scope_copy);
                }
                if (e.instance_call->generic->name.starts_with("Type.") && !e.args.empty()) {
                    const std::string& method = e.instance_call->generic->name;
                    const Type recv_type = substitute(e.args[0]->type);
                    Type target = recv_type;
                    if (recv_type.form == Type::Named && program.structures) {
                        if (const auto st = program.structures->find(recv_type.name);
                            st != program.structures->end() && !st->second->instance_args.empty()) {
                            target = st->second->instance_args[0];
                        }
                    }
                    if (method == "Type.name") {
                        auto s = make_expr();
                        s->kind = Expr::Integer;
                        s->literal = Expr::Literal::Text;
                        s->span = e.span;
                        if (target.form == Type::Named && program.structures) {
                            if (const auto st = program.structures->find(target.name);
                                st != program.structures->end()) {
                                s->text = st->second->name;
                            } else if (program.enumerations) {
                                if (const auto en = program.enumerations->find(target.name);
                                    en != program.enumerations->end()) {
                                    s->text = en->second->name;
                                }
                            }
                        }
                        if (s->text.empty()) {
                            s->text = display_type(target);
                        }
                        s->type = substitute(e.type);
                        return s;
                    }
                    const Type ann = substitute(e.instance_call->args[1]);
                    const auto found_st = ann.form == Type::Named
                                              ? program.structures->find(ann.name)
                                              : program.structures->end();
                    if (!program.structures || found_st == program.structures->end() ||
                        found_st->second->meta_annotation_targets == 0) {
                        fail(current_unit, "E0801",
                             "type " + display_diagnostic_type(program, ann) +
                                 " is not a `@meta::annotation` struct",
                             e.span);
                    }
                    const std::vector<UserAnnotation>* list = nullptr;
                    if (target.form == Type::Named) {
                        if (const auto st = program.structures->find(target.name);
                            st != program.structures->end()) {
                            list = &st->second->user_annotations;
                        } else if (const auto en = program.enumerations->find(target.name);
                                   en != program.enumerations->end()) {
                            list = &en->second->user_annotations;
                        }
                    }
                    const UserAnnotation* hit = nullptr;
                    if (list) {
                        for (const auto& ua : *list) {
                            if (ua.resolved_struct == ann.name.str()) {
                                hit = &ua;
                                break;
                            }
                        }
                    }
                    if (method == "Type.has") {
                        const bool found_ann = hit != nullptr;
                        auto b = make_expr();
                        b->kind = Expr::Boolean;
                        b->span = e.span;
                        b->text = found_ann ? "true" : "false";
                        b->constant = Wide{found_ann ? 1 : 0};
                        b->type = Type{"bool"};
                        return b;
                    }
                    const Type opt_type = substitute(e.type);
                    if (hit && hit->evaluated) {
                        auto p = make_expr();
                        p->kind = Expr::Present;
                        p->span = e.span;
                        p->type = opt_type;
                        p->args.push_back(clone_constant_expr(*hit->evaluated, e.span));
                        return p;
                    }
                    auto n = make_expr();
                    n->kind = Expr::Null;
                    n->span = e.span;
                    n->type = opt_type;
                    return n;
                }
            }
        }
        if (e.kind == Expr::Member && !keep_place && e.args.size() == 1 &&
            e.args[0]->kind == Expr::Name) {
            const int bound_sym = remap_symbol(e.args[0]->symbol);
            if (const auto found = const_struct_bindings.find(bound_sym);
                found != const_struct_bindings.end()) {
                const Expr* init = found->second;
                std::optional<size_t> idx;
                if (!e.field_indices.empty() && e.field_indices[0] < init->args.size()) {
                    idx = e.field_indices[0];
                } else {
                    for (size_t i = 0; i < init->field_names.size() && i < init->args.size(); ++i) {
                        if (init->field_names[i] == e.text) {
                            idx = i;
                            break;
                        }
                    }
                }
                if (idx) {
                    return clone_constant_expr(*init->args[*idx], e.span);
                }
            }
        }
        static const std::map<std::string, std::string, std::less<>> ordering_tests = {
            {"is_lt", "<"}, {"is_le", "<="}, {"is_gt", ">"}, {"is_ge", ">="}};
        const auto test = (e.kind == Expr::Call || e.kind == Expr::MethodCall) &&
                                  e.args.size() == 1 && std_ops_call(*e.args[0]) &&
                                  e.args[0]->text == "compare"
                              ? ordering_tests.find(e.text)
                              : ordering_tests.end();
        if (test != ordering_tests.end()) {
            ordering_compare = e.args[0].get();
            auto inner = clone(*e.args[0]);
            ordering_compare = nullptr;
            if (inner->link_name.starts_with("crux_bound$")) { // a scalar T: kept for here
                return builtin_operator(inner, test->second, true);
            }
            // A user type: the ordering test call on its compare result, as written.
            auto c = clone_node(e);
            c->args.push_back(std::move(inner));
            return finish_clone(e, std::move(c));
        }
        const bool wrapped_compare = &e == ordering_compare;
        auto c = clone_node(e);
        for (size_t i = 0; i < e.args.size(); ++i) {
            if (i == 0 && (e.kind == Expr::Borrow ||
                           (keep_place && (e.kind == Expr::Member || e.kind == Expr::Index)))) {
                preserve_place = true;
            }
            c->args.push_back(clone(*e.args[i]));
            preserve_place = false;
        }
        if (std_ops_call(e) && !statement_conformance(e, *c)) {
            const bool is_eq =
                program.is_lang_item(LangItem::Eq, e.bound_interface) && e.text == "eq";
            const bool backed_eq = [&] {
                if (!is_eq || c->args.empty() || !program.enumerations) {
                    return false;
                }
                Type t = c->args[0]->type;
                while (t.reference()) {
                    t = *t.element;
                }
                if (t.form != Type::Named) {
                    return false;
                }
                const auto en = program.enumerations->find(t.name);
                return en != program.enumerations->end() && en->second->has_backing_int();
            }();
            if (scalar_receiver(*c) || backed_eq) {
                static const std::map<std::string, std::string, std::less<>> operators = {
                    {"add", "+"},    {"sub", "-"},   {"mul", "*"},    {"div", "/"},  {"rem", "%"},
                    {"bitand", "&"}, {"bitor", "|"}, {"bitxor", "^"}, {"shl", "<<"}, {"shr", ">>"},
                    {"eq", "=="},    {"neg", "-"},   {"bitnot", "~"}};
                if (const auto op = operators.find(e.text); op != operators.end()) {
                    return builtin_operator(c, op->second, e.text == "eq");
                }
                if (scalar_receiver(*c)) {
                    if (e.text == "compare" && wrapped_compare) {
                        c->link_name = e.link_name; // the enclosing ordering test lowers it
                        return c;
                    }
                    if (e.text == "compare") {
                        Type self = c->args[0]->type;
                        while (self.reference()) {
                            self = *self.element;
                        }
                        const std::string target_name = self.name.str() + ".compare";
                        for (const auto& u : program.units) {
                            if (std::ranges::none_of(u->module.interfaces, [&](const Interface& i) {
                                    return &i == e.bound_interface;
                                })) {
                                continue;
                            }
                            for (const auto& fn : u->module.functions) {
                                if (fn.name == target_name) {
                                    c->kind = Expr::Call;
                                    c->link_name = fn.link_name;
                                    c->bound_interface = nullptr;
                                    c->bound_arguments.reset();
                                    return finish_clone(e, std::move(c));
                                }
                            }
                        }
                    }
                    fail(current_unit, "E0901",
                         "'" + e.text + "' on builtin " +
                             display_diagnostic_type(program, c->args[0]->type) +
                             " in a generic instance is not implemented; use the operator",
                         e.span);
                }
            }
        }
        return finish_clone(e, std::move(c));
    }
    // R4d d3 slice 2 (D747): `f(a)` on a Fn-bounded `f: F` (args[0] = `&f` / `&mut f`) with F
    // substituted: a closure type -> a direct call of its fn with the env reference (static
    // dispatch, inlinable); a `fn(A): R` -> a call through the pointer value.
    void closure_call(Expr& c, Span span) {
        // d4 slice 2 (D752): an FnOnce-bounded call passes `move f` (args[0] typed F itself).
        const bool by_value = c.args[0]->kind == Expr::Move;
        const Type target = by_value ? c.args[0]->type : *c.args[0]->type.element;
        // d3 slice 5 (D750): F = `&Fn(A): R` / `&mut FnMut(A): R` -> a vtable slot 0 call on
        // the fat reference (as the checker shapes a direct `&Fn` call).
        const bool fn_reference = target.interface_reference() && target.element->fn_interface();
        if (target.fn_pointer() || fn_reference) {
            // By value (`&f` / `move f` here) -> `f`; d3 slice 3 `f: &F` -> `*f`.
            if (c.args[0]->kind == Expr::Borrow || by_value) {
                auto callee = std::move(c.args[0]->args[0]);
                c.args[0] = std::move(callee);
            } else {
                auto deref = make_expr();
                deref->kind = Expr::Dereference;
                deref->span = c.args[0]->span;
                deref->type = target;
                deref->is_place = true;
                deref->args.push_back(std::move(c.args[0]));
                c.args[0] = std::move(deref);
            }
            c.link_name.clear();
            c.dyn_slot = fn_reference ? 0 : Expr::fn_pointer_slot;
            c.dyn_interface = nullptr;
            return;
        }
        const auto found = program.structures->find(target.name.str());
        if (target.form != Type::Named || found == program.structures->end() ||
            !found->second->closure) {
            fail(current_unit, "E0102",
                 "internal: a closure-bound call in a generic instance got " +
                     display_diagnostic_type(program, target),
                 span);
        }
        const Function& closure = *found->second->closure;
        // `move f` on an Fn / FnMut closure type: its fn takes the env by reference, so the call
        // borrows `f` (dropped at its scope end as usual); an FnOnce env stays by value.
        if (by_value && !found->second->closure_once) {
            c.args[0]->kind = Expr::Borrow;
            c.args[0]->text = found->second->closure_mutable ? "&mut" : "&";
            c.args[0]->type = found->second->closure_mutable
                                  ? Type::compose(Type::MutableReference, target)
                                  : Type::compose(Type::SharedReference, target);
            // The FnOnce bound gave up `f` (owned here, its last use), so an FnMut env's
            // `&mut f` is fine on an immutable binding (`f: F`): the D115 recheck borrows it.
            if (found->second->closure_mutable) {
                for (Expr* place = c.args[0]->args[0].get(); place;
                     place = place->kind == Expr::Member ? place->args[0].get() : nullptr) {
                    place->mutable_place = true;
                }
            }
        }
        c.text = closure.name;
        c.link_name = closure_link(*found->second, span, &c);
        c.dyn_slot = -1;
    }
    // d3 slice 7 (D755): the closure fn of a (substituted) env: a closure of a generic fn is
    // generic over its parameters, so its env instance's args name the fn instance (queued).
    std::string closure_link(const Structure& env, Span span, Expr* call_site = nullptr) {
        const Function& closure = *env.closure;
        if (closure.generics.empty() || !env.instance_of) {
            note_callee(closure.link_name);
            return closure.link_name;
        }
        auto call = std::make_shared<InstanceCall>();
        call->generic = &closure;
        call->args = env.instance_args;
        auto link = instance_link_name(closure.link_name, call->args);
        if (call_site) {
            call_site->instance_call = call;
        }
        if (!expanding_concrete) {
            pending.emplace_back(
                current, Request{call, span, current_unit, current_depth + 1, root_request});
            callee_units[current].insert(unit_of.at(&closure));
        }
        return link;
    }
    // d3 slice 6 (D754): a bounded `&F` -> `&Fn(A): R` Cast the checker left open, with F
    // substituted: a closure env -> its one-slot vtable (as the checker builds it); a `fn(A): R`
    // -> the lowering thunk vtable; F = the same `&Fn` / `&mut FnMut` -> `*f` itself.
    E fn_vtable(E c) {
        const Type concrete = *c->args[0]->type.element;
        const Type& sig = *c->type.element;
        if (concrete.owned_closure()) {
            // A borrow of an erased owner loads the existing vtable at runtime.
            return c;
        }
        if (concrete.fn_pointer()) {
            c->link_name = std::string(fn_pointer_vtable);
            return c;
        }
        if (concrete.interface_reference()) {
            if (concrete != c->type) {
                fail(current_unit, "E0901",
                     "a `" + display_diagnostic_type(program, concrete) +
                         "` through a bounded `&F` as `" +
                         display_diagnostic_type(program, c->type) +
                         "` is not implemented yet; pass it as `f: F`",
                     c->span);
            }
            auto deref = make_expr();
            deref->kind = Expr::Dereference;
            deref->span = c->span;
            deref->type = concrete;
            deref->is_place = true;
            deref->args.push_back(std::move(c->args[0]));
            return deref;
        }
        const auto found = program.structures->find(concrete.name.str());
        if (concrete.form != Type::Named || found == program.structures->end() ||
            !found->second->closure) {
            fail(current_unit, "E0102",
                 "internal: a bounded `&F` as `&Fn` in a generic instance got " +
                     display_diagnostic_type(program, concrete),
                 c->span);
        }
        c->link_name = "crux_vt$" + concrete.name.str() + '$' +
                       sig.name.str().substr(0, sig.name.str().find('('));
        c->field_names = {closure_link(*found->second, c->span)};
        return c;
    }
    static E clone_node(const Expr& e) {
        auto c = make_expr();
        c->kind = e.kind;
        c->span = e.span;
        c->text = e.text;
        return c;
    }
    // The rest of a clone once its args are cloned into `c`.
    E finish_clone(const Expr& e, E c) {
        for (const auto& arm : e.arms) {
            c->arms.push_back(clone(*arm));
        }
        c->count = e.count;
        c->type = substitute(e.type);
        c->cast_type = substitute(e.cast_type);
        if (e.kind == Expr::ArrayRepeat && e.count && !c->type.length_expr &&
            c->type.form == Type::Array && c->type.length != Type::unsized) {
            AstArenaPauseGuard pause;
            auto count_expr = make_expr();
            count_expr->kind = Expr::Integer;
            count_expr->span = e.count->span;
            count_expr->text = std::to_string(c->type.length);
            count_expr->type = Type{"usize"};
            count_expr->constant = Wide(c->type.length);
            c->count = to_shared_expr(std::move(count_expr));
        }
        // D1092: an ordinary generic T can conceal a frame or a holder that
        // needs its drop glue. Recheck both no-drop sinks after substitution.
        if (e.kind == Expr::PointerMethod && e.text == "forget" && c->args.size() == 1 &&
            c->args[0]->type.contains_released_linear()) {
            fail(current_unit, "E0102",
                 "memory::forget cannot end a value whose cleanup may release a Linear "
                 "value; let it drop",
                 e.span);
        }
        // The checker saw `T*`, not `void*`: an instance with T = void must not reach the GEP.
        if (e.kind == Expr::PointerMethod && pointer_arithmetic_method(e.text) &&
            c->args[0]->type.pointer() && *c->args[0]->type.element == Type{"void"}) {
            fail(current_unit, "E0102",
                 "pointer arithmetic needs a sized pointee; this generic instance makes '" +
                     e.text + "' act on `" +
                     (c->args[0]->type.form == Type::ConstPointer ? "const void*" : "void*") +
                     "`; cast to a sized type with cast<u8>() first",
                 e.span);
        }
        // D665: the checker saw `T`, not a borrow; T = &U (or a view) would copy a loan out of
        // raw memory with no lifetime.
        if (e.kind == Expr::PointerMethod && pointer_read_method(e.text) &&
            c->args[0]->type.pointer() && stores_borrow(*c->args[0]->type.element)) {
            fail(current_unit, "E0102",
                 "'" + e.text + "' copies `" +
                     display_diagnostic_type(program, *c->args[0]->type.element) +
                     "` out of raw memory with no lifetime; this generic instance reads a "
                     "pointee holding a borrow",
                 e.span);
        }
        // RF1.d (D1027): a generic-side transmute / bitcast, sized now that T is concrete.
        if (e.kind == Expr::PointerMethod && (e.text == "transmute" || e.text == "bitcast") &&
            c->args.size() == 1 &&
            (type_mentions_any_parameter(e.args[0]->type) || type_mentions_any_parameter(e.type))) {
            if (const auto why =
                    byte_cast_instance_error(program, e.text, c->args[0]->type, c->type);
                !why.empty()) {
                fail(current_unit,
                     e.text == "bitcast" && why.find("Plain") != std::string::npos ? "E0832"
                                                                                   : "E0831",
                     why, e.span);
            }
        }
        // D667: `*p` (or `(*p)[i]`, `(*p).f`) read as a value with T = a borrow copies a loan
        // out of raw memory, like `p.read()` above.
        if (e.raw_value_read && stores_borrow(c->type)) {
            fail(current_unit, "E0102",
                 "`*p` copies `" + display_diagnostic_type(program, c->type) +
                     "` out of raw memory with no lifetime; this generic instance reads a "
                     "pointee holding a borrow by value",
                 e.span);
        }
        c->raw_value_read = e.raw_value_read;
        c->range_index = e.range_index;
        c->constant = e.constant;
        c->floating_constant = e.floating_constant;
        c->symbol = e.kind == Expr::Temporary ? declare_remapped_symbol(e.symbol)
                    : e.kind == Expr::Name    ? remap_symbol(e.symbol)
                                              : e.symbol;
        c->parenthesized = e.parenthesized;
        c->literal = e.literal;
        c->tree_depth = e.tree_depth;
        c->module_segments = e.module_segments;
        c->type_args = e.type_args;
        c->type_args_on_type = e.type_args_on_type;
        c->link_name = e.link_name;
        c->bound_interface = e.bound_interface;
        c->dyn_interface = e.dyn_interface;
        c->dyn_slot = e.dyn_slot;
        c->bound_arguments = e.bound_arguments;
        c->borrow_source = e.borrow_source;
        c->borrow_field = e.borrow_field;
        c->borrow_carried = e.borrow_carried;
        c->borrow_sources_more = e.borrow_sources_more;
        c->is_place = e.is_place;
        c->mutable_place = e.mutable_place;
        c->terminates = e.terminates;
        c->statement_match = e.statement_match;
        c->operands_first = e.operands_first;
        c->interpolation = e.interpolation;
        c->result_constructor = e.result_constructor;
        c->wrap = e.wrap;
        c->layout_query = e.layout_query;
        c->field_names = e.field_names;
        c->field_indices = e.field_indices;
        c->dyn_slot_calls = e.dyn_slot_calls;
        if (e.kind == Expr::Cast && e.dyn_interface) {
            dyn_vtable(*c);
        }
        if (e.kind == Expr::Name && e.bound_interface) {
            associated_constant(*c);
        }
        if (e.kind == Expr::Name && e.symbol == -1 && e.dyn_slot != Expr::fn_pointer_slot &&
            !e.bound_interface && e.link_name.empty() && generic && arguments) {
            for (size_t i = 0; i < generic->generics.size() && i < arguments->size(); ++i) {
                const auto& gp = generic->generics[i];
                if (gp.const_type && gp.name == e.text && const_argument((*arguments)[i])) {
                    const Wide value = const_argument_value((*arguments)[i]);
                    c->constant = value;
                    c->literal = Expr::Literal::Number;
                    if (value >= 0) {
                        c->kind = Expr::Integer;
                        c->text = const_argument_text(value);
                    } else {
                        c->kind = Expr::Unary;
                        c->text = "-";
                        auto pos = make_expr();
                        pos->kind = Expr::Integer;
                        pos->span = e.span;
                        pos->text = const_argument_text(-value);
                        pos->type = c->type;
                        pos->literal = Expr::Literal::Number;
                        c->args.clear();
                        c->args.push_back(std::move(pos));
                    }
                    break;
                }
            }
        }
        // d4 slice 4 (D756): `own Fn(..)` of a generic fn's closure fills its vtable here too.
        if (e.kind == Expr::Cast && e.link_name.empty() &&
            (c->type.interface_reference() || c->type.owned_closure()) &&
            c->type.element->fn_interface()) {
            return fn_vtable(std::move(c));
        }
        if (e.link_name == closure_bound_call) {
            closure_call(*c, e.span);
            return c;
        }
        // SO.2 slice 2 (D-B8): a `&T` / `&mut T` argument meets a bound whose requirements read
        // only through `self: &Self` (checker reads_through_shared_self); its bound calls get
        // `&P` = `& &T`, so the receiver is read once to reach the `&T` the method takes.
        if (e.link_name.starts_with("crux_bound$") && !c->args.empty() &&
            c->args[0]->type.reference() && c->args[0]->type.element &&
            c->args[0]->type.element->reference() && c->args[0]->type.element->element &&
            c->args[0]->type.element->element->form == Type::Named) {
            auto dereference = make_expr();
            dereference->kind = Expr::Dereference;
            dereference->span = c->args[0]->span;
            dereference->type = *c->args[0]->type.element;
            dereference->is_place = true;
            dereference->args.push_back(std::move(c->args[0]));
            c->args[0] = std::move(dereference);
        }
        if (e.instance_call) {
            auto call = std::make_shared<InstanceCall>();
            call->generic = e.instance_call->generic;
            for (const auto& argument : e.instance_call->args) {
                call->args.push_back(substitute(argument));
            }
            if (!in_unsafe_block && e.kind == Expr::Call && c->args.size() > 1 &&
                !call->generic->parameters.empty() && call->generic->parameters[0].name == "self") {
                const Type* base = &c->args[0]->type;
                while (base->reference() || base->form == Type::Owner) {
                    base = base->element.get();
                }
                if (base->traits && base->traits->never_drops &&
                    std::any_of(c->args.begin() + 1, c->args.end(), [](const E& arg) {
                        return arg->type.contains_released_linear();
                    })) {
                    fail(current_unit, "E0830",
                         "storing a value whose cleanup may release a Linear value in Uninit "
                         "requires an `unsafe { }` block",
                         e.span);
                }
            }
            // L-7 slice 2: a table loader called from a generic body checks its table type
            // here, once the instance makes it concrete (the checker skipped a parameter).
            if (call->generic->foreign_table && !call->args.empty() &&
                !type_mentions_any_parameter(call->args[0])) {
                std::string why;
                if (!symbol_table_shape(program, call->args[0], why)) {
                    fail(current_unit, "E0872", why + " ('" + call->generic->name + "')", e.span);
                }
            }
            c->link_name = instance_link_name(call->generic->link_name, call->args);
            c->instance_call = call;
            queue_callee(call, e.span);
        } else if (e.link_name.starts_with("crux_bound$") && e.kind == Expr::Call &&
                   e.cast_type->form == Type::Parameter) {
            // R4-1 (D946): `T.name(..)` names its Self type (cast_type) instead of a receiver:
            // the instance's T picks the concrete fn, a direct call (no table).
            Expr probe;
            probe.span = e.span;
            probe.text = e.text.substr(e.text.rfind('.') + 1);
            probe.bound_interface = e.bound_interface;
            probe.bound_arguments = e.bound_arguments;
            if (auto call = template_method(probe, c->cast_type)) {
                c->link_name = instance_link_name(call->generic->link_name, call->args);
                c->instance_call = call;
                queue_callee(call, e.span);
            } else {
                c->link_name = concrete_method(probe, c->cast_type);
                note_callee(c->link_name);
            }
        } else if (auto call = e.link_name.starts_with("crux_bound$") && !c->args.empty()
                                   ? template_method(e, c->args[0]->type)
                                   : nullptr) {
            // D479: a bound call on a generic struct / enum instance -> its template's method
            // (generic over the template params), instantiated with the instance's args.
            c->link_name = instance_link_name(call->generic->link_name, call->args);
            c->instance_call = call;
            queue_callee(call, e.span);
        } else if (e.link_name.starts_with("crux_bound$") && !c->args.empty()) {
            c->link_name = concrete_method(e, c->args[0]->type);
            note_callee(c->link_name);
        } else if (e.kind == Expr::Call || e.kind == Expr::MethodCall) {
            note_callee(e.link_name);
        }
        return c;
    }
    static std::shared_ptr<MatchPattern>
    clone_pattern(const std::shared_ptr<MatchPattern>& pat,
                  const std::function<Type(const Type&)>& sub,
                  const std::function<E(const Expr&)>& clone_expr) {
        if (!pat) {
            return nullptr;
        }
        auto copy = std::make_shared<MatchPattern>();
        copy->kind = pat->kind;
        copy->span = pat->span;
        copy->name = pat->name;
        if (pat->struct_type) {
            copy->struct_type = sub(*pat->struct_type);
        }
        copy->bool_val = pat->bool_val;
        copy->arity = pat->arity;
        copy->rest = pat->rest;
        for (const auto& entry : pat->entries) {
            copy->entries.push_back(
                {entry.key, entry.span, clone_pattern(entry.sub, sub, clone_expr)});
        }
        for (const auto& v : pat->values) {
            copy->values.push_back({v.low ? clone_expr(*v.low) : nullptr,
                                    v.high ? clone_expr(*v.high) : nullptr, v.span, v.exclusive});
        }
        return copy;
    }
    AstPtr<MatchArm> clone(const MatchArm& arm) {
        auto c = make_match_arm();
        c->span = arm.span;
        c->variant = arm.variant;
        c->fields = arm.fields;
        c->bindings = arm.bindings;
        c->field_indices = arm.field_indices;
        c->field_paths = arm.field_paths;
        for (int sym : arm.symbols) {
            c->symbols.push_back(declare_remapped_symbol(sym));
        }
        for (const auto& t : arm.types) {
            c->types.push_back(substitute(t));
        }
        c->variant_index = arm.variant_index;
        c->target_conditions = arm.target_conditions;
        c->wildcard = arm.wildcard;
        c->terminates = arm.terminates;
        c->positional = arm.positional;
        c->is_struct_pattern = arm.is_struct_pattern;
        const auto sub_fn = [this](const Type& t) { return substitute(t); };
        const auto clone_fn = [this](const Expr& ex) { return clone(ex); };
        c->pattern = clone_pattern(arm.pattern, sub_fn, clone_fn);
        for (const auto& pp : arm.payload_patterns) {
            c->payload_patterns.push_back(clone_pattern(pp, sub_fn, clone_fn));
        }
        for (const auto& ft : arm.field_tests) {
            MatchArm::FieldTest copy_ft;
            copy_ft.path = ft.path;
            copy_ft.ranges = ft.ranges;
            copy_ft.type = substitute(ft.type);
            copy_ft.is_bool = ft.is_bool;
            copy_ft.bool_val = ft.bool_val;
            copy_ft.span = ft.span;
            copy_ft.is_tag = ft.is_tag;
            copy_ft.tag = ft.tag;
            c->field_tests.push_back(std::move(copy_ft));
        }
        for (const auto& dp : arm.drop_paths) {
            c->drop_paths.emplace_back(dp.first, substitute(dp.second));
        }
        for (const auto& v : arm.values) {
            c->values.push_back({v.low ? clone(*v.low) : nullptr, v.high ? clone(*v.high) : nullptr,
                                 v.span, v.exclusive});
        }
        if (arm.guard) {
            c->guard = clone(*arm.guard);
        }
        if (arm.expr) {
            c->expr = clone(*arm.expr);
        }
        if (arm.body) {
            c->body = clone(*arm.body);
        }
        return c;
    }
    S clone(const Stmt& s) {
        if (s.kind == Stmt::ConstFor && s.const_for && s.body) {
            const std::string& site_module = program.units[current_unit]->module.name;
            auto out = make_stmt();
            out->kind = Stmt::ConstFor;
            out->span = s.span;
            out->name = s.name;
            out->label = s.label;
            out->type = Type{"void"};
            out->symbol = s.symbol;
            if (s.const_for->kind == Stmt::ConstForInfo::Kind::Variants) {
                const Type target = substitute(s.const_for->target_type);
                if (!is_meta_enum(program, target)) {
                    fail(request_unit, "E0102",
                         "type " + display_diagnostic_type(program, target) +
                             " does not implement meta::Enum (expected an `enum`)",
                         s.span);
                }
                const auto found = program.enumerations->find(target.name);
                if (found == program.enumerations->end()) {
                    fail(request_unit, "E0102",
                         "type " + display_diagnostic_type(program, target) +
                             " is not a concrete enum",
                         s.span);
                }
                const Enumeration* en = found->second;
                for (size_t i = 0; i < en->variants.size(); ++i) {
                    if (en->variants[i].inactive) {
                        continue;
                    }
                    MetaScope scope;
                    scope.kind = MetaScope::Kind::Variant;
                    scope.var_symbol = s.symbol;
                    scope.target_type = target;
                    scope.enumeration = en;
                    scope.variant_index = i;
                    scope.site_module = site_module;
                    meta_scopes.push_back(std::move(scope));
                    symbol_remaps.emplace_back();
                    out->statements.push_back(clone(*s.body));
                    symbol_remaps.pop_back();
                    meta_scopes.pop_back();
                }
                return out;
            }
            if (s.const_for->kind == Stmt::ConstForInfo::Kind::VariantFields) {
                const MetaScope* parent = find_meta_scope(s.const_for->parent_variant_symbol);
                if (!parent || parent->kind != MetaScope::Kind::Variant || !parent->enumeration) {
                    fail(request_unit, "E0805",
                         "`v.fields()` has no enclosing `meta::variants<E>()` iteration", s.span);
                }
                const Enumeration* parent_enum = parent->enumeration;
                const size_t parent_variant_index = parent->variant_index;
                const Type parent_target = parent->target_type;
                const Variant& var = parent_enum->variants[parent_variant_index];
                for (size_t i = 0; i < var.fields.size(); ++i) {
                    const Field& field = var.fields[i];
                    if (!s.const_for->bounds.empty()) {
                        if (const auto why =
                                const_for_bound_miss(program, s.const_for->bounds[0], field.type);
                            !why.empty()) {
                            std::string chain;
                            for (const auto& step : instantiation_stack) {
                                chain +=
                                    (chain.empty() ? " (instantiation chain: " : " -> ") + step;
                            }
                            if (!chain.empty()) {
                                chain += ')';
                            }
                            std::string message = "variant '" + var.name;
                            message.append("' field '").append(field.name).append("' of ");
                            message.append(display_diagnostic_type(program, parent_target));
                            message.append(" does not satisfy `const for` bound '");
                            message.append(s.const_for->bounds[0].name).append("': ");
                            message.append(why).append(chain);
                            fail(request_unit, "E0806", message, request_span);
                        }
                    }
                    MetaScope scope;
                    scope.kind = MetaScope::Kind::VariantField;
                    scope.var_symbol = s.symbol;
                    scope.param_name = s.const_for->param_name;
                    scope.target_type = parent_target;
                    scope.enumeration = parent_enum;
                    scope.variant_index = parent_variant_index;
                    scope.field_index = i;
                    scope.field_type = field.type;
                    scope.site_module = site_module;
                    if (!s.const_for->bounds.empty()) {
                        scope.bound_param = s.const_for->bounds[0];
                    }
                    meta_scopes.push_back(std::move(scope));
                    symbol_remaps.emplace_back();
                    out->statements.push_back(clone(*s.body));
                    symbol_remaps.pop_back();
                    meta_scopes.pop_back();
                }
                return out;
            }
            if (s.const_for->kind == Stmt::ConstForInfo::Kind::MethodSig) {
                out->symbol = -1;
                const MetaScope* parent = find_meta_scope(s.const_for->parent_variant_symbol);
                if (!parent || parent->kind != MetaScope::Kind::Method || !parent->method) {
                    fail(request_unit, "E0805",
                         "`m.match_fn*()` has no enclosing `meta::methods<T>()` iteration", s.span);
                }
                const MetaScope parent_copy = *parent;
                std::vector<Type> m_params;
                Type m_ret;
                std::shared_ptr<const InstanceCall> m_call;
                resolve_meta_method_sig(parent_copy, m_params, m_ret, m_call);
                const size_t prefix_n = s.const_for->prefix_types.size();
                const size_t bounds_n = s.const_for->bounds.size();
                if (bounds_n == 0) {
                    return out;
                }
                const size_t trailing_n = bounds_n - 1;
                if (m_params.size() != prefix_n + trailing_n) {
                    return out;
                }
                for (size_t k = 0; k < prefix_n; ++k) {
                    if (substitute(s.const_for->prefix_types[k]) != m_params[k]) {
                        return out;
                    }
                }
                if (!method_can_become_fn_ptr(*parent_copy.method, m_ret)) {
                    fail(request_unit, "E0901",
                         "method '" + parent_copy.method_short_name +
                             "' cannot become a function pointer",
                         s.span);
                }
                auto build_chain = [&]() {
                    std::string chain;
                    for (const auto& step : instantiation_stack) {
                        chain += (chain.empty() ? " (instantiation chain: " : " -> ") + step;
                    }
                    if (!chain.empty()) {
                        chain += ')';
                    }
                    return chain;
                };
                for (size_t j = 0; j < trailing_n; ++j) {
                    if (const auto why = const_for_bound_miss(program, s.const_for->bounds[j],
                                                              m_params[prefix_n + j]);
                        !why.empty()) {
                        std::string message =
                            "method '" + parent_copy.method_short_name + "' parameter " +
                            std::to_string(prefix_n + j) + " of " +
                            display_diagnostic_type(program, parent_copy.target_type) +
                            " does not satisfy `const for` bound '" + s.const_for->bounds[j].name +
                            "': " + why + build_chain();
                        fail(request_unit, "E0806", message, request_span);
                    }
                }
                if (const auto why =
                        const_for_bound_miss(program, s.const_for->bounds.back(), m_ret);
                    !why.empty()) {
                    std::string message =
                        "method '" + parent_copy.method_short_name + "' return type of " +
                        display_diagnostic_type(program, parent_copy.target_type) +
                        " does not satisfy `const for` bound '" + s.const_for->bounds.back().name +
                        "': " + why + build_chain();
                    fail(request_unit, "E0806", message, request_span);
                }
                MetaScope scope;
                scope.kind = MetaScope::Kind::MethodSig;
                scope.var_symbol = s.symbol;
                scope.target_type = parent_copy.target_type;
                scope.structure = parent_copy.structure;
                scope.method = parent_copy.method;
                scope.method_index = parent_copy.method_index;
                scope.method_short_name = parent_copy.method_short_name;
                scope.method_unit = parent_copy.method_unit;
                scope.site_module = site_module;
                for (size_t j = 0; j < trailing_n; ++j) {
                    scope.type_bindings.emplace_back(s.const_for->bounds[j].name,
                                                     m_params[prefix_n + j]);
                    scope.bound_params.push_back(s.const_for->bounds[j]);
                }
                scope.type_bindings.emplace_back(s.const_for->bounds.back().name, m_ret);
                scope.bound_params.push_back(s.const_for->bounds.back());
                meta_scopes.push_back(std::move(scope));
                symbol_remaps.emplace_back();
                const Type concrete_fn = Type::function_pointer(std::move(m_params), m_ret);
                const int f_sym = declare_remapped_symbol(s.symbol);
                auto bind_stmt = make_stmt();
                bind_stmt->kind = Stmt::Binding;
                bind_stmt->span = s.span;
                bind_stmt->name = s.name;
                bind_stmt->type = concrete_fn;
                bind_stmt->symbol = f_sym;
                bind_stmt->expr = make_fn_ptr_expr(parent_copy, concrete_fn, m_call, s.span);
                auto iter_block = make_stmt();
                iter_block->kind = Stmt::Block;
                iter_block->span = s.span;
                iter_block->type = Type{"void"};
                iter_block->statements.push_back(std::move(bind_stmt));
                iter_block->statements.push_back(clone(*s.body));
                out->statements.push_back(std::move(iter_block));
                symbol_remaps.pop_back();
                meta_scopes.pop_back();
                return out;
            }
            const Type target = substitute(s.const_for->target_type);
            if (!is_meta_record(program, target)) {
                fail(request_unit, "E0102",
                     "type " + display_diagnostic_type(program, target) +
                         " does not implement meta::Record (expected a `struct` or `c struct`)",
                     s.span);
            }
            const auto found = program.structures->find(target.name);
            if (found == program.structures->end()) {
                fail(request_unit, "E0102",
                     "type " + display_diagnostic_type(program, target) +
                         " is not a concrete struct",
                     s.span);
            }
            const Structure* st = found->second;
            if (s.const_for->kind == Stmt::ConstForInfo::Kind::Methods) {
                const auto methods = meta_collect_methods(program, *st, site_module);
                for (size_t i = 0; i < methods.size(); ++i) {
                    MetaScope scope;
                    scope.kind = MetaScope::Kind::Method;
                    scope.var_symbol = s.symbol;
                    scope.target_type = target;
                    scope.structure = st;
                    scope.method = methods[i].fn;
                    scope.method_index = i;
                    scope.method_short_name = methods[i].short_name;
                    scope.method_unit = methods[i].unit_index;
                    scope.site_module = site_module;
                    meta_scopes.push_back(std::move(scope));
                    symbol_remaps.emplace_back();
                    out->statements.push_back(clone(*s.body));
                    symbol_remaps.pop_back();
                    meta_scopes.pop_back();
                }
                return out;
            }
            for (size_t i = 0; i < st->fields.size(); ++i) {
                const Field& field = st->fields[i];
                if (!meta_field_visible(*st, field, site_module)) {
                    continue;
                }
                if (!s.const_for->bounds.empty()) {
                    if (const auto why =
                            const_for_bound_miss(program, s.const_for->bounds[0], field.type);
                        !why.empty()) {
                        std::string chain;
                        for (const auto& step : instantiation_stack) {
                            chain += (chain.empty() ? " (instantiation chain: " : " -> ") + step;
                        }
                        if (!chain.empty()) {
                            chain += ')';
                        }
                        std::string message = "field '" + field.name;
                        message.append("' of ").append(display_diagnostic_type(program, target));
                        message.append(" does not satisfy `const for` bound '");
                        message.append(s.const_for->bounds[0].name).append("': ");
                        message.append(why).append(chain);
                        fail(request_unit, "E0806", message, request_span);
                    }
                }
                MetaScope scope;
                scope.kind = MetaScope::Kind::StructField;
                scope.var_symbol = s.symbol;
                scope.param_name = s.const_for->param_name;
                scope.target_type = target;
                scope.structure = st;
                scope.field_index = i;
                scope.field_type = field.type;
                scope.site_module = site_module;
                if (!s.const_for->bounds.empty()) {
                    scope.bound_param = s.const_for->bounds[0];
                }
                meta_scopes.push_back(std::move(scope));
                symbol_remaps.emplace_back();
                out->statements.push_back(clone(*s.body));
                symbol_remaps.pop_back();
                meta_scopes.pop_back();
            }
            return out;
        }
        E precloned_cond;
        if (!meta_scopes.empty() && (s.kind == Stmt::If || s.kind == Stmt::IfLet) && s.condition) {
            precloned_cond = clone(*s.condition);
            if (s.kind == Stmt::If && precloned_cond) {
                if (const auto b = eval_meta_const_bool(*precloned_cond)) {
                    if (!*b) {
                        if (s.otherwise) {
                            return clone(*s.otherwise);
                        }
                    } else if (s.body) {
                        return clone(*s.body);
                    }
                    auto empty = make_stmt();
                    empty->kind = Stmt::Block;
                    empty->span = s.span;
                    empty->type = Type{"void"};
                    return empty;
                }
            }
            if (s.kind == Stmt::IfLet && precloned_cond && precloned_cond->kind == Expr::Null) {
                if (s.otherwise) {
                    return clone(*s.otherwise);
                }
                auto empty = make_stmt();
                empty->kind = Stmt::Block;
                empty->span = s.span;
                empty->type = Type{"void"};
                return empty;
            }
        }
        auto c = make_stmt();
        c->kind = s.kind;
        c->span = s.span;
        c->name = s.name;
        c->op = s.op;
        c->label = s.label;
        c->loop_depth = s.loop_depth;
        c->mutable_binding = s.mutable_binding;
        c->unsafe_block = s.unsafe_block;
        c->range_for = s.range_for;
        c->for_in = s.for_in;
        c->for_exclusive = s.for_exclusive;
        c->for_enumerate = s.for_enumerate;
        c->destructure_part = s.destructure_part;
        c->destructure_end = s.destructure_end;
        if (s.destructure) {
            auto pat = std::make_shared<Stmt::Destructure>(*s.destructure);
            pat->type = substitute(pat->type);
            c->destructure = std::move(pat);
        }
        c->const_for = s.const_for;
        c->value_first = s.value_first;
        if (s.annotation) {
            c->annotation = substitute(*s.annotation);
        }
        c->type = substitute(s.type);
        c->symbol = (s.kind == Stmt::Binding || s.kind == Stmt::IfLet)
                        ? declare_remapped_symbol(s.symbol)
                        : s.symbol;
        c->expr = s.expr ? clone(*s.expr) : nullptr;
        c->condition = precloned_cond ? std::move(precloned_cond)
                                      : (s.condition ? clone(*s.condition) : nullptr);
        if (s.place) {
            preserve_place = (s.kind == Stmt::Assign);
            c->place = clone(*s.place);
            preserve_place = false;
        }
        const bool surrounding_unsafe = in_unsafe_block;
        in_unsafe_block = in_unsafe_block || s.unsafe_block;
        for (const auto& child : s.statements) {
            c->statements.push_back(clone(*child));
        }
        in_unsafe_block = surrounding_unsafe;
        if (s.body) {
            bool bound_const_struct = false;
            std::optional<const Expr*> prev_binding;
            if (s.kind == Stmt::IfLet && !s.mutable_binding && c->condition &&
                c->condition->kind == Expr::Present && !c->condition->type.reference() &&
                c->condition->args.size() == 1 &&
                c->condition->args[0]->kind == Expr::Initializer) {
                if (const auto prev = const_struct_bindings.find(c->symbol);
                    prev != const_struct_bindings.end()) {
                    prev_binding = prev->second;
                }
                const_struct_bindings[c->symbol] = c->condition->args[0].get();
                bound_const_struct = true;
            }
            c->body = clone(*s.body);
            if (bound_const_struct) {
                if (prev_binding) {
                    const_struct_bindings[c->symbol] = *prev_binding;
                } else {
                    const_struct_bindings.erase(c->symbol);
                }
            }
        }
        c->otherwise = s.otherwise ? clone(*s.otherwise) : nullptr;
        c->init = s.init ? clone(*s.init) : nullptr;
        c->increment = s.increment ? clone(*s.increment) : nullptr;
        return c;
    }
};
// PF1.a (P-008): the nominal types `t` names, so a CGU's key folds their transitive layout (a
// private struct in `ArrayList<S>` changes the clone's code).
void named_types(const Type& t, std::set<std::string>& out) {
    if (t.form == Type::Named) {
        out.insert(t.name.str());
    }
    if (t.element) {
        named_types(*t.element, out);
    }
    if (t.error) {
        named_types(*t.error, out);
    }
    if (t.params) {
        for (const auto& p : *t.params) {
            named_types(p, out);
        }
    }
}
// Phase 3A: deterministic ordering & deduplication for per-function generic providers.
void sort_unique_generic_providers(std::vector<std::pair<size_t, const Function*>>& list) {
    std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) {
        if (a.first != b.first) {
            return a.first < b.first;
        }
        return a.second->link_name < b.second->link_name;
    });
    list.erase(std::unique(list.begin(), list.end(),
                           [](const auto& a, const auto& b) {
                               return a.first == b.first &&
                                      a.second->link_name == b.second->link_name;
                           }),
               list.end());
}
// P2 b7 (D-P2.52): the instances one owner CGU holds before the shard count doubles.
constexpr size_t instances_per_bucket = 128;
// Phase 7B: finer-grained `-O2` sharding for user-dependent `<instances>` CGUs so editing one
// user type or function only re-optimizes a small shard instead of 128+ functions.
constexpr size_t o2_user_instances_per_bucket = 32;

// Phase 7B: identifies generic instances that depend 100% strictly on `shipped_std` units and
// built-in primitives (zero user types, functions, constants, statics, closures, or interfaces).
// Pure-std instances are partitioned into canonical `<std-instances>` CGUs eligible for
// cross-project `CLYNX_STD_CACHE` sharing and immune to user-code edits.
std::vector<bool> classify_pure_std_instances(const Program& program,
                                              const Instantiator& instantiator,
                                              const Partition& result) {
    const size_t count = result.instances.size();
    std::vector<bool> pure(count, false);
    if (count == 0) {
        return pure;
    }
    auto is_std_unit = [&](size_t u) -> bool {
        return u != 0 && u < program.units.size() && program.units[u]->shipped_std;
    };
    bool any_std_unit = false;
    for (size_t u = 1; u < program.units.size(); ++u) {
        if (program.units[u]->shipped_std) {
            any_std_unit = true;
            break;
        }
    }
    if (!any_std_unit) {
        return pure;
    }

    std::unordered_set<const Structure*> std_structs;
    std::unordered_set<const Enumeration*> std_enums;
    std::unordered_set<const Interface*> std_ifaces;
    std::unordered_set<std::string, StringHash, std::equal_to<>> std_iface_names;
    std::unordered_map<std::string_view, size_t> const_units;
    std::unordered_map<std::string_view, size_t> static_units;
    std::unordered_map<std::string_view, size_t> foreign_global_units;
    std::unordered_map<std::string_view, size_t> instance_by_link;
    instance_by_link.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        instance_by_link.emplace(result.instances[i]->link_name, i);
    }
    for (size_t u = 0; u < program.units.size(); ++u) {
        const auto& mod = program.units[u]->module;
        if (is_std_unit(u)) {
            for (const auto& s : mod.structures) {
                std_structs.insert(&s);
            }
            for (const auto& en : mod.enumerations) {
                std_enums.insert(&en);
            }
            for (const auto& iface : mod.interfaces) {
                std_ifaces.insert(&iface);
                std_iface_names.insert(
                    iface.module_name.empty() ? iface.name : iface.module_name + "." + iface.name);
            }
        }
        for (const auto& c : mod.constants) {
            const_units.emplace(c.link_name, u);
        }
        for (const auto& g : mod.globals) {
            if (g.is_static) {
                static_units.emplace(g.link_name, u);
            }
            if (g.c_extern) {
                foreign_global_units.emplace(g.link_name.empty() ? g.name : g.link_name, u);
            }
        }
    }

    // 0 = in-progress (cycle guard), 1 = non-std, 2 = pure-std
    std::unordered_map<std::string, uint8_t, StringHash, std::equal_to<>> type_memo;
    auto is_pure_type = [&](const auto& self, const Type& t) -> bool {
        if (t.form == Type::Parameter) {
            return false;
        }
        if (t.element && !self(self, *t.element)) {
            return false;
        }
        if (t.error && !self(self, *t.error)) {
            return false;
        }
        if (t.params) {
            for (const auto& p : *t.params) {
                if (!self(self, p)) {
                    return false;
                }
            }
        }
        if (t.args) {
            for (const auto& a : *t.args) {
                if (!a.value && !self(self, a.type)) {
                    return false;
                }
            }
        }
        if (t.form == Type::Interface) {
            if (t.fn_interface()) {
                // `Fn` / `FnMut` / `FnOnce` — element and params were already checked above.
                return true;
            }
            return std_iface_names.contains(t.name.str());
        }
        if (t.form != Type::Named) {
            return true;
        }
        const std::string_view name = t.name.str();
        if (name == "void" || name == "bool" || name == "char" || name == "never" ||
            name == "f16" || name == "bf16" || name == "f32" || name == "f64" || t.bits() != 0 ||
            t.simd()) {
            return true;
        }
        if (const auto it = type_memo.find(name); it != type_memo.end()) {
            return it->second != 1;
        }
        // Hold a reference to the mapped value (stable across unordered_map rehashes during
        // recursive `self(...)` calls; iterators are NOT).
        uint8_t& state = type_memo.emplace(std::string(name), uint8_t{0}).first->second;
        bool ok = false;
        if (program.structures) {
            if (const auto s_it = program.structures->find(t.name.str());
                s_it != program.structures->end()) {
                const Structure* s = s_it->second;
                ok = !s->poisoned && !s->placeholder;
                if (ok) {
                    if (s->tuple) {
                        // Structural tuple: pure iff every field is pure.
                    } else if (s->closure != nullptr) {
                        const auto u = instantiator.maybe_unit_of(s->closure);
                        ok = u && is_std_unit(*u);
                    } else if (s->instance_of != nullptr) {
                        ok = std_structs.contains(s->instance_of);
                        for (const auto& arg : s->instance_args) {
                            if (!ok) {
                                break;
                            }
                            ok = self(self, arg);
                        }
                    } else if (s->async_fn != nullptr) {
                        ok = s->generic_unit != nullptr && s->generic_unit->shipped_std &&
                             !program.units.empty() && s->generic_unit != program.units[0].get();
                    } else {
                        ok = std_structs.contains(s);
                    }
                }
                if (ok && s->destructor) {
                    const auto u = instantiator.maybe_unit_of(s->destructor);
                    ok = u && is_std_unit(*u);
                }
                if (ok) {
                    for (const auto& field : s->fields) {
                        if (!self(self, field.type)) {
                            ok = false;
                            break;
                        }
                    }
                }
                state = ok ? 2 : 1;
                return ok;
            }
        }
        if (program.enumerations) {
            if (const auto e_it = program.enumerations->find(t.name.str());
                e_it != program.enumerations->end()) {
                const Enumeration* en = e_it->second;
                ok = !en->poisoned && !en->placeholder;
                if (ok) {
                    if (en->instance_of != nullptr) {
                        ok = std_enums.contains(en->instance_of);
                        for (const auto& arg : en->instance_args) {
                            if (!ok) {
                                break;
                            }
                            ok = self(self, arg);
                        }
                    } else if (en->module_name.empty()) {
                        // Structural Result shape: pure iff every payload is pure.
                    } else {
                        ok = std_enums.contains(en);
                    }
                }
                if (ok && en->repr_type) {
                    ok = self(self, *en->repr_type);
                }
                if (ok && en->destructor) {
                    const auto u = instantiator.maybe_unit_of(en->destructor);
                    ok = u && is_std_unit(*u);
                }
                if (ok) {
                    for (const auto& variant : en->variants) {
                        for (const auto& field : variant.fields) {
                            if (!self(self, field.type)) {
                                ok = false;
                                break;
                            }
                        }
                        if (!ok) {
                            break;
                        }
                    }
                }
                state = ok ? 2 : 1;
                return ok;
            }
        }
        if (std_iface_names.contains(name)) {
            state = 2;
            return true;
        }
        state = 1;
        return false;
    };

    std::vector<std::vector<size_t>> extra_edges(count);
    for (size_t i = 0; i < count; ++i) {
        if (!is_std_unit(result.instance_units[i]) || i >= instantiator.templates.size() ||
            !instantiator.templates[i]) {
            continue;
        }
        bool ok = true;
        for (const size_t cu : instantiator.callee_units[i]) {
            if (!is_std_unit(cu)) {
                ok = false;
                break;
            }
        }
        if (ok && i < instantiator.args_of.size()) {
            for (const auto& arg : instantiator.args_of[i]) {
                if (!is_pure_type(is_pure_type, arg)) {
                    ok = false;
                    break;
                }
            }
        }
        const Function& f = *result.instances[i];
        if (ok && !is_pure_type(is_pure_type, f.result)) {
            ok = false;
        }
        if (ok) {
            for (const auto& p : f.parameters) {
                if (!is_pure_type(is_pure_type, p.type)) {
                    ok = false;
                    break;
                }
            }
        }
        if (ok && f.async_op && !is_pure_type(is_pure_type, f.async_op->type)) {
            ok = false;
        }
        if (ok && f.body) {
            struct BodyCheck {
                bool& ok;
                const decltype(is_pure_type)& check_type;
                const decltype(is_std_unit)& check_unit;
                const Instantiator& inst;
                const std::unordered_set<const Interface*>& std_ifaces;
                const std::unordered_map<std::string_view, size_t>& const_units;
                const std::unordered_map<std::string_view, size_t>& static_units;
                const std::unordered_map<std::string_view, size_t>& foreign_global_units;
                const std::unordered_map<std::string_view, size_t>& instance_by_link;
                std::vector<size_t>& edges;

                void operator()(const Stmt& st) const {
                    if (!ok) {
                        return;
                    }
                    if (!check_type(check_type, st.type)) {
                        ok = false;
                        return;
                    }
                    if (st.annotation && !check_type(check_type, *st.annotation)) {
                        ok = false;
                        return;
                    }
                    if (st.destructure && !check_type(check_type, st.destructure->type)) {
                        ok = false;
                        return;
                    }
                }
                void operator()(const Expr& e) const {
                    if (!ok) {
                        return;
                    }
                    if (!check_type(check_type, e.type)) {
                        ok = false;
                        return;
                    }
                    if ((e.kind == Expr::Cast || e.kind == Expr::PointerMethod) &&
                        (e.cast_type->form != Type::Named || !e.cast_type->name.empty()) &&
                        !check_type(check_type, e.cast_type)) {
                        ok = false;
                        return;
                    }
                    if (e.dyn_interface && !std_ifaces.contains(e.dyn_interface)) {
                        ok = false;
                        return;
                    }
                    if (e.instance_call && e.instance_call->generic) {
                        const auto u = inst.maybe_unit_of(e.instance_call->generic);
                        if (!u || !check_unit(*u)) {
                            ok = false;
                            return;
                        }
                        for (const auto& arg : e.instance_call->args) {
                            if (!check_type(check_type, arg)) {
                                ok = false;
                                return;
                            }
                        }
                    }
                    if (e.dyn_slot_calls) {
                        for (const auto& call : *e.dyn_slot_calls) {
                            if (!call || !call->generic) {
                                continue;
                            }
                            const auto u = inst.maybe_unit_of(call->generic);
                            if (!u || !check_unit(*u)) {
                                ok = false;
                                return;
                            }
                            for (const auto& arg : call->args) {
                                if (!check_type(check_type, arg)) {
                                    ok = false;
                                    return;
                                }
                            }
                        }
                    }
                    // On `Expr::PointerMethod`, `link_name` carries payload text (assert message,
                    // atomic orderings, caller fn display name) rather than a symbol, except for
                    // reflection/annotation queries. On interface coercion (`Expr::Cast` with
                    // `dyn_interface` or `crux_vt$` prefix), `link_name` is the vtable symbol
                    // whose concrete type, interface, and slot calls are checked above; we also
                    // verify every non-empty vtable slot symbol in `e.field_names`.
                    const bool is_vtable_cast =
                        e.kind == Expr::Cast &&
                        (e.dyn_interface != nullptr || e.link_name.starts_with("crux_vt$"));
                    if (is_vtable_cast) {
                        for (const auto& slot : e.field_names) {
                            if (slot.empty()) {
                                continue;
                            }
                            if (const auto u = inst.maybe_unit_of_link(slot)) {
                                if (!check_unit(*u)) {
                                    ok = false;
                                    return;
                                }
                            } else if (const auto it = instance_by_link.find(slot);
                                       it != instance_by_link.end()) {
                                edges.push_back(it->second);
                            } else {
                                ok = false;
                                return;
                            }
                        }
                    }
                    const bool skip_link_name =
                        is_vtable_cast || (e.kind == Expr::PointerMethod &&
                                           (e.text == "assert" || e.text.starts_with("atomic.") ||
                                            e.text == "caller_location"));
                    if (!skip_link_name && !e.link_name.empty()) {
                        if (const auto u = inst.maybe_unit_of_link(e.link_name)) {
                            if (!check_unit(*u)) {
                                ok = false;
                                return;
                            }
                        } else if (const auto it = instance_by_link.find(e.link_name);
                                   it != instance_by_link.end()) {
                            edges.push_back(it->second);
                        } else if (const auto c_it = const_units.find(e.link_name);
                                   c_it != const_units.end()) {
                            if (!check_unit(c_it->second)) {
                                ok = false;
                                return;
                            }
                        } else if (const auto s_it = static_units.find(e.link_name);
                                   s_it != static_units.end()) {
                            if (!check_unit(s_it->second)) {
                                ok = false;
                                return;
                            }
                        } else if (const auto f_it = foreign_global_units.find(e.link_name);
                                   f_it != foreign_global_units.end()) {
                            if (!check_unit(f_it->second)) {
                                ok = false;
                                return;
                            }
                        } else if (!e.link_name.starts_with("crux_rt_") &&
                                   !e.link_name.starts_with("crux_math_") &&
                                   !e.link_name.starts_with("crux_cpu_") &&
                                   !e.link_name.starts_with("crux_try_") &&
                                   e.link_name != "crux_panic" && e.link_name != "crux_allocate" &&
                                   e.link_name != "crux_deallocate" &&
                                   e.link_name != "crux_note_drop") {
                            // Unrecognized external symbol: fail closed.
                            ok = false;
                            return;
                        }
                    }
                }
            } checker{
                ok,          is_pure_type, is_std_unit,          instantiator,     std_ifaces,
                const_units, static_units, foreign_global_units, instance_by_link, extra_edges[i]};
            walk_stmt(*f.body, checker);
        }
        pure[i] = ok;
    }

    // Propagate non-std taint transitively across instance call edges until fixed point.
    for (bool changed = true; changed;) {
        changed = false;
        for (size_t i = 0; i < count; ++i) {
            if (!pure[i]) {
                continue;
            }
            for (const size_t callee : instantiator.callees[i]) {
                if (callee >= count || !pure[callee]) {
                    pure[i] = false;
                    changed = true;
                    break;
                }
            }
            if (!pure[i]) {
                continue;
            }
            for (const size_t callee : extra_edges[i]) {
                if (callee >= count || !pure[callee]) {
                    pure[i] = false;
                    changed = true;
                    break;
                }
            }
        }
    }
    return pure;
}

void emit_instance_shard(const Instantiator& instantiator, Partition& result,
                         std::vector<size_t>& members, size_t bucket, size_t buckets,
                         bool std_shard) {
    std::sort(members.begin(), members.end(), [&](size_t a, size_t b) {
        return result.instances[a]->link_name < result.instances[b]->link_name;
    });
    Cgu cgu;
    cgu.bucket = bucket;
    cgu.buckets = buckets;
    cgu.instances = true;
    cgu.std_instances = std_shard;
    std::set<size_t> providers;
    std::set<std::string> layout_types;
    for (size_t i : members) {
        cgu.fns.push_back({result.instance_units[i], result.instances[i].get()});
        providers.insert(result.instance_units[i]);
        if (i < instantiator.templates.size() && instantiator.templates[i]) {
            cgu.generic_providers.emplace_back(result.instance_units[i], instantiator.templates[i]);
        }
        providers.insert(instantiator.callee_units[i].begin(), instantiator.callee_units[i].end());
        for (const auto& argument : instantiator.args_of[i]) {
            named_types(argument, layout_types);
        }
    }
    sort_unique_generic_providers(cgu.generic_providers);
    // The lowest declaring unit names the shard (metadata, the key's own-unit input); every
    // other declaring or callee unit is a provider, so any of their edits rebuilds it.
    cgu.unit = result.instance_units[members.front()];
    for (size_t i : members) {
        cgu.unit = std::min(cgu.unit, result.instance_units[i]);
    }
    providers.erase(cgu.unit);
    cgu.providers.assign(providers.begin(), providers.end());
    cgu.layout_types.assign(layout_types.begin(), layout_types.end());
    result.instances_placed += members.size();
    result.cgus.push_back(std::move(cgu));
}

// P2 b7 (D-P2.49) + Phase 7B: the instance CGUs, appended after the unit CGUs.
// 1. Pure `shipped_std` instances are grouped canonically by `(declaring_module, type_args)` into
//    dedicated `<std-instances>` CGUs eligible for global `CLYNX_STD_CACHE` sharing across
//    unrelated projects and completely isolated from user-code edits.
// 2. Remaining (user-dependent) instances are placed in shard `fnv(link_name) % B` of the
//    user instances (`B * per_bucket >= count`, with finer `-O2` sharding of 32/bucket vs 128 at
//    O0/O1 so `-O2` edits re-optimize only the tiny affected shard).
void own_instances(const Program& program, const Instantiator& instantiator, Partition& result) {
    const size_t count = result.instances.size();
    if (count == 0) {
        return;
    }
    const std::vector<bool> pure_std = classify_pure_std_instances(program, instantiator, result);
    std::map<std::string, std::vector<size_t>> std_groups;
    std::vector<size_t> user_indices;
    user_indices.reserve(count);
    auto owner_type_key = [](const Function* t) -> std::string {
        if (!t) {
            return {};
        }
        std::string_view raw;
        if (!t->destructor_target.empty()) {
            raw = t->destructor_target;
        } else if (t->method_type && !t->method_type->name.empty()) {
            raw = t->method_type->name.str();
        } else {
            raw = t->name;
            if (const auto dot = raw.find('.'); dot != std::string_view::npos) {
                raw = raw.substr(0, dot);
            }
        }
        if (const auto lt = raw.find('<'); lt != std::string_view::npos) {
            raw = raw.substr(0, lt);
        }
        if (const auto last_dot = raw.rfind('.'); last_dot != std::string_view::npos) {
            raw = raw.substr(last_dot + 1);
        }
        return std::string(raw);
    };
    for (size_t i = 0; i < count; ++i) {
        if (pure_std[i]) {
            const auto& mod_name = program.units[result.instance_units[i]]->module.name;
            const Function* tmpl =
                i < instantiator.templates.size() ? instantiator.templates[i] : nullptr;
            const size_t owner_arity = tmpl ? tmpl->owner_generics : 0;
            std::string group_key;
            if (owner_arity > 0 && i < instantiator.args_of.size() &&
                instantiator.args_of[i].size() >= owner_arity) {
                std::vector<Type> owner_args(instantiator.args_of[i].begin(),
                                             instantiator.args_of[i].begin() +
                                                 static_cast<std::ptrdiff_t>(owner_arity));
                const std::string owner_name = owner_type_key(tmpl);
                std::string stem = mod_name;
                if (!owner_name.empty()) {
                    stem.push_back('.');
                    stem += owner_name;
                }
                group_key = instance_link_name(stem, owner_args);
            } else {
                group_key = mod_name + "$free";
            }
            std_groups[std::move(group_key)].push_back(i);
        } else {
            user_indices.push_back(i);
        }
    }
    const size_t std_buckets = std_groups.size();
    size_t std_ordinal = 0;
    for (auto& [_, members] : std_groups) {
        emit_instance_shard(instantiator, result, members, std_ordinal++, std_buckets, true);
    }
    if (user_indices.empty()) {
        return;
    }
    const size_t per_bucket =
        result.cross_unit_inline ? o2_user_instances_per_bucket : instances_per_bucket;
    size_t buckets = 1;
    while (buckets * per_bucket < user_indices.size()) {
        buckets *= 2;
    }
    std::vector<std::vector<size_t>> split(buckets);
    for (const size_t i : user_indices) {
        split[static_cast<size_t>(fnv_pair(result.instances[i]->link_name).first % buckets)]
            .push_back(i);
    }
    for (size_t bucket = 0; bucket < buckets; ++bucket) {
        auto& members = split[bucket];
        if (members.empty()) {
            continue;
        }
        emit_instance_shard(instantiator, result, members, bucket, buckets, false);
    }
}
void place_instances_in(const Program& program, Partition& result);

void mark_generic_unit_exports(const Program& program, Partition& result) {
    for (size_t u = 0; u < program.units.size(); ++u) {
        for (const auto& f : program.units[u]->module.functions) {
            if (!f.generics.empty()) {
                // D116: an instance in another CGU may call this unit's private functions.
                for (const auto& g : program.units[u]->module.functions) {
                    if (g.generics.empty()) {
                        result.exported.insert(&g);
                    }
                }
                for (const auto& gp : program.units[u]->module.synthesized_methods) {
                    if (gp->generics.empty()) {
                        result.exported.insert(gp.get());
                    }
                }
                break;
            }
        }
    }
}

void run_recheck_mode(const Program& program, const Partition& result) {
    if (recheck_mode().empty()) {
        return;
    }
    const auto recheck_borrows = instance_borrow_checker(const_cast<Program&>(program));
    for (size_t i = 0; i < result.instances.size(); ++i) {
        auto& f = *result.instances[i];
        if (f.async_op || f.async_body) {
            continue; // R9 s5: the transformed async body is not the checked shape (debt R9 s5)
        }
        const size_t unit = result.instance_units[i];
        auto& source = *program.units[unit]->source;
        const auto residue = [&](const Type& t, Span span) {
            if (type_mentions_any_parameter(t)) {
                source.fail("E9000",
                            "internal compiler error: instance '" + f.link_name +
                                "' keeps a type parameter in " +
                                display_diagnostic_type(program, t) +
                                " after substitution; please report",
                            span);
            }
        };
        residue(f.result, f.span);
        for (const auto& p : f.parameters) {
            residue(p.type, f.span);
        }
        struct Visit {
            const decltype(residue)& residue;
            Source& source;
            void operator()(const Expr& e) const {
                residue(e.type, e.span);
                if (e.kind == Expr::Cast) {
                    residue(e.cast_type, e.span);
                }
            }
            void operator()(const Stmt& st) const {
                if (st.kind == Stmt::ConstFor && st.body) {
                    source.fail("E9000",
                                "internal compiler error: unexpanded `const for` survived "
                                "instantiation",
                                st.span);
                }
                residue(st.type, st.span);
                if (st.annotation) {
                    residue(*st.annotation, st.span);
                }
            }
        } visit{residue, source};
        if (f.body) {
            walk_stmt(*f.body, visit);
        }
        recheck_borrows(unit, f);
    }
    for (size_t i = 0; i < result.expanded_functions.size(); ++i) {
        auto& f = *result.expanded_functions[i];
        const size_t unit = result.expanded_units[i];
        auto& source = *program.units[unit]->source;
        const auto residue = [&](const Type& t, Span span) {
            if (type_mentions_any_parameter(t)) {
                source.fail("E9000",
                            "internal compiler error: expanded fn '" + f.link_name +
                                "' keeps a type parameter in " +
                                display_diagnostic_type(program, t) +
                                " after substitution; please report",
                            span);
            }
        };
        struct Visit {
            const decltype(residue)& residue;
            Source& source;
            void operator()(const Expr& e) const {
                residue(e.type, e.span);
            }
            void operator()(const Stmt& st) const {
                if (st.kind == Stmt::ConstFor && st.body) {
                    source.fail("E9000",
                                "internal compiler error: unexpanded `const for` survived "
                                "concrete expansion",
                                st.span);
                }
                residue(st.type, st.span);
            }
        } visit{residue, source};
        if (f.body) {
            walk_stmt(*f.body, visit);
        }
        recheck_borrows(unit, f);
    }
}
} // namespace

// HX1.4 (L1438): an instance error lands in the source of the unit that declares the generic
// (a std unit, another module); only the entry source is reported, so the diagnostics move
// there as the borrow check does (D202), or the build exits 1 with no diagnostic. Merged on
// success too, like check_borrows, so a diagnostic recorded without a Stop is not dropped.
void place_instances(const Program& program, Partition& result) {
    if (program.units.empty()) {
        place_instances_in(program, result);
        return;
    }
    with_merged_diagnostics(*program.units[0]->source, program.units,
                            [&] { place_instances_in(program, result); });
}

namespace {
void place_instances_in(const Program& program, Partition& result) {
    AstArenaScope arena_scope(ensure_arena(result).get());
    bool any = false;
    for (size_t u = 0; u < program.units.size(); ++u) {
        for (const auto& f : program.units[u]->module.functions) {
            if (!f.generics.empty() || (f.body && contains_const_for(*f.body))) {
                any = true;
                break;
            }
        }
        for (const auto& fp : program.units[u]->module.synthesized_methods) {
            if (!fp->generics.empty() || (fp->body && contains_const_for(*fp->body))) {
                any = true;
                break;
            }
        }
        if (any) {
            break;
        }
    }
    mark_generic_unit_exports(program, result);
    if (!any) {
        return; // no generic fn or const for: nothing to walk (gen_project stays as before)
    }
    Instantiator instantiator(program, result);
    // UA.2: expand any non-generic functions holding `const for` before rooting instances.
    std::unordered_map<const Function*, const Function*> expanded_non_generic;
    for (auto& cgu : result.cgus) {
        for (auto& entry : cgu.fns) {
            const Function* orig = entry.function;
            if (!orig->generics.empty() || !orig->body || !contains_const_for(*orig->body)) {
                continue;
            }
            const Function*& exp = expanded_non_generic[orig];
            if (!exp) {
                exp = instantiator.expand_concrete(*orig, entry.unit);
                if (result.exported.contains(orig)) {
                    result.exported.insert(exp);
                }
                result.functions[exp->link_name] = exp;
            }
            entry.function = exp;
        }
    }
    // c5 slice 5: drop glue of a concrete instance of a generic struct with a destructor calls
    // that destructor's instance; every CGU gets it (program.structures is name-ordered, so
    // the order is deterministic; narrowing to CGUs whose drop glue reaches it = debt).
    // Instantiating a generic fn (or a destructor) makes struct instances on demand
    // (substitute_instance_type: `Holder<T>` in `wrap<u8>`, an instance's fields, enum payloads),
    // so instantiate every CGU's calls and every destructor to a fixpoint first: each round
    // roots the destructors of the struct instances the previous round made.
    std::map<std::string, std::shared_ptr<InstanceCall>> destructors; // by struct name
    std::vector<size_t> owns;
    owns.reserve(result.cgus.size());
    for (const auto& cgu : result.cgus) {
        owns.push_back(cgu.fns.size());
    }
    const auto own_roots = [&](size_t c, std::vector<size_t>& roots) {
        const auto& cgu = result.cgus[c];
        for (size_t i = 0; i < owns[c]; ++i) {
            const auto [unit, function] = cgu.fns[i];
            auto visit = [&](const Expr& e) {
                if (e.instance_call) {
                    roots.push_back(instantiator.instance(e.instance_call, e.span, unit));
                }
                if (e.dyn_slot_calls) { // d1b: a generic instance's vtable slots
                    for (const auto& call : *e.dyn_slot_calls) {
                        if (call) {
                            roots.push_back(instantiator.instance(call, e.span, unit));
                        }
                    }
                }
            };
            if (function->body) {
                walk_stmt(*function->body, visit);
            }
        }
    };
    for (bool grew = true; grew;) {
        std::vector<std::pair<std::string, std::shared_ptr<InstanceCall>>> fresh;
        for (const auto& [name, s] : *program.structures) {
            if (!s->instance_of || !s->instance_of->destructor || s->poisoned) {
                continue;
            }
            if (std::any_of(s->instance_args.begin(), s->instance_args.end(),
                            [](const Type& t) { return type_mentions_any_parameter(t); })) {
                continue;
            }
            if (destructors.contains(name)) {
                continue;
            }
            auto call = std::make_shared<InstanceCall>();
            call->generic = s->instance_of->destructor;
            call->args = s->instance_args;
            fresh.emplace_back(name, std::move(call));
        }
        // c5 slice 7 (D486): generic enum destructors root the same way.
        for (const auto& [name, en] : *program.enumerations) {
            if (!en->instance_of || !en->instance_of->destructor || en->poisoned ||
                destructors.contains(name) ||
                std::any_of(en->instance_args.begin(), en->instance_args.end(),
                            [](const Type& t) { return type_mentions_any_parameter(t); })) {
                continue;
            }
            auto call = std::make_shared<InstanceCall>();
            call->generic = en->instance_of->destructor;
            call->args = en->instance_args;
            fresh.emplace_back(name, std::move(call));
        }
        // Collected first: instantiating below inserts into program.structures / enumerations.
        std::ranges::sort(fresh, [](const auto& a, const auto& b) { return a.first < b.first; });
        const size_t before = program.structures->size() + program.enumerations->size();
        for (auto& [name, call] : fresh) {
            instantiator.instance(call, call->generic->span,
                                  instantiator.unit_declaring(call->generic));
            destructors.emplace(std::move(name), std::move(call));
        }
        std::vector<size_t> scratch;
        for (size_t c = 0; c < result.cgus.size(); ++c) {
            own_roots(c, scratch); // memoized: later rounds only look the instances up
        }
        grew =
            !fresh.empty() || program.structures->size() + program.enumerations->size() != before;
    }
    for (size_t c = 0; c < result.cgus.size(); ++c) {
        auto& cgu = result.cgus[c];
        std::vector<size_t> roots;
        roots.reserve(destructors.size());
        for (const auto& [name, call] : destructors) {
            roots.push_back(instantiator.instance(call, call->generic->span,
                                                  instantiator.unit_declaring(call->generic)));
        }
        own_roots(c, roots);
        // The closure over nested instance calls, in first-use order.
        std::vector<bool> placed(result.instances.size(), false);
        std::vector<size_t> order;
        std::set<size_t> providers;
        // PF1.a (P-008): the nominal types the instances' arguments name, so the CGU's key folds
        // their transitive layout (a private struct in `ArrayList<S>` changes the clone's code).
        std::set<std::string> layout_types;
        for (size_t at = 0; at < roots.size(); ++at) {
            const size_t index = roots[at];
            if (placed[index]) {
                continue;
            }
            placed[index] = true;
            order.push_back(index);
            providers.insert(instantiator.owners[index]);
            if ((cgu.whole_program || instantiator.owners[index] != cgu.unit) &&
                index < instantiator.templates.size() && instantiator.templates[index]) {
                cgu.generic_providers.emplace_back(instantiator.owners[index],
                                                   instantiator.templates[index]);
            }
            for (const auto& argument : instantiator.args_of[index]) {
                named_types(argument, layout_types);
            }
            providers.insert(instantiator.callee_units[index].begin(),
                             instantiator.callee_units[index].end());
            for (size_t callee : instantiator.callees[index]) {
                roots.push_back(callee);
            }
        }
        sort_unique_generic_providers(cgu.generic_providers);
        // P2 b7 (D-P2.49): owned instances live in the instance shards; this CGU only
        // declares the ones it calls. Its key keeps the providers and layouts below (coarse:
        // the declarations need only the generics' signatures, D-P2.51).
        if (!result.instances_owned) {
            for (size_t index : order) {
                cgu.fns.push_back({result.instance_units[index], result.instances[index].get()});
            }
            result.instances_placed += order.size();
        }
        for (size_t unit : providers) {
            if (cgu.whole_program || unit != cgu.unit) {
                cgu.providers.push_back(unit);
            }
        }
        cgu.layout_types.assign(layout_types.begin(), layout_types.end());
    }
    // P2 a4: each instance's own layout roots, for a CGU that imports it (copy_key).
    result.instance_layout_types.resize(result.instances.size());
    for (size_t i = 0; i < result.instances.size() && i < instantiator.args_of.size(); ++i) {
        std::set<std::string> names;
        for (const auto& argument : instantiator.args_of[i]) {
            named_types(argument, names);
        }
        result.instance_layout_types[i].assign(names.begin(), names.end());
    }
    instantiator.finish_frame_layouts();
    if (result.instances_owned) {
        own_instances(program, instantiator, result);
    }
    for (const auto& f : result.instances) {
        result.functions.emplace(f->link_name, f.get());
    }
    run_recheck_mode(program, result);
}
} // namespace

struct ReachableInstances {
    std::unique_ptr<Instantiator> instantiator;
};

ReachablePlan::ReachablePlan() = default;
ReachablePlan::~ReachablePlan() = default;
// NOLINTNEXTLINE(bugprone-exception-escape): Reachability move allocates on MSVC
ReachablePlan::ReachablePlan(ReachablePlan&&) noexcept = default;
ReachablePlan& ReachablePlan::operator=(ReachablePlan&&) noexcept = default;

ReachablePlan plan_reachable_instances(const Program& program, Partition& result,
                                       const ReachabilityOptions& opts,
                                       const SummaryReachMap* summary_reach) {
    AstArenaScope arena_scope(ensure_arena(result).get());
    ReachablePlan plan;
    mark_generic_unit_exports(program, result);
    auto run = [&] {
        plan.state = std::make_unique<ReachableInstances>();
        plan.state->instantiator = std::make_unique<Instantiator>(program, result);
        ReachabilityExpander expander{
            [&](const Function& f, size_t unit) -> const Function* {
                return plan.state->instantiator->expand_concrete(f, unit);
            },
            [&](const std::shared_ptr<const InstanceCall>& call, Span span, size_t span_unit) {
                (void)plan.state->instantiator->instance(call, span, span_unit);
            },
        };
        plan.reach = compute_reachability(program, result, opts, expander, summary_reach);
    };
    if (program.units.empty()) {
        run();
    } else {
        with_merged_diagnostics(*program.units[0]->source, program.units, run);
    }
    return plan;
}

namespace {
void collect_generic_destructors_for_fn(
    const Program& program, const Function& f, size_t fn_unit, const Reachability& reach,
    const SummaryReachMap* summary_reach, Instantiator& instantiator,
    std::unordered_set<std::string, StringHash, std::equal_to<>>& seen_nominals,
    std::vector<size_t>& roots) {
    if (reach.reachable_generic_destructors.empty()) {
        return;
    }
    std::vector<std::string> pending_nominals;
    auto push_nominal = [&](std::string_view name) {
        if (!name.empty() && name != "void" && !seen_nominals.contains(name)) {
            pending_nominals.emplace_back(name);
            seen_nominals.emplace(name);
        }
    };
    auto push_type = [&](const Type& root_type) {
        collect_concrete_nominals(root_type, push_nominal);
    };
    push_type(f.result);
    for (const auto& p : f.parameters) {
        push_type(p.type);
    }
    if (f.async_op) {
        push_type(f.async_op->type);
    }
    if (f.summary_skipped) {
        if (summary_reach && program.body_summaries &&
            fn_unit < program.body_summaries->predict.size()) {
            const auto& pred = program.body_summaries->predict[fn_unit];
            const std::string pbytes(reinterpret_cast<const char*>(pred.data()), pred.size());
            if (const auto u_it = summary_reach->units.find(pbytes);
                u_it != summary_reach->units.end()) {
                if (const auto f_it = u_it->second.find(f.link_name); f_it != u_it->second.end()) {
                    for (const auto& nom : f_it->second.nominal_types) {
                        push_nominal(nom);
                    }
                }
            }
        }
    } else if (f.body) {
        walk_reach_stmt(*f.body, [](const Expr&) {}, push_type);
    }
    while (!pending_nominals.empty()) {
        const std::string name = std::move(pending_nominals.back());
        pending_nominals.pop_back();
        if (program.structures) {
            if (const auto s_it = program.structures->find(name);
                s_it != program.structures->end()) {
                const Structure* s = s_it->second;
                if (s->instance_of && s->instance_of->destructor && !s->poisoned &&
                    reach.reachable_generic_destructors.contains(name)) {
                    auto call = std::make_shared<InstanceCall>();
                    call->generic = s->instance_of->destructor;
                    call->args = s->instance_args;
                    roots.push_back(instantiator.instance(
                        call, call->generic->span, instantiator.unit_declaring(call->generic)));
                }
                for (const auto& field : s->fields) {
                    push_type(field.type);
                }
                for (const auto& arg : s->instance_args) {
                    push_type(arg);
                }
                continue;
            }
        }
        if (program.enumerations) {
            if (const auto e_it = program.enumerations->find(name);
                e_it != program.enumerations->end()) {
                const Enumeration* en = e_it->second;
                if (en->instance_of && en->instance_of->destructor && !en->poisoned &&
                    reach.reachable_generic_destructors.contains(name)) {
                    auto call = std::make_shared<InstanceCall>();
                    call->generic = en->instance_of->destructor;
                    call->args = en->instance_args;
                    roots.push_back(instantiator.instance(
                        call, call->generic->span, instantiator.unit_declaring(call->generic)));
                }
                if (en->repr_type) {
                    push_type(*en->repr_type);
                }
                for (const auto& variant : en->variants) {
                    for (const auto& field : variant.fields) {
                        push_type(field.type);
                    }
                }
                for (const auto& arg : en->instance_args) {
                    push_type(arg);
                }
            }
        }
    }
}
} // namespace

void finalize_reachable_instances(const Program& program, Partition& result, ReachablePlan& plan,
                                  const SummaryReachMap* summary_reach) {
    if (!plan.state || !plan.state->instantiator) {
        return;
    }
    AstArenaScope arena_scope(ensure_arena(result).get());
    auto finalize = [&] {
        auto& instantiator = *plan.state->instantiator;
        const size_t n_inst = result.instances.size();
        if (n_inst == 0) {
            run_recheck_mode(program, result);
            return;
        }
        std::vector<size_t> owns;
        owns.reserve(result.cgus.size());
        for (const auto& cgu : result.cgus) {
            owns.push_back(cgu.fns.size());
        }
        for (size_t c = 0; c < result.cgus.size(); ++c) {
            auto& cgu = result.cgus[c];
            std::vector<size_t> roots;
            std::unordered_set<std::string, StringHash, std::equal_to<>> seen_nominals;
            for (size_t i = 0; i < owns[c]; ++i) {
                const auto [unit, function] = cgu.fns[i];
                collect_generic_destructors_for_fn(program, *function, unit, plan.reach,
                                                   summary_reach, instantiator, seen_nominals,
                                                   roots);
                if (function->body && !function->summary_skipped) {
                    auto visit = [&](const Expr& e) {
                        if (e.instance_call && !e.instance_call->generic->builtin) {
                            roots.push_back(instantiator.instance(e.instance_call, e.span, unit));
                        }
                        if (e.dyn_slot_calls) {
                            for (const auto& call : *e.dyn_slot_calls) {
                                if (call) {
                                    roots.push_back(instantiator.instance(call, e.span, unit));
                                }
                            }
                        }
                    };
                    walk_stmt(*function->body, visit);
                }
            }
            std::vector<bool> placed(result.instances.size(), false);
            std::vector<size_t> order;
            std::set<size_t> providers;
            std::set<std::string> layout_types;
            for (size_t at = 0; at < roots.size(); ++at) {
                const size_t index = roots[at];
                if (index >= placed.size()) {
                    placed.resize(result.instances.size(), false);
                }
                if (placed[index]) {
                    continue;
                }
                placed[index] = true;
                order.push_back(index);
                providers.insert(instantiator.owners[index]);
                if ((cgu.whole_program || instantiator.owners[index] != cgu.unit) &&
                    index < instantiator.templates.size() && instantiator.templates[index]) {
                    cgu.generic_providers.emplace_back(instantiator.owners[index],
                                                       instantiator.templates[index]);
                }
                for (const auto& argument : instantiator.args_of[index]) {
                    named_types(argument, layout_types);
                }
                providers.insert(instantiator.callee_units[index].begin(),
                                 instantiator.callee_units[index].end());
                for (size_t callee : instantiator.callees[index]) {
                    roots.push_back(callee);
                }
                collect_generic_destructors_for_fn(
                    program, *result.instances[index], result.instance_units[index], plan.reach,
                    summary_reach, instantiator, seen_nominals, roots);
            }
            sort_unique_generic_providers(cgu.generic_providers);
            if (!result.instances_owned) {
                for (size_t index : order) {
                    cgu.fns.push_back(
                        {result.instance_units[index], result.instances[index].get()});
                }
                result.instances_placed += order.size();
            }
            for (size_t unit : providers) {
                if (cgu.whole_program || unit != cgu.unit) {
                    cgu.providers.push_back(unit);
                }
            }
            cgu.layout_types.assign(layout_types.begin(), layout_types.end());
        }
        result.instance_layout_types.resize(result.instances.size());
        for (size_t i = 0; i < result.instances.size() && i < instantiator.args_of.size(); ++i) {
            std::set<std::string> names;
            for (const auto& argument : instantiator.args_of[i]) {
                named_types(argument, names);
            }
            result.instance_layout_types[i].assign(names.begin(), names.end());
        }
        instantiator.finish_frame_layouts();
        if (result.instances_owned) {
            own_instances(program, instantiator, result);
        }
        for (const auto& f : result.instances) {
            result.functions.emplace(f->link_name, f.get());
        }
        run_recheck_mode(program, result);
    };
    if (program.units.empty()) {
        finalize();
    } else {
        with_merged_diagnostics(*program.units[0]->source, program.units, finalize);
    }
}
} // namespace crux
