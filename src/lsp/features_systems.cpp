// Systems hover blocks (R3d.4, D262). Read-only over the checked program: layouts come from the
// checker's nominal_layouts memo, so offsets here are the ones lowering uses.
#include "systems.hpp"

#include <array>
#include <charconv>

namespace crux::lsp {
namespace {
std::string wide_text(Wide value) {
    const bool negative = value < 0;
    auto magnitude = static_cast<unsigned __int128>(value);
    if (negative) {
        magnitude = ~magnitude + 1;
    }
    std::string digits;
    do {
        digits.insert(digits.begin(), static_cast<char>('0' + static_cast<int>(magnitude % 10)));
        magnitude /= 10;
    } while (magnitude != 0);
    return negative ? "-" + digits : digits;
}
std::string hex_text(Wide value) {
    auto magnitude = static_cast<unsigned __int128>(value);
    std::string digits;
    do {
        digits.insert(digits.begin(), "0123456789abcdef"[static_cast<int>(magnitude % 16)]);
        magnitude /= 16;
    } while (magnitude != 0);
    return "0x" + digits;
}
std::string floating_text(double value) {
    std::array<char, 40> buffer{};
    const auto done = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
    return std::string(buffer.data(), done.ptr);
}
const Unit* unit_at(const Program& program, const std::string& path) {
    for (const auto& unit : program.units) {
        if (unit->source && unit->source->path == path) {
            return unit.get();
        }
    }
    return nullptr;
}
bool holds(Span outer, Span inner) {
    return outer.start <= inner.start && inner.end <= outer.end;
}
std::string plural(uint64_t bytes) {
    return std::to_string(bytes) + (bytes == 1 ? " byte" : " bytes");
}
// The checker's nominal layout of `module.name`, when it has one inside the storage limit.
std::optional<StorageLayout> nominal(const Program& program, const std::string& module,
                                     const std::string& name) {
    if (!program.nominal_layouts) {
        return std::nullopt;
    }
    const auto found = program.nominal_layouts->find(module + "." + name);
    if (found == program.nominal_layouts->end() || found->second.size > storage_limit) {
        return std::nullopt;
    }
    return found->second;
}
std::string conditions(const std::vector<TargetPredicate>& list, const std::string& target) {
    if (list.empty()) {
        return {};
    }
    std::string text;
    for (const auto& condition : list) {
        text += std::string(text.empty() ? "`" : " + `") + annotation_text(condition) + "`";
    }
    return text + ": active for target '" + target + "'";
}
std::string structure_layout(const Program& program, const Structure& structure,
                             StorageLayout total, const std::string& target) {
    std::string out = "size " + std::to_string(total.size) + ", align " +
                      std::to_string(total.align) + " (" + target + ")";
    uint64_t end = 0;
    for (const auto& field : structure.fields) {
        StorageLayout part;
        try {
            part = storage_layout(program, field.type);
        } catch (const std::exception&) {
            return out; // a field whose type has no layout (unchecked): totals only
        }
        const auto align = std::max<uint64_t>(part.align, 1);
        const auto at = (end + align - 1) / align * align;
        if (at > end) {
            out += "\n- " + plural(at - end) + " padding at " + std::to_string(end);
        }
        out += "\n- `" + field.name + "`: offset " + std::to_string(at) + ", size " +
               std::to_string(part.size) + ", align " + std::to_string(align);
        end = at + part.size;
    }
    if (total.size > end) {
        out += "\n- " + plural(total.size - end) + " padding at " + std::to_string(end);
    }
    return out;
}
} // namespace
std::string systems_block(const Analysis& analysis, const SymbolReference& found) {
    if (!analysis.program || found.target.empty()) {
        return {};
    }
    const auto& program = *analysis.program;
    const auto* unit = unit_at(program, found.target);
    if (!unit) {
        return {};
    }
    const auto& module = unit->module;
    const auto& target = analysis.target;
    std::string facts, active;
    switch (found.kind) {
    case SymbolReference::Structure:
        for (const auto& structure : module.structures) {
            if (!holds(structure.span, found.declaration)) {
                continue;
            }
            active = conditions(structure.target_conditions, target);
            if (structure.poisoned || structure.placeholder) {
                break;
            }
            if (const auto total = nominal(program, structure.module_name, structure.name)) {
                facts = structure_layout(program, structure, *total, target);
            }
            break;
        }
        break;
    case SymbolReference::Enumeration:
        for (const auto& enumeration : module.enumerations) {
            if (!holds(enumeration.span, found.declaration)) {
                continue;
            }
            active = conditions(enumeration.target_conditions, target);
            if (enumeration.poisoned || enumeration.placeholder) {
                break;
            }
            if (const auto total = nominal(program, enumeration.module_name, enumeration.name)) {
                facts = "size " + std::to_string(total->size) + ", align " +
                        std::to_string(total->align) + " (" + target + ")";
            }
            break;
        }
        break;
    case SymbolReference::Constant:
        for (const auto& constant : module.constants) {
            if (!holds(constant.span, found.declaration)) {
                continue;
            }
            active = conditions(constant.target_conditions, target);
            if (constant.poisoned || constant.placeholder || !constant.expr) {
                break;
            }
            const auto& value = *constant.expr;
            if (value.constant) {
                const auto number = *value.constant;
                if (value.type.name == "bool") { // the checked type: an alias of bool too
                    facts = std::string("value ") + (number != 0 ? "true" : "false");
                } else if (value.type.name == "char" && number >= 0 && number <= 0x10ffff) {
                    // c-debt-batch1: a char constant shows its scalar like a char literal.
                    char scalar[16];
                    std::snprintf(scalar, sizeof scalar, "U+%04X", static_cast<unsigned>(number));
                    facts = std::string("value ") + scalar + " (" + wide_text(number) + ")";
                } else {
                    facts = "value " + wide_text(number);
                    if (number >= 10) {
                        facts += " (" + hex_text(number) + ")";
                    }
                }
            } else if (value.floating_constant) {
                facts = "value " + floating_text(*value.floating_constant);
            }
            break;
        }
        break;
    case SymbolReference::Function:
    case SymbolReference::Method:
        for (const auto& function : module.functions) {
            if (holds(function.span, found.declaration)) {
                active = conditions(function.target_conditions, target);
                if (function.inferred_receiver_view.active) {
                    const std::string formatted =
                        format_receiver_view(program, function, function.inferred_receiver_view);
                    if (!formatted.empty()) {
                        facts = "receiver view: `" + formatted + "`";
                    }
                }
                break;
            }
        }
        break;
    case SymbolReference::Alias:
        for (const auto& alias : module.aliases) {
            if (holds(alias.span, found.declaration)) {
                active = conditions(alias.target_conditions, target);
                break;
            }
        }
        break;
    default:
        break;
    }
    if (facts.empty()) {
        return active;
    }
    return active.empty() ? facts : facts + "\n\n" + active;
}
std::string new_allocation(const Analysis& analysis, const SymbolReference& type,
                           std::string_view spelled) {
    if (!analysis.program || type.target.empty() ||
        (type.kind != SymbolReference::Structure && type.kind != SymbolReference::Enumeration)) {
        return {};
    }
    const auto& program = *analysis.program;
    const auto* unit = unit_at(program, type.target);
    if (!unit) {
        return {};
    }
    const auto& module = unit->module;
    const auto allocation = [&](const std::string& module_name, const std::string& name) {
        const auto total = nominal(program, module_name, name);
        return total ? "allocates own " + (spelled.empty() ? name : std::string(spelled)) + " (" +
                           plural(total->size) + ")"
                     : std::string();
    };
    for (const auto& structure : module.structures) {
        if (holds(structure.span, type.declaration)) {
            return allocation(structure.module_name, structure.name);
        }
    }
    for (const auto& enumeration : module.enumerations) {
        if (holds(enumeration.span, type.declaration)) {
            return allocation(enumeration.module_name, enumeration.name);
        }
    }
    return {};
}
} // namespace crux::lsp
