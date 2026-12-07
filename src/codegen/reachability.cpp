#include "codegen/reachability.hpp"

#include "codegen/cgu.hpp"
#include "summary.hpp"

#include <algorithm>
#include <charconv>
#include <set>
#include <stdexcept>

namespace crux {
namespace {
constexpr std::string_view reach_header = "crux-summary-reach-1\n";
constexpr std::string_view reach_mac_domain = "crux-summary-reach-mac-1\n";
constexpr size_t hex_digits = 2 * hash_size;

Digest reach_mac(const Digest& secret, std::string_view body) {
    Hasher hasher(secret);
    hasher.update(reach_mac_domain).update(body);
    return hasher.digest();
}

std::string digest_bytes(const Digest& d) {
    return {reinterpret_cast<const char*>(d.data()), d.size()};
}

std::optional<Digest> parse_digest_hex(std::string_view text) {
    if (text.size() != hex_digits) {
        return std::nullopt;
    }
    Digest digest{};
    for (size_t i = 0; i < hash_size; ++i) {
        unsigned value = 0;
        for (size_t j = 0; j < 2; ++j) {
            const char c = text[2 * i + j];
            unsigned nibble = 0;
            if (c >= '0' && c <= '9') {
                nibble = static_cast<unsigned>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                nibble = static_cast<unsigned>(c - 'a' + 10);
            } else {
                return std::nullopt;
            }
            value = value * 16 + nibble;
        }
        digest[i] = static_cast<unsigned char>(value);
    }
    return digest;
}

std::optional<size_t> parse_uint(std::string_view text, size_t limit) {
    if (text.empty() || text.size() > 20 || (text.size() > 1 && text[0] == '0')) {
        return std::nullopt;
    }
    size_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() || value > limit) {
        return std::nullopt;
    }
    return value;
}

std::optional<std::string_view> next_line(std::string_view& bytes) {
    const auto end = bytes.find('\n');
    if (end == std::string_view::npos) {
        return std::nullopt;
    }
    const auto line = bytes.substr(0, end);
    bytes.remove_prefix(end + 1);
    return line;
}

std::optional<std::string_view> next_word(std::string_view& line) {
    const auto end = line.find(' ');
    if (end == std::string_view::npos) {
        return std::nullopt;
    }
    const auto token = line.substr(0, end);
    line.remove_prefix(end + 1);
    return token;
}

std::optional<std::string_view> parse_len_str(std::string_view& bytes, size_t limit) {
    const auto colon = bytes.find(':');
    if (colon == std::string_view::npos) {
        return std::nullopt;
    }
    const auto len = parse_uint(bytes.substr(0, colon), limit);
    if (!len) {
        return std::nullopt;
    }
    bytes.remove_prefix(colon + 1);
    if (bytes.size() < *len) {
        return std::nullopt;
    }
    const auto str = bytes.substr(0, *len);
    bytes.remove_prefix(*len);
    return str;
}

template <class OnName>
bool collect_concrete_nominals_impl(const Type& t, OnName&& on_name) {
    // Fast-path primitive leaf types (i32, u64, bool, void, ...): never in structures/enumerations.
    if (t.form == Type::Named && !t.element && !t.error && !t.params) {
        const std::string_view sv = t.name.str();
        if (sv.empty() || (sv[0] != '(' && sv.find('.') == std::string_view::npos)) {
            return false;
        }
        if (!(t.traits && t.traits->parametric)) {
            on_name(sv);
            return false;
        }
        return true;
    }
    bool parametric = t.form == Type::Parameter || (t.traits && t.traits->parametric) ||
                      (t.form == Type::Array && t.length_expr != nullptr);
    if (t.element && collect_concrete_nominals_impl(*t.element, on_name)) {
        parametric = true;
    }
    if (t.error && collect_concrete_nominals_impl(*t.error, on_name)) {
        parametric = true;
    }
    if (t.params) {
        for (const auto& p : *t.params) {
            if (collect_concrete_nominals_impl(p, on_name)) {
                parametric = true;
            }
        }
    }
    if (!parametric && t.form == Type::Named && !t.name.empty() && t.name != "void") {
        on_name(std::string_view(t.name.str()));
    }
    return parametric;
}

template <class OnFn>
void for_each_dyn_conformance_method(const Program& program, const Expr& e, OnFn&& on_fn) {
    if (e.kind != Expr::Cast || !e.dyn_interface || e.args.empty() || !e.args[0] ||
        !e.args[0]->type.element) {
        return;
    }
    const Type& concrete = *e.args[0]->type.element;
    if (concrete.form != Type::Named || type_mentions_any_parameter(concrete)) {
        return;
    }
    std::string_view key = concrete.name.str();
    if (program.structures) {
        if (const auto s = program.structures->find(concrete.name);
            s != program.structures->end() && s->second->instance_of) {
            key = s->second->instance_of->type.name.str();
        }
    }
    if (program.enumerations) {
        if (const auto en = program.enumerations->find(concrete.name);
            en != program.enumerations->end() && en->second->instance_of) {
            key = en->second->instance_of->type.name.str();
        }
    }
    const std::string lookup_key(key);
    for (const auto& req : e.dyn_interface->requirements) {
        const auto met =
            program.conformance_methods.find({e.dyn_interface, lookup_key, "", req.name});
        if (met != program.conformance_methods.end() && met->second.first &&
            met->second.first->generics.empty()) {
            on_fn(met->second.first);
        }
    }
}

template <class OnExpr, class OnType>
void walk_pattern_impl(const MatchPattern& pat, OnExpr&& on_expr, OnType&& on_type) {
    if (pat.struct_type) {
        on_type(*pat.struct_type);
    }
    for (const auto& entry : pat.entries) {
        if (entry.sub) {
            walk_pattern_impl(*entry.sub, on_expr, on_type);
        }
    }
    for (const auto& v : pat.values) {
        if (v.low) {
            on_expr(*v.low);
        }
        if (v.high) {
            on_expr(*v.high);
        }
    }
}

template <class OnExpr, class OnStmt, class OnType>
void walk_reach_expr_impl(const Expr& e, OnExpr&& on_expr, OnStmt&& on_stmt, OnType&& on_type) {
    on_expr(e);
    on_type(e.type);
    if (e.cast_type.present()) {
        on_type(e.cast_type.get());
    }
    if (e.bound_arguments) {
        for (const auto& arg : *e.bound_arguments) {
            on_type(arg);
        }
    }
    if (e.count) {
        walk_reach_expr_impl(*e.count, on_expr, on_stmt, on_type);
    }
    for (const auto& a : e.args) {
        if (a) {
            walk_reach_expr_impl(*a, on_expr, on_stmt, on_type);
        }
    }
    for (const auto& arm : e.arms) {
        if (!arm) {
            continue;
        }
        for (const auto& t : arm->types) {
            on_type(t);
        }
        for (const auto& ft : arm->field_tests) {
            on_type(ft.type);
        }
        for (const auto& dp : arm->drop_paths) {
            on_type(dp.second);
        }
        if (arm->pattern) {
            walk_pattern_impl(*arm->pattern, [&](const Expr& ex) {
                walk_reach_expr_impl(ex, on_expr, on_stmt, on_type);
            }, on_type);
        }
        for (const auto& pp : arm->payload_patterns) {
            if (pp) {
                walk_pattern_impl(*pp, [&](const Expr& ex) {
                    walk_reach_expr_impl(ex, on_expr, on_stmt, on_type);
                }, on_type);
            }
        }
        for (const auto& v : arm->values) {
            if (v.low) {
                walk_reach_expr_impl(*v.low, on_expr, on_stmt, on_type);
            }
            if (v.high) {
                walk_reach_expr_impl(*v.high, on_expr, on_stmt, on_type);
            }
        }
        if (arm->guard) {
            walk_reach_expr_impl(*arm->guard, on_expr, on_stmt, on_type);
        }
        if (arm->expr) {
            walk_reach_expr_impl(*arm->expr, on_expr, on_stmt, on_type);
        }
        if (arm->body) {
            on_stmt(*arm->body);
        }
    }
}

template <class OnExpr, class OnType>
void walk_reach_stmt_impl(const Stmt& s, OnExpr&& on_expr, OnType&& on_type) {
    on_type(s.type);
    if (s.annotation) {
        on_type(*s.annotation);
    }
    if (s.destructure) {
        on_type(s.destructure->type);
    }
    if (s.const_for) {
        on_type(s.const_for->target_type);
        on_type(s.const_for->field_type);
        for (const auto& pt : s.const_for->prefix_types) {
            on_type(pt);
        }
    }
    for (const E* e : {&s.expr, &s.condition, &s.place}) {
        if (*e) {
            walk_reach_expr_impl(
                **e, on_expr,
                [&](const Stmt& nested) { walk_reach_stmt_impl(nested, on_expr, on_type); },
                on_type);
        }
    }
    for (const auto& child : s.statements) {
        if (child) {
            walk_reach_stmt_impl(*child, on_expr, on_type);
        }
    }
    for (const S* child : {&s.body, &s.otherwise, &s.init, &s.increment}) {
        if (*child) {
            walk_reach_stmt_impl(**child, on_expr, on_type);
        }
    }
}
} // namespace

bool reachability_enabled(const ReachabilityOptions& opts) {
    if (opts.disabled) {
        return false;
    }
    const auto raw = environment_value("CRUX_INTERNAL_REACHABILITY");
    return !raw || *raw != "off";
}

bool type_mentions_any_parameter(const Type& t) {
    return t.form == Type::Parameter || (t.traits && t.traits->parametric) ||
           (t.form == Type::Array && t.length_expr != nullptr) ||
           (t.element && type_mentions_any_parameter(*t.element)) ||
           (t.error && type_mentions_any_parameter(*t.error)) ||
           (t.params && std::ranges::any_of(*t.params, [](const Type& p) {
                return type_mentions_any_parameter(p);
            }));
}

void collect_concrete_nominals(const Type& t,
                               const std::function<void(std::string_view)>& on_name) {
    collect_concrete_nominals_impl(t, on_name);
}

void walk_reach_expr(const Expr& e, const std::function<void(const Expr&)>& on_expr,
                     const std::function<void(const Type&)>& on_type) {
    walk_reach_expr_impl(
        e, on_expr, [&](const Stmt& s) { walk_reach_stmt_impl(s, on_expr, on_type); }, on_type);
}

void walk_reach_stmt(const Stmt& s, const std::function<void(const Expr&)>& on_expr,
                     const std::function<void(const Type&)>& on_type) {
    walk_reach_stmt_impl(s, on_expr, on_type);
}

SummaryFunctionReach extract_function_reach(const Program& program, const Function& f) {
    SummaryFunctionReach out;
    out.link_name = f.link_name;
    std::set<std::string> callees;
    std::set<std::string, std::less<>> nominals;
    auto record_type = [&](const Type& root_type) {
        collect_concrete_nominals_impl(root_type, [&](std::string_view name) {
            if (!nominals.contains(name)) {
                nominals.emplace(name);
            }
        });
    };
    auto record_link = [&](std::string_view link) {
        if (!link.empty()) {
            callees.emplace(link);
        }
    };
    record_type(f.result);
    for (const auto& p : f.parameters) {
        record_type(p.type);
    }
    if (f.async_op) {
        record_type(f.async_op->type);
    }
    if (f.async_poll) {
        record_link(f.async_poll->link_name);
    }
    if (f.async_body) {
        record_link(f.async_body->link_name);
    }
    auto on_expr = [&](const Expr& e) {
        if (!e.link_name.empty() && e.kind != Expr::Cast) {
            record_link(e.link_name);
        }
        if (e.kind == Expr::Cast && (e.dyn_interface || e.type.interface_reference() ||
                                     e.type.owned_closure())) {
            for (const auto& slot : e.field_names) {
                record_link(slot);
            }
            for_each_dyn_conformance_method(program, e,
                                            [&](const Function* m) { record_link(m->link_name); });
        }
    };
    if (f.body) {
        walk_reach_stmt_impl(*f.body, on_expr, record_type);
    }
    out.callees.assign(callees.begin(), callees.end());
    out.nominal_types.assign(nominals.begin(), nominals.end());
    return out;
}

std::optional<SummaryReachMap> parse_summary_reach(const Digest& secret, std::string_view bytes,
                                                   size_t max_bytes) {
    if (bytes.size() > max_bytes || !bytes.starts_with(reach_header)) {
        return std::nullopt;
    }
    bytes.remove_prefix(reach_header.size());
    constexpr std::string_view mac_tag = "mac ";
    if (bytes.size() < mac_tag.size() + hex_digits + 1 || !bytes.starts_with(mac_tag) ||
        bytes[mac_tag.size() + hex_digits] != '\n') {
        return std::nullopt;
    }
    const auto recorded = parse_digest_hex(bytes.substr(mac_tag.size(), hex_digits));
    if (!recorded) {
        return std::nullopt;
    }
    bytes.remove_prefix(mac_tag.size() + hex_digits + 1);
    if (!digest_equal(*recorded, reach_mac(secret, bytes))) {
        return std::nullopt;
    }
    constexpr size_t min_fn_bytes = 9;   // "fn 0: 0 0\n"
    constexpr size_t min_edge_bytes = 5; // "c 0:\n" or "t 0:\n"
    SummaryReachMap map;
    while (!bytes.empty()) {
        auto line = next_line(bytes);
        if (!line || !line->starts_with("unit ") || map.units.size() >= summary_unit_limit) {
            return std::nullopt;
        }
        line->remove_prefix(5);
        const auto predict_text = next_word(*line);
        if (!predict_text) {
            return std::nullopt;
        }
        const auto predict = parse_digest_hex(*predict_text);
        const auto fn_count = parse_uint(*line, summary_function_limit);
        if (!predict || !fn_count || *fn_count > bytes.size() / min_fn_bytes) {
            return std::nullopt;
        }
        auto& unit_map = map.units[digest_bytes(*predict)];
        for (size_t i = 0; i < *fn_count; ++i) {
            auto fn_line = next_line(bytes);
            if (!fn_line || !fn_line->starts_with("fn ")) {
                return std::nullopt;
            }
            fn_line->remove_prefix(3);
            const auto name = parse_len_str(*fn_line, summary_name_limit);
            if (!name || fn_line->empty() || (*fn_line)[0] != ' ') {
                return std::nullopt;
            }
            fn_line->remove_prefix(1);
            const auto n_callees = next_word(*fn_line);
            if (!n_callees) {
                return std::nullopt;
            }
            const auto c_count = parse_uint(*n_callees, summary_function_limit);
            const auto t_count = parse_uint(*fn_line, summary_function_limit);
            if (!c_count || !t_count) {
                return std::nullopt;
            }
            const size_t max_edges = bytes.size() / min_edge_bytes;
            if (*c_count > max_edges || *t_count > max_edges || *c_count + *t_count > max_edges) {
                return std::nullopt;
            }
            SummaryFunctionReach fn_reach;
            fn_reach.link_name = std::string(*name);
            fn_reach.callees.reserve(*c_count);
            fn_reach.nominal_types.reserve(*t_count);
            for (size_t j = 0; j < *c_count; ++j) {
                auto c_line = next_line(bytes);
                if (!c_line || !c_line->starts_with("c ")) {
                    return std::nullopt;
                }
                c_line->remove_prefix(2);
                const auto c_name = parse_len_str(*c_line, summary_name_limit);
                if (!c_name || !c_line->empty()) {
                    return std::nullopt;
                }
                fn_reach.callees.emplace_back(*c_name);
            }
            for (size_t j = 0; j < *t_count; ++j) {
                auto t_line = next_line(bytes);
                if (!t_line || !t_line->starts_with("t ")) {
                    return std::nullopt;
                }
                t_line->remove_prefix(2);
                const auto t_name = parse_len_str(*t_line, summary_name_limit);
                if (!t_name || !t_line->empty()) {
                    return std::nullopt;
                }
                fn_reach.nominal_types.emplace_back(*t_name);
            }
            unit_map.emplace(fn_reach.link_name, std::move(fn_reach));
        }
    }
    return map;
}

std::optional<SummaryReachMap> read_summary_reach(const Digest& secret,
                                                  const std::filesystem::path& file,
                                                  size_t max_bytes) {
    const auto read = read_bounded(file, max_bytes);
    if (read.status != BoundedRead::Ok) {
        return std::nullopt;
    }
    return parse_summary_reach(secret, read.text, max_bytes);
}

std::string format_summary_reach(const Digest& secret, const Program& program,
                                 const BodySummaries& summaries,
                                 const SummaryReachMap* previous) {
    std::string body;
    std::unordered_set<std::string> seen_predict;
    for (size_t index = 0; index < program.units.size(); ++index) {
        if (summaries.tainted[index] || index >= summaries.predict.size()) {
            continue;
        }
        const std::string pbytes = digest_bytes(summaries.predict[index]);
        if (!seen_predict.insert(pbytes).second) {
            continue;
        }
        const auto& functions = program.units[index]->module.functions;
        std::vector<SummaryFunctionReach> entries;
        const std::unordered_map<std::string, SummaryFunctionReach>* prev_unit = nullptr;
        if (previous) {
            if (const auto found = previous->units.find(pbytes); found != previous->units.end()) {
                prev_unit = &found->second;
            }
        }
        bool ok = true;
        for (const auto& f : functions) {
            if (!summary_plain_function(f)) {
                continue;
            }
            if (f.link_name.size() > summary_name_limit) {
                ok = false;
                break;
            }
            if (f.summary_skipped) {
                if (!prev_unit) {
                    ok = false;
                    break;
                }
                const auto found = prev_unit->find(f.link_name);
                if (found == prev_unit->end()) {
                    ok = false;
                    break;
                }
                entries.push_back(found->second);
            } else {
                entries.push_back(extract_function_reach(program, f));
            }
        }
        if (!ok) {
            continue;
        }
        body += "unit " + to_hex(summaries.predict[index]) + ' ' + std::to_string(entries.size()) +
                '\n';
        for (const auto& e : entries) {
            body += "fn " + std::to_string(e.link_name.size()) + ':' + e.link_name + ' ' +
                    std::to_string(e.callees.size()) + ' ' +
                    std::to_string(e.nominal_types.size()) + '\n';
            for (const auto& c : e.callees) {
                body += "c " + std::to_string(c.size()) + ':' + c + '\n';
            }
            for (const auto& t : e.nominal_types) {
                body += "t " + std::to_string(t.size()) + ':' + t + '\n';
            }
        }
    }
    return std::string(reach_header) + "mac " + to_hex(reach_mac(secret, body)) + '\n' + body;
}

Reachability compute_reachability(const Program& program, Partition& partition,
                                  const ReachabilityOptions& opts,
                                  const ReachabilityExpander& expander,
                                  const SummaryReachMap* summary_reach) {
    Reachability reach;
    if (!reachability_enabled(opts)) {
        reach.pruned = false;
        return reach;
    }
    reach.pruned = true;
    if (program.units.empty()) {
        return reach;
    }

    std::unordered_map<const Function*, size_t> fn_unit;
    size_t est_fns = 0;
    for (const auto& u : program.units) {
        est_fns += u->module.functions.size() + u->module.synthesized_methods.size();
    }
    fn_unit.reserve(est_fns);
    reach.reachable_functions.reserve(est_fns);
    for (size_t u = 0; u < program.units.size(); ++u) {
        for (const auto& f : program.units[u]->module.functions) {
            fn_unit.emplace(&f, u);
            if (f.async_poll) {
                fn_unit.emplace(f.async_poll, u);
            }
        }
        for (const auto& fp : program.units[u]->module.synthesized_methods) {
            fn_unit.emplace(fp.get(), u);
        }
    }
    auto require_fn_unit = [&](const Function* f) -> size_t {
        const auto it = fn_unit.find(f);
        if (it == fn_unit.end()) {
            throw std::runtime_error(
                "internal compiler error: missing declaring unit for reachable function '" +
                f->link_name + "'");
        }
        return it->second;
    };

    struct InstReq {
        std::shared_ptr<const InstanceCall> call;
        Span span;
        size_t span_unit;
    };

    std::vector<const Function*> fn_worklist;
    fn_worklist.reserve(std::min<size_t>(est_fns, 1024));
    std::vector<InstReq> inst_worklist;
    std::vector<std::string_view> nominal_worklist;
    nominal_worklist.reserve(256);
    std::unordered_set<const Constant*> seen_constants;
    std::unordered_set<std::string_view> seen_nominals;
    seen_nominals.reserve(256);
    std::unordered_set<std::string> seen_inst_keys;

    // For summary-eligible non-root units (dependencies/stdlib in per-unit non-library builds):
    // prune completely dead units (0 CGUs), but once a unit is live, retain all its non-generic
    // functions and statics stably so caller edits never churn CGU keys, reshuffle LPT buckets,
    // or trigger SummaryStale.
    const bool summary_eligible_units =
        !opts.whole_program && !opts.library && opts.fuzz_target.empty();
    std::vector<uint8_t> unit_expanded(program.units.size(), 0);
    std::function<void(size_t)> mark_unit_live_if_summary_eligible;

    auto mark_fn = [&](const Function* f) {
        if (!f || f->builtin || f->c_abi == Function::CAbi::Extern || !f->generics.empty() ||
            f->instance) {
            return;
        }
        const size_t u = require_fn_unit(f);
        if (reach.reachable_functions.insert(f).second) {
            fn_worklist.push_back(f);
            mark_unit_live_if_summary_eligible(u);
        }
    };

    auto mark_nominal_name = [&](std::string_view name) {
        if (!name.empty() && name != "void" && seen_nominals.insert(name).second) {
            nominal_worklist.push_back(name);
        }
    };

    auto mark_type = [&](const Type& root_type) {
        collect_concrete_nominals_impl(root_type, mark_nominal_name);
    };

    auto queue_instance = [&](const std::shared_ptr<const InstanceCall>& call, Span span,
                              size_t span_unit) {
        if (!call || !call->generic || call->generic->builtin) {
            return;
        }
        for (const auto& arg : call->args) {
            if (type_mentions_any_parameter(arg)) {
                return;
            }
        }
        const std::string link = instance_link_name(call->generic->link_name, call->args);
        if (seen_inst_keys.insert(link).second) {
            inst_worklist.push_back({call, span, span_unit});
        }
    };

    size_t active_unit = 0;
    std::function<void(const Expr&)> walk_expr_node;
    std::function<void(const Constant*)> mark_constant = [&](const Constant* c) {
        if (!c || !seen_constants.insert(c).second) {
            return;
        }
        mark_type(c->type);
        if (c->expr) {
            walk_reach_expr_impl(
                *c->expr, walk_expr_node,
                [&](const Stmt& st) { walk_reach_stmt_impl(st, walk_expr_node, mark_type); },
                mark_type);
        }
    };

    std::function<void(const GlobalDeclaration*)> mark_static = [&](const GlobalDeclaration* g) {
        if (!g || !g->is_static) {
            return;
        }
        if (reach.reachable_statics.insert(g).second) {
            mark_type(g->type);
            if (g->initializer) {
                const size_t saved_unit = active_unit;
                active_unit = g->unit;
                walk_reach_expr_impl(
                    *g->initializer, walk_expr_node,
                    [&](const Stmt& st) { walk_reach_stmt_impl(st, walk_expr_node, mark_type); },
                    mark_type);
                active_unit = saved_unit;
            }
            mark_unit_live_if_summary_eligible(g->unit);
        }
    };

    mark_unit_live_if_summary_eligible = [&](size_t u) {
        if (!summary_eligible_units || u == 0 || u >= program.units.size() || unit_expanded[u]) {
            return;
        }
        unit_expanded[u] = true;
        const auto& mod = program.units[u]->module;
        for (const auto& uf : mod.functions) {
            if (uf.generics.empty() && !uf.test && !uf.bench) {
                mark_fn(&uf);
            }
        }
        for (const auto& ufp : mod.synthesized_methods) {
            if (ufp->generics.empty()) {
                mark_fn(ufp.get());
            }
        }
        for (const auto& ug : mod.globals) {
            if (ug.is_static) {
                mark_static(&ug);
            }
        }
    };

    auto mark_link_name = [&](std::string_view link) {
        if (link.empty()) {
            return;
        }
        if (const auto fit = partition.functions.find(link); fit != partition.functions.end()) {
            mark_fn(fit->second);
            return;
        }
        if (const auto sit = partition.statics.find(link); sit != partition.statics.end()) {
            mark_static(sit->second);
            return;
        }
        if (const auto cit = partition.constants.find(link); cit != partition.constants.end()) {
            mark_constant(cit->second);
            return;
        }
    };

    walk_expr_node = [&](const Expr& e) {
        if (e.instance_call && !e.instance_call->generic->builtin) {
            queue_instance(e.instance_call, e.span, active_unit);
        }
        if (!e.link_name.empty() && e.kind != Expr::Cast) {
            mark_link_name(e.link_name);
        }
        if (e.kind == Expr::Cast && (e.dyn_interface || e.type.interface_reference() ||
                                     e.type.owned_closure())) {
            for (const auto& slot : e.field_names) {
                mark_link_name(slot);
            }
            if (e.dyn_slot_calls) {
                for (const auto& call : *e.dyn_slot_calls) {
                    if (call) {
                        queue_instance(call, e.span, active_unit);
                    }
                }
            }
            for_each_dyn_conformance_method(program, e, [&](const Function* m) { mark_fn(m); });
        }
    };

    auto walk_function_body = [&](const Function& f, size_t unit_idx) {
        active_unit = unit_idx;
        mark_type(f.result);
        for (const auto& p : f.parameters) {
            mark_type(p.type);
        }
        if (f.async_op) {
            mark_type(f.async_op->type);
        }
        if (f.async_poll) {
            mark_fn(f.async_poll);
        }
        if (f.async_body) {
            mark_fn(f.async_body);
        }
        if (f.summary_skipped) {
            if (!summary_reach || !program.body_summaries ||
                unit_idx >= program.body_summaries->predict.size()) {
                throw SummaryStale{};
            }
            const auto u_it = summary_reach->units.find(
                digest_bytes(program.body_summaries->predict[unit_idx]));
            if (u_it == summary_reach->units.end()) {
                throw SummaryStale{};
            }
            const auto f_it = u_it->second.find(f.link_name);
            if (f_it == u_it->second.end()) {
                throw SummaryStale{};
            }
            for (const auto& c : f_it->second.callees) {
                mark_link_name(c);
            }
            for (const auto& t : f_it->second.nominal_types) {
                mark_nominal_name(t);
            }
            return;
        }
        if (f.body) {
            walk_reach_stmt_impl(*f.body, walk_expr_node, mark_type);
        }
    };

    // --- Seed Roots ---
    const auto& root_pkg = program.units[0]->package_id;
    if (opts.is_exec && !opts.test_build && !opts.bench_build && opts.fuzz_target.empty()) {
        for (const auto& f : program.units[0]->module.functions) {
            if (f.name == "main") {
                mark_fn(&f);
            }
        }
    }
    if (!opts.fuzz_target.empty()) {
        if (const auto found = partition.functions.find(opts.fuzz_target);
            found != partition.functions.end()) {
            mark_fn(found->second);
        } else {
            for (const auto& f : program.units[0]->module.functions) {
                if (f.name == opts.fuzz_target || f.link_name == opts.fuzz_target) {
                    mark_fn(&f);
                }
            }
        }
    }
    for (size_t u = 0; u < program.units.size(); ++u) {
        const auto& unit = *program.units[u];
        const bool root_user_unit = !unit.shipped_std && unit.package_id == root_pkg;
        for (const auto& f : unit.module.functions) {
            if (f.c_abi == Function::CAbi::Export || f.panic_hook) {
                mark_fn(&f);
            } else if (opts.test_build && root_user_unit && (f.test || f.bench)) {
                mark_fn(&f);
            } else if (opts.bench_build && root_user_unit && f.bench) {
                mark_fn(&f);
            }
        }
    }

    // --- Fixpoint Worklist ---
    size_t walked_instances = 0;
    while (!fn_worklist.empty() || !nominal_worklist.empty() || !inst_worklist.empty()) {
        while (!fn_worklist.empty()) {
            const Function* f = fn_worklist.back();
            fn_worklist.pop_back();
            const size_t unit_idx = require_fn_unit(f);
            const Function* walked = f;
            if (program.has_const_for && !f->summary_skipped && f->body &&
                contains_const_for(*f->body) && expander.expand_concrete) {
                const Function*& exp = reach.expanded_non_generic[f];
                if (!exp) {
                    exp = expander.expand_concrete(*f, unit_idx);
                    reach.reachable_functions.insert(exp);
                    fn_unit.emplace(exp, unit_idx);
                    if (partition.exported.contains(f)) {
                        partition.exported.insert(exp);
                    }
                    partition.functions[exp->link_name] = exp;
                    if (partition.cross_unit_inline) {
                        partition.function_units.emplace(exp, unit_idx);
                    }
                }
                walked = exp;
            }
            walk_function_body(*walked, unit_idx);
        }
        while (!nominal_worklist.empty()) {
            const std::string_view name = nominal_worklist.back();
            nominal_worklist.pop_back();
            if (program.structures) {
                if (const auto s_it = program.structures->find(name);
                    s_it != program.structures->end()) {
                    const Structure* s = s_it->second;
                    if (s->destructor) {
                        mark_fn(s->destructor);
                    }
                    if (s->instance_of && s->instance_of->destructor && !s->poisoned &&
                        std::ranges::none_of(s->instance_args, type_mentions_any_parameter)) {
                        if (reach.reachable_generic_destructors.emplace(name).second) {
                            auto call = std::make_shared<InstanceCall>();
                            call->generic = s->instance_of->destructor;
                            call->args = s->instance_args;
                            const size_t u = require_fn_unit(call->generic);
                            queue_instance(call, call->generic->span, u);
                        }
                    }
                    if (s->closure) {
                        if (s->closure->generics.empty()) {
                            mark_fn(s->closure);
                        } else if (s->instance_of && s->instance_of->closure &&
                                   std::ranges::none_of(s->instance_args,
                                                        type_mentions_any_parameter)) {
                            auto call = std::make_shared<InstanceCall>();
                            call->generic = s->instance_of->closure;
                            call->args = s->instance_args;
                            const size_t u = require_fn_unit(call->generic);
                            queue_instance(call, call->generic->span, u);
                        }
                    }
                    for (const auto& field : s->fields) {
                        mark_type(field.type);
                    }
                    for (const auto& arg : s->instance_args) {
                        mark_type(arg);
                    }
                    continue;
                }
            }
            if (program.enumerations) {
                if (const auto e_it = program.enumerations->find(name);
                    e_it != program.enumerations->end()) {
                    const Enumeration* en = e_it->second;
                    if (en->destructor) {
                        mark_fn(en->destructor);
                    }
                    if (en->instance_of && en->instance_of->destructor && !en->poisoned &&
                        std::ranges::none_of(en->instance_args, type_mentions_any_parameter)) {
                        if (reach.reachable_generic_destructors.emplace(name).second) {
                            auto call = std::make_shared<InstanceCall>();
                            call->generic = en->instance_of->destructor;
                            call->args = en->instance_args;
                            const size_t u = require_fn_unit(call->generic);
                            queue_instance(call, call->generic->span, u);
                        }
                    }
                    if (en->repr_type) {
                        mark_type(*en->repr_type);
                    }
                    for (const auto& variant : en->variants) {
                        for (const auto& field : variant.fields) {
                            mark_type(field.type);
                        }
                    }
                    for (const auto& arg : en->instance_args) {
                        mark_type(arg);
                    }
                }
            }
        }
        if (!inst_worklist.empty()) {
            const InstReq req = std::move(inst_worklist.back());
            inst_worklist.pop_back();
            if (expander.instantiate) {
                expander.instantiate(req.call, req.span, req.span_unit);
            }
            while (walked_instances < partition.instances.size()) {
                const size_t idx = walked_instances++;
                const size_t inst_unit = idx < partition.instance_units.size()
                                             ? partition.instance_units[idx]
                                             : 0;
                walk_function_body(*partition.instances[idx], inst_unit);
            }
        }
    }
    return reach;
}
} // namespace crux
