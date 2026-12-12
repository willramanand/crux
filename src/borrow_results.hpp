#pragma once

#include "crux.hpp"
#include "diagnostic_render.hpp"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace crux::borrow_results {
// A generic call passes a concrete result (caller == nullptr) or storage
// containing one of the caller's parameters. Declarations are stable until
// the workers join. A cached callee already carries its inferred requirements.
struct Edge {
    const GenericParam* callee;
    GenericParam* caller;
    const Expr* call;
};
using Edges = std::vector<Edge>;

// A single ownership walk infers which parameters would leave a result
// unhandled. Publish only complete walks, never a partial sparse attempt.
class Body {
    const Program& program;
    Function& function;
    Edges* output;
    void (*charge)(uint64_t);
    using Slots = std::vector<size_t>;
    mutable std::unordered_map<std::string_view, Slots> cache;
    std::unordered_set<std::string_view> storage_seen;
    std::vector<bool> required;
    std::unordered_set<const Expr*> seen_sites;
    Edges edges;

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
        if (!output || function.generics.empty()) {
            return empty;
        }
        const Type& root = payload(type);
        if (root.form != Type::Parameter && !open_named(root)) {
            return empty;
        }
        // A name on a parameter is local to its declaration, even when
        // multiple functions use the same spelling.
        if (root.form == Type::Parameter) {
            const auto found = cache.find(root.name.str());
            if (found == cache.end() || found->second.size() != 1) {
                return empty;
            }
            const auto& p = function.generics[found->second.front()];
            return p.name == root.name && p.type.parameter_scope == root.parameter_scope
                       ? found->second
                       : empty;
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
    Body(const Program& program, Function& function, Edges* output, void (*charge)(uint64_t))
        : program(program), function(function), output(output), charge(charge),
          required(output ? function.generics.size() : 0) {
        for (size_t i = 0; i < required.size(); ++i) {
            cache.emplace(function.generics[i].name, Slots{i});
        }
    }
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
        if (function.generics.empty() && std::ranges::none_of(call.args, &Type::contains_result)) {
            return;
        }
        if (!seen_sites.insert(&e).second) {
            return;
        }
        const auto& params = call.generic->generics;
        for (size_t i = 0; i < params.size() && i < call.args.size(); ++i) {
            const auto& arg = call.args[i];
            storage(arg);
            if (arg.contains_result()) {
                charge(1);
                edges.push_back({&params[i], nullptr, &e});
            } else {
                for (const size_t slot : slots(arg)) {
                    charge(1);
                    edges.push_back({&params[i], &function.generics[slot], &e});
                }
            }
        }
    }
    void publish() {
        if (!output) {
            return;
        }
        for (size_t i = 0; i < required.size(); ++i) {
            function.generics[i].requires_result_free = required[i];
        }
        output->insert(output->end(), edges.begin(), edges.end());
    }
};

// Every requirement can change once. A recursive call cycle therefore
// costs at most one visit per edge, regardless of concrete instantiations.
inline void validate(Program& program, const std::vector<Edges>& units) {
    std::unordered_map<const GenericParam*, std::vector<GenericParam*>> callers;
    std::vector<const GenericParam*> work;
    for (const auto& edges : units) {
        for (const auto& edge : edges) {
            if (edge.caller) {
                auto& uses = callers[edge.callee];
                if (uses.empty() && edge.callee->requires_result_free) {
                    work.push_back(edge.callee);
                }
                uses.push_back(edge.caller);
            }
        }
    }
    for (size_t i = 0; i < work.size(); ++i) {
        if (const auto found = callers.find(work[i]); found != callers.end()) {
            for (auto* p : found->second) {
                if (!p->requires_result_free) {
                    p->requires_result_free = true;
                    work.push_back(p);
                }
            }
        }
    }
    for (const size_t u : program.order) {
        auto& source = *program.units[u]->source;
        const Expr* last = nullptr;
        for (const auto& edge : units[u]) {
            if (edge.caller || !edge.callee->requires_result_free || edge.call == last) {
                continue;
            }
            last = edge.call;
            recover(source, [&] {
                const auto& call = *edge.call->instance_call;
                const auto& fn = *call.generic;
                const auto index = static_cast<size_t>(edge.callee - fn.generics.data());
                source.fail("E0301",
                            "call to '" + fn.name + "' may leave a result in '" +
                                edge.callee->name + "' (" +
                                display_diagnostic_type(program, call.args[index]) +
                                ") unhandled. Handle, return or explicitly discard the result",
                            edge.call->span);
            });
        }
    }
}
} // namespace crux::borrow_results
