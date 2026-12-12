#pragma once

#include "crux.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace crux {
// A checked type can name a whole path such as U.Middle.Inner. Each
// member comes from the previous member's bound. An open receiver
// carries the remaining path intact to the next substitution.
template <class Project>
std::optional<Type> project_members(const GenericParam& owner, Type actual, std::string_view path,
                                    Project project, void (*charge)(uint64_t) = nullptr) {
    const GenericParam* bound = &owner;
    while (!path.empty()) {
        const auto dot = actual.form == Type::Parameter ? std::string_view::npos : path.find('.');
        const std::string member(path.substr(0, dot));
        actual = project(*bound, actual, member);
        if (dot == std::string_view::npos) {
            break;
        }
        path.remove_prefix(dot + 1);
        const GenericParam* next = nullptr;
        for (const auto& [_, interface] : bound->interfaces) {
            if (!interface) {
                continue;
            }
            if (charge) {
                charge(1 + interface->types.size());
            }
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
} // namespace crux
