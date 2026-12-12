#pragma once

#include "crux.hpp"
#include "diagnostic_render.hpp"

#include <algorithm>
#include <deque>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace crux::borrow_results {
// A call can transfer a duty through storage or a projected type. Keep
// the declaration, not just its name, until all workers have joined.
struct Edge {
    const GenericParam* callee;
    Function* caller;
    const Expr* call;
};
using Edges = std::vector<Edge>;

struct Slot {
    GenericParam* owner;
    std::string member;

    bool require(const Function* target = nullptr, size_t parameter = 0,
                 const Type* wrapper = nullptr) const {
        if (member.empty()) {
            return !std::exchange(owner->requires_result_free, true);
        }
        auto& members = owner->result_members;
        ResultMember requirement{member, target, parameter};
        if (wrapper) {
            requirement.wrapper = *wrapper;
        }
        if (std::ranges::find(members, requirement) != members.end()) {
            return false;
        }
        members.push_back(std::move(requirement));
        return true;
    }
};

// Intern both T and T.Item in a function-local table. Borrow facts
// refer to these slots by index, including at a nested early exit.
class Storage {
  protected:
    const Program& program;
    Function& function;
    void (*charge)(uint64_t);
    using Slots = std::vector<size_t>;
    mutable std::unordered_map<std::string, Slots> cache;
    mutable std::vector<Slot> declarations;

    // Follow only storage. An optional or owner carries its payload. A
    // callback signature and a raw pointer do not. Named types contribute
    // fields, including captures, never phantom arguments.
    static const Type& payload(const Type& type) {
        const auto* t = &type;
        while (t->form == Type::Optional || t->form == Type::Owner) {
            t = t->element.get();
        }
        return *t;
    }
    void fields(const Type& t, std::vector<const Type*>& work) const {
        const auto append = [&](const auto& members) {
            charge(members.size());
            for (const auto& field : members) {
                work.push_back(&field.type);
            }
        };
        if (t.traits->enumeration) {
            for (const auto& v : program.enumerations->at(t.name)->variants) {
                append(v.fields);
            }
        } else {
            append(program.structures->at(t.name)->fields);
        }
    }
    static bool open_named(const Type& t) {
        return t.form == Type::Named && t.traits && t.traits->parametric;
    }
    const Slots& slots(const Type& type) const {
        static const Slots empty;
        if (declarations.empty()) {
            return empty;
        }
        const Type& root = payload(type);
        if (root.form != Type::Parameter && !open_named(root)) {
            return empty;
        }
        // A name on a parameter is local to its declaration, even when
        // multiple functions use the same spelling.
        if (root.form == Type::Parameter) {
            const auto& name = root.name.str();
            if (const auto found = cache.find(name); found != cache.end()) {
                if (found->second.size() != 1) {
                    return empty;
                }
                const auto& slot = declarations[found->second.front()];
                return slot.owner->type.parameter_scope == root.parameter_scope ? found->second
                                                                                : empty;
            }
            const auto parts = projection_parts(root);
            if (!parts) {
                return empty;
            }
            const auto base = cache.find(parts->first);
            if (base == cache.end() || base->second.size() != 1) {
                return empty;
            }
            auto* owner = declarations[base->second.front()].owner;
            if (owner->type.parameter_scope != root.parameter_scope) {
                return empty;
            }
            const auto index = declarations.size();
            declarations.push_back({owner, parts->second});
            return cache.emplace(name, Slots{index}).first->second;
        }
        auto [entry, added] = cache.try_emplace(root.name.str());
        auto& result = entry->second;
        if (!added) {
            return result;
        }
        std::vector<const Type*> work{&root};
        std::unordered_set<std::string_view> seen;
        while (!work.empty()) {
            const Type& t = payload(*work.back());
            work.pop_back();
            charge(1);
            if (t.form == Type::Parameter) {
                for (size_t slot : slots(t)) {
                    result.push_back(slot);
                }
            } else if (open_named(t) && seen.insert(t.name.str()).second) {
                fields(t, work);
            }
        }
        std::ranges::sort(result);
        result.erase(std::unique(result.begin(), result.end()), result.end());
        return result;
    }

  public:
    Storage(const Program& program, Function& function, bool enabled, void (*charge)(uint64_t))
        : program(program), function(function), charge(charge) {
        if (enabled) {
            for (auto& p : function.generics) {
                cache.emplace(p.name, Slots{declarations.size()});
                declarations.push_back({&p, {}});
            }
        }
    }
    template <typename Visit> void each(const Type& type, Visit visit) const {
        for (size_t i : slots(type)) {
            visit(declarations[i]);
        }
    }
};

// Publish only complete ownership walks, never a partial sparse attempt.
class Body : private Storage {
    Edges* output;
    std::unordered_set<std::string_view> storage_seen;
    std::vector<bool> required;
    std::unordered_set<const Expr*> seen_sites;
    Edges edges;

  public:
    Body(const Program& program, Function& function, Edges* output, void (*charge)(uint64_t))
        : Storage(program, function, output != nullptr, charge), output(output) {}
    bool tracks(const Type& type) const {
        return type.contains_obligation() || !slots(type).empty();
    }
    bool may_store_result(const Type& type) const {
        return type.contains_result() || !slots(type).empty();
    }
    // Arrays cannot contain a result even if their owner is later moved
    // or discarded. Check open layouts where the concrete rule is opaque.
    void storage(const Type& type) {
        if (!output || function.generics.empty() || (!type.element && !open_named(type))) {
            return;
        }
        std::vector<const Type*> work{&type};
        while (!work.empty()) {
            const auto& t = *work.back();
            work.pop_back();
            charge(1);
            if ((t.element || open_named(t)) && !storage_seen.insert(t.name.str()).second) {
                continue;
            }
            if (t.form == Type::Array) {
                abandon(*t.element);
            }
            if (t.element) {
                work.push_back(t.element.get());
            }
            if (t.error) {
                work.push_back(t.error.get());
            }
            if (open_named(t)) {
                fields(t, work);
            }
        }
    }
    template <class Set> void hold(const Type& type, Set& held) const {
        for (const size_t i : slots(type)) {
            held.insert(static_cast<int>(i));
        }
    }
    void abandon(size_t slot) {
        if (slot >= required.size()) {
            required.resize(declarations.size());
        }
        required[slot] = true;
    }
    void abandon(const Type& type) {
        for (const size_t i : slots(type)) {
            abandon(i);
        }
    }
    // A by-value pattern handles a result's tag. Its ignored payloads
    // still need the same checks as explicit concrete patterns. Do this
    // once per match, including variants absent on the current flow path.
    void match(const Expr& e) {
        const auto& type = e.args[0]->type;
        if (!output || function.generics.empty() ||
            (type.form != Type::Result && !open_named(type)) || !seen_sites.insert(&e).second) {
            return;
        }
        const auto* enumeration =
            type.traits && type.traits->enumeration ? program.enumerations->at(type.name) : nullptr;
        std::unordered_set<size_t> covered;
        for (const auto& arm : e.arms) {
            charge(1);
            if (arm->wildcard) {
                if (!enumeration) {
                    abandon(type);
                    return;
                }
                for (size_t i = 0; i < enumeration->variants.size(); ++i) {
                    charge(1);
                    if (!covered.contains(i)) {
                        for (const auto& field : enumeration->variants[i].fields) {
                            charge(1);
                            abandon(field.type);
                        }
                    }
                }
                // Even a guarded catch-all may drop any remaining payload.
                return;
            }
            // For nested and structural patterns the checker already
            // records every ignored parametric field for cleanup.
            for (const auto& drop : arm->drop_paths) {
                charge(1);
                abandon(drop.second);
            }
            if (!enumeration) {
                continue;
            }
            if (!arm->guard && arm->field_tests.empty()) {
                covered.insert(arm->variant_index);
            }
            if (!arm->payload_patterns.empty()) {
                continue;
            }
            // Simple variant patterns carry only their named fields.
            // A negative symbol denotes an explicit underscore.
            const auto& fields = enumeration->variants[arm->variant_index].fields;
            charge(arm->symbols.size() + fields.size());
            std::vector<bool> bound(fields.size());
            for (size_t i = 0; i < arm->symbols.size(); ++i) {
                if (arm->symbols[i] >= 0) {
                    bound[arm->field_indices[i]] = true;
                }
            }
            for (size_t i = 0; i < fields.size(); ++i) {
                if (!bound[i]) {
                    abandon(fields[i].type);
                }
            }
        }
    }
    void call(const Expr& e) {
        if (!output || !e.instance_call || !e.instance_call->generic) {
            return;
        }
        const auto& call = *e.instance_call;
        if (seen_sites.contains(&e)) {
            return;
        }
        const auto& params = call.generic->generics;
        for (size_t i = 0; i < params.size() && i < call.args.size(); ++i) {
            const auto& arg = call.args[i];
            storage(arg);
            // An empty reader can return a result from I.Item.
            if (may_store_result(arg) ||
                std::ranges::any_of(params[i].interfaces, [](const auto& bound) {
                    return bound.second && !bound.second->types.empty();
                })) {
                seen_sites.insert(&e);
                charge(1);
                edges.push_back({&params[i], &function, &e});
            }
        }
    }
    void publish() {
        if (!output) {
            return;
        }
        for (auto& p : function.generics) {
            p.requires_result_free = false;
            p.result_members.clear();
        }
        for (size_t i = 0; i < required.size(); ++i) {
            if (required[i]) {
                declarations[i].require();
            }
        }
        output->insert(output->end(), edges.begin(), edges.end());
    }
};

// Calling get directly on a T.Inner, or projecting a wrapper's Item,
// can produce a single leaf named T.Inner.Item. Each step belongs to
// a different interface. Carry an open suffix to the next caller.
inline std::optional<Type> resolve_member(const Program& program, const GenericParam& owner,
                                          Type actual, std::string_view path,
                                          void (*charge)(uint64_t)) {
    const GenericParam* bound = &owner;
    while (!path.empty()) {
        if (actual.form == Type::Parameter) {
            return projection_type(actual, std::string(path));
        }
        const auto dot = path.find('.');
        const std::string member(path.substr(0, dot));
        actual = project_associated(program, *bound, actual, projection_type(owner.type, member));
        if (dot == std::string_view::npos) {
            break;
        }
        path.remove_prefix(dot + 1);
        const GenericParam* next = nullptr;
        for (const auto& [_, interface] : bound->interfaces) {
            if (!interface) {
                continue;
            }
            charge(1 + interface->types.size());
            for (const auto& type : interface->types) {
                if (type.name == member && !type.bound.empty()) {
                    next = &type.bound.front();
                    break;
                }
            }
            if (next) {
                break;
            }
        }
        if (!next) {
            return std::nullopt;
        }
        bound = next;
    }
    return actual;
}

// A recursive call can pass Wrap<I.Inner> instead of I.Inner itself.
// Retain the wrapper on the edge for the projection that supplied the
// member. Other arguments retain their own storage and projection checks.
inline const Type* wrapped_projection(const Program& program, const Type& wrapper,
                                      const Type& member, void (*charge)(uint64_t)) {
    if (wrapper.form != Type::Named || !wrapper.traits || !wrapper.traits->parametric) {
        return nullptr;
    }
    const auto& args = wrapper.traits->enumeration
                           ? program.enumerations->at(wrapper.name)->instance_args
                           : program.structures->at(wrapper.name)->instance_args;
    charge(1 + args.size());
    const Type* single = nullptr;
    bool independent = false;
    for (const auto& arg : args) {
        if (arg.form == Type::Named && (!arg.traits || !arg.traits->parametric)) {
            continue;
        }
        if (!projection_parts(arg)) {
            independent = true;
            continue;
        }
        if (member.form == Type::Parameter && arg.parameter_scope == member.parameter_scope &&
            (member == arg || member.name.str().starts_with(arg.name.str() + "."))) {
            return &arg;
        }
        if (single && (*single != arg || single->parameter_scope != arg.parameter_scope)) {
            independent = true;
        }
        single = &arg;
    }
    // With only one open slot the whole wrapper, including a concrete
    // override of its Item type, travels through that slot.
    return independent ? nullptr : single;
}

// A call through T.Inner can turn I.Item into T.Inner.Item. Keep the
// forwarding edge instead of concatenating an unbounded path for recursive
// calls. Each concrete use follows that edge once per distinct receiver.
// Projection may specialize a named type, so run after workers have joined.
inline void validate(Program& program, const std::vector<Edges>& units, void (*charge)(uint64_t)) {
    struct Use {
        const Edge* root;
        const Function* target;
        size_t parameter;
        Type argument;
        std::string prefix;
        size_t depth;
        const GenericParam& owner() const {
            return target->generics[parameter];
        }
    };
    std::deque<Use> uses;
    std::unordered_map<const GenericParam*, std::vector<const Use*>> callers;
    std::deque<std::pair<const Use*, ResultMember>> work;
    const auto add_use = [&](Use entry) {
        const auto& use = uses.emplace_back(std::move(entry));
        const auto& owner = use.owner();
        charge(1 + owner.result_members.size());
        callers[&owner].push_back(&use);
        if (owner.requires_result_free) {
            work.emplace_back(&use, ResultMember{});
        }
        for (const auto& member : owner.result_members) {
            work.emplace_back(&use, member);
        }
    };
    for (const auto& edges : units) {
        for (const auto& edge : edges) {
            const auto& call = *edge.call->instance_call;
            const auto index = static_cast<size_t>(edge.callee - call.generic->generics.data());
            add_use({&edge, call.generic, index, call.args[index], {}, 0});
        }
    }
    std::unordered_map<Function*, Storage> bindings;
    std::unordered_map<const Edge*, std::pair<std::string, Type>> failures;
    std::unordered_set<const Edge*> excessive;
    std::unordered_set<const Edge*> unresolved;
    std::set<std::tuple<const Edge*, const GenericParam*, std::string, std::string>> visited;
    while (!work.empty()) {
        auto [use, requirement] = std::move(work.front());
        work.pop_front();
        charge(1 + requirement.name.size());
        const auto* edge = use->root;
        const auto propagate = [&](const Type& type, const Function* target, size_t parameter,
                                   const Type* wrapper = nullptr) {
            if (edge->caller->generics.empty()) {
                return;
            }
            auto& storage = bindings.try_emplace(edge->caller, program, *edge->caller, true, charge)
                                .first->second;
            storage.each(type, [&](const Slot& slot) {
                charge(1 + slot.owner->result_members.size());
                if (slot.require(target, parameter, wrapper)) {
                    charge(callers[slot.owner].size());
                    for (const auto* incoming : callers[slot.owner]) {
                        work.emplace_back(incoming, slot.member.empty()
                                                        ? ResultMember{}
                                                        : slot.owner->result_members.back());
                    }
                }
            });
        };
        if (std::ranges::count(requirement.name, '.') >= 256) {
            excessive.insert(edge);
            continue;
        }
        if (!requirement.name.empty()) {
            if (projection_parts(use->argument)) {
                propagate(use->argument, use->target, use->parameter);
                continue;
            }
        }
        const auto& owner = use->owner();
        auto resolved = resolve_member(program, owner, use->argument, requirement.name, charge);
        if (!resolved) {
            unresolved.insert(edge);
            continue;
        }
        if (!requirement.name.empty()) {
            if (const auto* inner = wrapped_projection(program, use->argument, *resolved, charge)) {
                propagate(*inner, use->target, use->parameter, &use->argument);
                continue;
            }
        }
        if (requirement.wrapper) {
            const auto name = owner.name + "." + requirement.name;
            *resolved = substitute_instance_type(program, *requirement.wrapper, [&](const Type& t) {
                return t.form == Type::Parameter &&
                               t.parameter_scope == owner.type.parameter_scope && t.name == name
                           ? *resolved
                           : t;
            });
        }
        const auto& actual = *resolved;
        const auto path = use->prefix.empty() || requirement.name.empty()
                              ? use->prefix + requirement.name
                              : use->prefix + "." + requirement.name;
        if (requirement.target) {
            const auto* next = &requirement.target->generics[requirement.parameter];
            charge(actual.name.str().size() + path.size());
            if (visited.emplace(edge, next, actual.name.str(), actual.parameter_scope.str())
                    .second) {
                // As with generic instances, bound a recurrence that grows a
                // fresh receiver on every step even with work metering off.
                if (use->depth >= 256) {
                    excessive.insert(edge);
                    continue;
                }
                add_use({edge, requirement.target, requirement.parameter, actual, path,
                         use->depth + 1});
            }
        } else if (actual.contains_result()) {
            failures.try_emplace(edge, path, actual);
        } else {
            propagate(actual, nullptr, 0);
        }
    }
    for (const size_t u : program.order) {
        auto& source = *program.units[u]->source;
        const Expr* last = nullptr;
        for (const auto& edge : units[u]) {
            const auto failure = failures.find(&edge);
            if (edge.call == last || (failure == failures.end() && !excessive.contains(&edge) &&
                                      !unresolved.contains(&edge))) {
                continue;
            }
            last = edge.call;
            recover(source, [&] {
                if (failure == failures.end() && unresolved.contains(&edge)) {
                    source.fail("E0301", "cannot resolve the bound of a projected result",
                                edge.call->span);
                }
                if (failure == failures.end()) {
                    source.fail("E0002", "generic result obligations exceed 256 projected calls",
                                edge.call->span);
                }
                const auto& fn = *edge.call->instance_call->generic;
                const auto& [member, actual] = failure->second;
                const auto name = edge.callee->name + (member.empty() ? "" : "." + member);
                source.fail("E0301",
                            "call to '" + fn.name + "' may leave a result in '" + name + "' (" +
                                display_diagnostic_type(program, actual) +
                                ") unhandled. Handle, return or explicitly discard the result",
                            edge.call->span);
            });
        }
    }
}
} // namespace crux::borrow_results
