#include "codegen/reachability.hpp"

#include "codegen/cgu.hpp"
#include "summary.hpp"

#include <algorithm>
#include <charconv>
#include <set>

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

bool contains_const_for_stmt(const Stmt& s) {
    if (s.kind == Stmt::ConstFor) {
        return true;
    }
    for (const auto& child : s.statements) {
        if (child && contains_const_for_stmt(*child)) {
            return true;
        }
    }
    for (const S* child : {&s.body, &s.otherwise, &s.init, &s.increment}) {
        if (*child && contains_const_for_stmt(**child)) {
            return true;
        }
    }
    if (s.expr) {
        for (const auto& arm : s.expr->arms) {
            if (arm && arm->body && contains_const_for_stmt(*arm->body)) {
                return true;
            }
        }
    }
    return false;
}

bool type_mentions_param(const Type& t) {
    return t.form == Type::Parameter || (t.traits && t.traits->parametric) ||
           (t.form == Type::Array && t.length_expr != nullptr) ||
           (t.element && type_mentions_param(*t.element)) ||
           (t.error && type_mentions_param(*t.error)) ||
           (t.params &&
            std::ranges::any_of(*t.params, [](const Type& p) { return type_mentions_param(p); }));
}

template <class OnFn>
void for_each_dyn_conformance_method(const Program& program, const Expr& e, OnFn&& on_fn) {
    if (e.kind != Expr::Cast || !e.dyn_interface || e.args.empty() || !e.args[0] ||
        !e.args[0]->type.element) {
        return;
    }
    const Type& concrete = *e.args[0]->type.element;
    if (concrete.form != Type::Named || type_mentions_param(concrete)) {
        return;
    }
    std::string key = concrete.name.str();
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
    for (const auto& req : e.dyn_interface->requirements) {
        const auto met = program.conformance_methods.find({e.dyn_interface, key, "", req.name});
        if (met != program.conformance_methods.end() && met->second.first &&
            met->second.first->generics.empty()) {
            on_fn(met->second.first);
        }
    }
}

template <class OnType> void unwrap_type_names(const Type& t, OnType&& on_type) {
    on_type(t);
    if (t.element) {
        unwrap_type_names(*t.element, on_type);
    }
    if (t.error) {
        unwrap_type_names(*t.error, on_type);
    }
    if (t.params) {
        for (const auto& p : *t.params) {
            unwrap_type_names(p, on_type);
        }
    }
}

template <class OnExpr, class OnType>
void walk_pattern(const MatchPattern& pat, OnExpr&& on_expr, OnType&& on_type) {
    if (pat.struct_type) {
        on_type(*pat.struct_type);
    }
    for (const auto& entry : pat.entries) {
        if (entry.sub) {
            walk_pattern(*entry.sub, on_expr, on_type);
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
void walk_reach_expr(const Expr& e, OnExpr&& on_expr, OnStmt&& on_stmt, OnType&& on_type) {
    on_expr(e);
    on_type(e.type);
    on_type(e.cast_type);
    if (e.bound_arguments) {
        for (const auto& arg : *e.bound_arguments) {
            on_type(arg);
        }
    }
    if (e.count) {
        walk_reach_expr(*e.count, on_expr, on_stmt, on_type);
    }
    for (const auto& a : e.args) {
        if (a) {
            walk_reach_expr(*a, on_expr, on_stmt, on_type);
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
            walk_pattern(*arm->pattern, [&](const Expr& ex) {
                walk_reach_expr(ex, on_expr, on_stmt, on_type);
            }, on_type);
        }
        for (const auto& pp : arm->payload_patterns) {
            if (pp) {
                walk_pattern(*pp, [&](const Expr& ex) {
                    walk_reach_expr(ex, on_expr, on_stmt, on_type);
                }, on_type);
            }
        }
        for (const auto& v : arm->values) {
            if (v.low) {
                walk_reach_expr(*v.low, on_expr, on_stmt, on_type);
            }
            if (v.high) {
                walk_reach_expr(*v.high, on_expr, on_stmt, on_type);
            }
        }
        if (arm->guard) {
            walk_reach_expr(*arm->guard, on_expr, on_stmt, on_type);
        }
        if (arm->expr) {
            walk_reach_expr(*arm->expr, on_expr, on_stmt, on_type);
        }
        if (arm->body) {
            on_stmt(*arm->body);
        }
    }
}

template <class OnExpr, class OnType>
void walk_reach_stmt(const Stmt& s, OnExpr&& on_expr, OnType&& on_type) {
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
            walk_reach_expr(
                **e, on_expr,
                [&](const Stmt& nested) { walk_reach_stmt(nested, on_expr, on_type); }, on_type);
        }
    }
    for (const auto& child : s.statements) {
        if (child) {
            walk_reach_stmt(*child, on_expr, on_type);
        }
    }
    for (const S* child : {&s.body, &s.otherwise, &s.init, &s.increment}) {
        if (*child) {
            walk_reach_stmt(**child, on_expr, on_type);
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

SummaryFunctionReach extract_function_reach(const Program& program, const Partition& partition,
                                            const Function& f) {
    SummaryFunctionReach out;
    out.link_name = f.link_name;
    std::set<std::string> callees;
    std::set<std::string> nominals;
    auto record_type = [&](const Type& root_type) {
        unwrap_type_names(root_type, [&](const Type& t) {
            if (t.form == Type::Named && t.name != "void" && !type_mentions_param(t)) {
                nominals.insert(t.name.str());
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
        (void)partition;
    };
    if (f.body) {
        walk_reach_stmt(*f.body, on_expr, record_type);
    }
    out.callees.assign(callees.begin(), callees.end());
    out.nominal_types.assign(nominals.begin(), nominals.end());
    return out;
}

std::optional<SummaryReachMap> read_summary_reach(const Digest& secret,
                                                  const std::filesystem::path& file,
                                                  size_t max_bytes) {
    const auto read = read_bounded(file, max_bytes);
    if (read.status != BoundedRead::Ok) {
        return std::nullopt;
    }
    std::string_view bytes = read.text;
    if (!bytes.starts_with(reach_header)) {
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
        if (!predict || !fn_count) {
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

std::string format_summary_reach(const Digest& secret, const Program& program,
                                 const Partition& partition, const BodySummaries& summaries,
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
                entries.push_back(extract_function_reach(program, partition, f));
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
    reach.unit_live.assign(program.units.size(), false);
    if (!reachability_enabled(opts)) {
        reach.pruned = false;
        std::fill(reach.unit_live.begin(), reach.unit_live.end(), true);
        return reach;
    }
    reach.pruned = true;
    if (program.units.empty()) {
        return reach;
    }
    // Unit 0 always keeps at least one CGU (cgu.entry: main / test runner / ABI symbol).
    reach.unit_live[0] = true;

    std::unordered_map<const Function*, size_t> fn_unit;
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

    struct InstReq {
        std::shared_ptr<const InstanceCall> call;
        Span span;
        size_t span_unit;
    };

    std::vector<const Function*> fn_worklist;
    std::vector<InstReq> inst_worklist;
    std::vector<std::string> nominal_worklist;
    std::unordered_set<const Constant*> seen_constants;
    std::unordered_set<std::string> seen_nominals;
    std::unordered_set<std::string> seen_inst_keys;

    auto mark_fn = [&](const Function* f) {
        if (!f || f->builtin || f->c_abi == Function::CAbi::Extern || !f->generics.empty() ||
            f->instance) {
            return;
        }
        if (reach.reachable_functions.insert(f).second) {
            if (const auto it = fn_unit.find(f); it != fn_unit.end()) {
                reach.unit_live[it->second] = true;
            }
            fn_worklist.push_back(f);
        }
    };

    auto mark_static = [&](const GlobalDeclaration* g) {
        if (!g || !g->is_static) {
            return;
        }
        if (reach.reachable_statics.insert(g).second && g->unit < reach.unit_live.size()) {
            reach.unit_live[g->unit] = true;
        }
    };

    auto mark_nominal_name = [&](const std::string& name) {
        if (!name.empty() && name != "void" && seen_nominals.insert(name).second) {
            nominal_worklist.push_back(name);
        }
    };

    auto mark_type = [&](const Type& root_type) {
        unwrap_type_names(root_type, [&](const Type& t) {
            if (t.form == Type::Named && !type_mentions_param(t)) {
                mark_nominal_name(t.name.str());
            }
        });
    };

    auto queue_instance = [&](const std::shared_ptr<const InstanceCall>& call, Span span,
                              size_t span_unit) {
        if (!call || !call->generic || call->generic->builtin) {
            return;
        }
        for (const auto& arg : call->args) {
            if (type_mentions_param(arg)) {
                return;
            }
        }
        const std::string link = instance_link_name(call->generic->link_name, call->args);
        if (seen_inst_keys.insert(link).second) {
            inst_worklist.push_back({call, span, span_unit});
        }
    };

    std::function<void(const Expr&)> walk_expr_node;
    std::function<void(const Constant*)> mark_constant = [&](const Constant* c) {
        if (!c || !seen_constants.insert(c).second) {
            return;
        }
        mark_type(c->type);
        if (c->expr) {
            walk_reach_expr(
                *c->expr, walk_expr_node,
                [&](const Stmt& st) { walk_reach_stmt(st, walk_expr_node, mark_type); },
                mark_type);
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

    size_t active_unit = 0;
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
            walk_reach_stmt(*f.body, walk_expr_node, mark_type);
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
            const auto u_it = fn_unit.find(f);
            if (u_it == fn_unit.end()) {
                continue;
            }
            const size_t unit_idx = u_it->second;
            const Function* walked = f;
            if (!f->summary_skipped && f->body && contains_const_for_stmt(*f->body) &&
                expander.expand_concrete) {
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
            const std::string name = std::move(nominal_worklist.back());
            nominal_worklist.pop_back();
            if (program.structures) {
                if (const auto s_it = program.structures->find(name);
                    s_it != program.structures->end()) {
                    const Structure* s = s_it->second;
                    if (s->destructor) {
                        mark_fn(s->destructor);
                    }
                    if (s->instance_of && s->instance_of->destructor && !s->poisoned &&
                        std::ranges::none_of(s->instance_args, type_mentions_param)) {
                        if (reach.reachable_generic_destructors.insert(name).second) {
                            auto call = std::make_shared<InstanceCall>();
                            call->generic = s->instance_of->destructor;
                            call->args = s->instance_args;
                            const size_t u = fn_unit.at(call->generic);
                            queue_instance(call, call->generic->span, u);
                        }
                    }
                    if (s->closure) {
                        if (s->closure->generics.empty()) {
                            mark_fn(s->closure);
                        } else if (s->instance_of && s->instance_of->closure &&
                                   std::ranges::none_of(s->instance_args, type_mentions_param)) {
                            auto call = std::make_shared<InstanceCall>();
                            call->generic = s->instance_of->closure;
                            call->args = s->instance_args;
                            const size_t u = fn_unit.at(call->generic);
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
                        std::ranges::none_of(en->instance_args, type_mentions_param)) {
                        if (reach.reachable_generic_destructors.insert(name).second) {
                            auto call = std::make_shared<InstanceCall>();
                            call->generic = en->instance_of->destructor;
                            call->args = en->instance_args;
                            const size_t u = fn_unit.at(call->generic);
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
