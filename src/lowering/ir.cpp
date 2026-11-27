#include "lowering/backend.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>

namespace crux::lowering {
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
// The pooled slots are allocas of the function that closes: none may reach the next function (a
// Sink that builds LLVM values would hand it another function's alloca).
void Backend::close_function() {
    fn.close();
    debug_position = {0, 0};
    spare_scratch.clear();
    taken_scratch.clear();
    statement_slots.clear();
}
std::string Backend::label() {
    return fn.label();
}
void Backend::begin(const std::string& name) {
    fn.begin(name);
}
void Backend::jump(const std::string& target) {
    fn.jump(target);
}
// The fixed text of each runtime check category (P0005 lives in the runtime allocator).
static const char* panic_text(const std::string& category) {
    static const std::map<std::string, const char*> texts{
        {"P0001", "integer overflow"},
        {"P0002", "division by zero"},
        {"P0003", "shift count out of range"},
        {"P0004", "conversion out of range"},
        {"P0006", "index out of bounds"},
        {"P0008.alignment", "unsafe precondition violated: alignment"},
        {"P0008.zero", "unsafe precondition violated: zero address"},
        {"P0008.overflow", "unsafe precondition violated: address overflow"},
        {"P0008.overlap", "unsafe precondition violated: overlap"},
        {"P0008.slice", "unsafe precondition violated: slice length"},
        {"P0010", "allocation alignment is not a power of two"},
        {"P0011.clamp", "invalid argument: clamp needs lo <= hi, neither NaN"},
        {"P0012", "async operation polled after it completed"},
    };
    auto found = texts.find(category);
    if (found == texts.end()) {
        throw std::logic_error("internal error: unknown panic category " + category);
    }
    return found->second;
}
std::pair<size_t, size_t> Backend::locate_at(size_t at) {
    const auto saved = debug_position;
    if (debug() && inlining == 0) {
        locate(source->position(at));
    }
    return saved;
}
void Backend::locate(std::pair<size_t, size_t> position) {
    if (!debug() || position == debug_position || position.first == 0) {
        return;
    }
    debug_position = position;
    sink.location(position.first, position.second);
}
void Backend::guard(const Value& failure, const std::string& category, Span span) {
    auto [ln, col] = source->position(span.start);
    // The check and its crux_panic call carry the failing site (H1.1).
    const DebugRestore at(*this, span.start);
    auto found = panic_messages.find(category);
    if (found == panic_messages.end()) {
        // `P0008.alignment` -> "P0008: unsafe precondition violated: alignment".
        const std::string message = category.substr(0, 5) + ": " + panic_text(category);
        auto global =
            module.global("@.panic." + category, "private unnamed_addr constant",
                          types.array(message.size() + 1, types.i8()), Init::bytes(message));
        found = panic_messages.emplace(category, global).first;
    }
    fn.guard(failure, found->second, source_global, ln, col);
}
void Backend::bit_range(const Value& value, const Addr& dest, Span span) {
    if (dest.bit_width == 0 || dest.bit_width >= value.type->bits) {
        return;
    }
    // Fits iff narrowing to the width and widening back (sign by field) is the identity.
    const auto narrow = fn.cast(CastOp::Trunc, value, types.integer(dest.bit_width));
    const auto back = fn.cast(dest.bit_signed ? CastOp::Sext : CastOp::Zext, narrow, value.type);
    guard(fn.icmp(Pred::Ne, back, value), "P0004", span);
}
void Backend::aligned(const Value& pointer, const Type& pointee, Span span) {
    if (!options.unsafe_checks || pointee.name == "void") {
        return;
    }
    const auto align = types.alignment(ir(pointee));
    if (align <= 1) {
        return; // always aligned (u8, ZST, packed): no IR
    }
    // `ptrtoaddr & (align - 1) != 0` (raw-memory.md Unsafe checks).
    const auto i64 = types.i64();
    const auto address = fn.cast(CastOp::PtrToAddr, pointer, i64);
    const auto low = fn.binary(BinOp::And, address, fn.integer(i64, std::to_string(align - 1)));
    guard(fn.icmp(Pred::Ne, low, fn.integer(i64, "0")), "P0008.alignment", span);
}
void Backend::nonzero(const Value& pointer, Span span) {
    if (!options.unsafe_checks) {
        return;
    }
    const auto i64 = types.i64();
    const auto address = fn.cast(CastOp::PtrToAddr, pointer, i64);
    guard(fn.icmp(Pred::Eq, address, fn.integer(i64, "0")), "P0008.zero", span);
}
// H2.4b (D686): `add` / `sub` (unsigned count) and `offset` (signed count) of `size`-byte
// elements. Unsigned: `n > isize::MAX / size` (byte count beyond isize::MAX, which also
// covers the multiply) or `uadd/usub.with.overflow(addr, n * size)`. Signed:
// `smul.with.overflow(n, size)` or the address wraps (`addr + bytes < addr` xor bytes < 0).
// A ZST pointee never moves: no IR.
void Backend::offset_checked(const Value& base, IrType element, const Value& count,
                             const std::string& op, Span span) {
    const auto size = types.alloc_size(element);
    if (!options.unsafe_checks || size == 0) {
        return;
    }
    const auto i64 = types.i64();
    const auto address = fn.cast(CastOp::PtrToAddr, base, i64);
    const auto width = fn.integer(i64, std::to_string(size));
    if (op == "offset") {
        const auto product = fn.overflow(Overflow::SMul, count, width);
        const auto bytes = fn.extract(product, 0);
        const auto wrapped = fn.binary(BinOp::Add, address, bytes);
        const auto below = fn.icmp(Pred::Ult, wrapped, address);
        const auto negative = fn.icmp(Pred::Slt, bytes, fn.integer(i64, "0"));
        const auto wraps = fn.binary(BinOp::Xor, below, negative);
        guard(fn.binary(BinOp::Or, fn.extract(product, 1), wraps), "P0008.overflow", span);
        return;
    }
    const auto limit = std::numeric_limits<int64_t>::max() / static_cast<int64_t>(size);
    const auto huge = fn.icmp(Pred::Ugt, count, fn.integer(i64, std::to_string(limit)));
    const auto bytes = fn.binary(BinOp::Mul, count, width);
    const auto moved = fn.overflow(op == "sub" ? Overflow::USub : Overflow::UAdd, address, bytes);
    guard(fn.binary(BinOp::Or, huge, fn.extract(moved, 1)), "P0008.overflow", span);
}
// H2.4b (A13): `copy_nonoverlapping` regions `[src, src + bytes)` and `[dst, dst + bytes)`
// overlap when `|dst - src| < bytes` (both wrapped differences tested, no select).
void Backend::disjoint(const Value& origin, const Value& dest, const Value& bytes, Span span) {
    if (!options.unsafe_checks) {
        return;
    }
    const auto i64 = types.i64();
    const auto from = fn.cast(CastOp::PtrToAddr, origin, i64);
    const auto to = fn.cast(CastOp::PtrToAddr, dest, i64);
    const auto ahead = fn.icmp(Pred::Ult, fn.binary(BinOp::Sub, to, from), bytes);
    const auto behind = fn.icmp(Pred::Ult, fn.binary(BinOp::Sub, from, to), bytes);
    guard(fn.binary(BinOp::Or, ahead, behind), "P0008.overlap", span);
}
// H2.4b (A24, D587): a view of `len` elements spans at most isize::MAX bytes. H2.6 (D688): so do
// `count` elements of a copy / fill; a larger count would wrap `count * size` to a small byte
// count (and defeat the overlap check).
void Backend::byte_span_checked(const Value& count, IrType element, const std::string& category,
                                Span span) {
    const auto size = types.alloc_size(element);
    if (!options.unsafe_checks || size == 0) {
        return;
    }
    const auto i64 = types.i64();
    const auto limit = std::numeric_limits<int64_t>::max() / static_cast<int64_t>(size);
    guard(fn.icmp(Pred::Ugt, count, fn.integer(i64, std::to_string(limit))), category, span);
}
void Backend::copy(const Addr& dest, const Addr& from) {
    fn.memcpy(dest, from);
}
// Copies one value of `type` between two slots, whichever representation it has.
void Backend::transfer(const Addr& dest, const Addr& from, const Type& type) {
    if (memory(type)) {
        copy(dest, from);
    } else {
        auto value = fn.load(from);
        fn.store(value, dest);
    }
}
void Backend::zero(const Addr& dest) {
    fn.memset0(dest);
}
// An entry-block slot for an rvalue that has no owned temporary: a spare slot of the same type
// when one is free, so -O0 frames do not grow with every call site.
Addr Backend::spare_slot(IrType type) {
    auto& spare = spare_scratch[type];
    if (spare.empty()) {
        return fn.stack_slot("%agg" + std::to_string(scratch_id++), type);
    }
    auto slot = spare.back();
    spare.pop_back();
    return slot;
}
Addr Backend::scratch(const Type& type) {
    auto slot = spare_slot(ir(type));
    taken_scratch.push_back(slot);
    return slot;
}
void Backend::release_scratch(size_t mark) {
    for (size_t i = mark; i < taken_scratch.size(); ++i) {
        spare_scratch[taken_scratch[i].pointee].push_back(taken_scratch[i]);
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
        spare_scratch[slot.pointee].push_back(slot);
    }
    statement_slots.resize(mark);
}
const Addr& Backend::place(int symbol) const {
    auto found = locals.find(symbol);
    if (found == locals.end() || !found->second.slot) {
        throw std::logic_error("internal error: local " + std::to_string(symbol) + " has no slot");
    }
    return found->second.slot;
}
} // namespace crux::lowering
