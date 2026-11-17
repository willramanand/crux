#include "lowering/backend.hpp"

#include <algorithm>
#include <iomanip>

namespace coval::lowering {
std::string number(Wide n) {
    if (n == 0) {
        return "0";
    }
    bool negative = n < 0;
    if (negative) {
        n = -n;
    }
    std::string out;
    while (n) {
        out += static_cast<char>('0' + n % 10);
        n /= 10;
    }
    if (negative) {
        out += '-';
    }
    std::reverse(out.begin(), out.end());
    return out;
}
std::string slot(int id) {
    return "%s" + std::to_string(id);
}
std::string llvm_bytes(const std::string& bytes) {
    std::ostringstream out;
    for (char raw : bytes) {
        out << '\\' << std::hex << std::setw(2) << std::setfill('0')
            << static_cast<unsigned>(static_cast<unsigned char>(raw));
    }
    out << "\\00";
    return out.str();
}
void Backend::open_function(const std::string& name, IrType result) {
    fn.open(name, result);
}
void Backend::close_function() {
    fn.close();
}
std::string Backend::temp() {
    return fn.temp();
}
std::string Backend::label() {
    return fn.label();
}
void Backend::line(const std::string& text) {
    fn.line(text);
}
void Backend::begin(const std::string& name) {
    fn.begin(name);
}
void Backend::jump(const std::string& target) {
    fn.jump(target);
}
std::string Backend::instruction(const std::string& text) {
    return fn.instruction(text);
}
Addr Backend::bridge(const std::string& pointer, const Type& type) {
    return {pointer, ir(type), pointer};
}
void Backend::guard(const std::string& failure, const std::string& category, Span span) {
    auto [ln, col] = source->position(span.start);
    std::string message = category + ": runtime safety check failed";
    auto text = module.global(
        "@.msg" + std::to_string(message_id++), "private unnamed_addr constant",
        types.array(message.size() + 1, types.i8()), "c\"" + llvm_bytes(message) + "\"");
    fn.guard({types.i1(), failure}, text, source_global, ln, col);
}
void Backend::copy(const std::string& dest, const std::string& from, const Type& type) {
    fn.memcpy(bridge(dest, type), bridge(from, type));
}
// Copies one value of `type` between two slots, whichever representation it has.
void Backend::transfer(const std::string& dest, const std::string& from, const Type& type) {
    if (memory(type)) {
        copy(dest, from, type);
    } else {
        auto value = fn.load(bridge(from, type));
        fn.store(value, bridge(dest, type));
    }
}
// Pointer to field `index` of the aggregate at `base`, then to `inner` within it if given.
std::string Backend::member(const Type& type, const std::string& base, size_t index,
                            std::optional<size_t> inner) {
    return fn.field(bridge(base, type), index, inner).ptr;
}
void Backend::zero(const std::string& dest, const Type& type) {
    fn.memset0(bridge(dest, type));
}
// An entry-block slot for an rvalue that has no owned temporary: a spare slot of the same type
// when one is free, so -O0 frames do not grow with every call site.
Addr Backend::spare_slot(IrType type) {
    auto& spare = spare_scratch[type.text()];
    if (spare.empty()) {
        return fn.stack_slot("%agg" + std::to_string(scratch_id++), type);
    }
    auto slot = fn.stack_slot(spare.back(), type);
    spare.pop_back();
    return slot;
}
std::string Backend::scratch(const Type& type) {
    auto slot = spare_slot(ir(type));
    taken_scratch.emplace_back(slot.pointee.text(), slot.ptr);
    return slot.ptr;
}
void Backend::release_scratch(size_t mark) {
    for (size_t i = mark; i < taken_scratch.size(); ++i) {
        spare_scratch[taken_scratch[i].first].push_back(std::move(taken_scratch[i].second));
    }
    taken_scratch.resize(mark);
}
Addr Backend::statement_slot(const Type& type) {
    auto slot = spare_slot(ir(type));
    statement_slots.push_back(slot);
    return slot;
}
void Backend::release_statement_slots(size_t mark) {
    for (size_t i = mark; i < statement_slots.size(); ++i) {
        const auto& slot = statement_slots[i];
        // Every drop that reads the slot, or a pointer into it, must already be emitted on every
        // path out.
        auto holds = [&](const ResourceSlot& resource) {
            return resource.pointer.root == slot.root;
        };
        bool held = std::any_of(pending_temporaries.begin(), pending_temporaries.end(), holds);
        for (const auto& scope : scopes) {
            for (const auto& action : scope) {
                held = held || (!action.deferred && holds(action.resource));
            }
        }
        if (held) {
            throw std::logic_error("internal error: statement slot released with a pending drop");
        }
        spare_scratch[slot.pointee.text()].push_back(slot.ptr);
    }
    statement_slots.resize(mark);
}
const Addr& Backend::place(int symbol) const {
    auto found = locals.find(symbol);
    if (found == locals.end() || found->second.slot.ptr.empty()) {
        throw std::logic_error("internal error: local " + std::to_string(symbol) + " has no slot");
    }
    return found->second.slot;
}
} // namespace coval::lowering
