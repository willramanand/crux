// R6a.1 (spec 14, r6a-os-interop.md): the C calling convention for `extern C fn` /
// `export C fn`. Scalars and raw pointers are one register value each; this file adds the
// target's C extension attributes the way clang spells them (`clang -S -emit-llvm`): x86_64 SysV
// and Apple arm64 callers sign / zero extend 8- and 16-bit integers (`signext` / `zeroext`);
// Win64, AAPCS64 and Windows ARM64 do not. `_Bool` is `zeroext` on every x86_64 target and Apple
// arm64, plain on linux / windows arm64.
// A `c_bool` argument keeps the native `i8 zeroext` form: the same registers as clang's
// `i1 zeroext`, and its low byte is 0 / 1 by C's `_Bool` rule (read as bit 0, D-C2 twin).
// Crux's native ABI (abi.cpp signature) is untouched.
//
// R6a.6 records by value (`c struct` / `c union`) and `i128` / `u128` (CPass per element):
// - Win64 (MSVC x64, clang `WinX86_64ABIInfo`): a record of 1 / 2 / 4 / 8 bytes travels as one
//   `iN` (Coerce: its bytes loaded / stored as the integer, layout-agnostic so packed / bits /
//   aligned records follow H3's storage layout), any other size as a pointer to a caller copy
//   (Indirect, no byval); a result of another size goes through a leading sret pointer.
//   `__int128` parameters are Indirect (16-aligned copy); results come back in XMM0 as
//   `<2 x i64>` (Coerce).
// - SysV x64 (R6a.6b, psABI 3.2.3 as clang `X86_64ABIInfo` lowers it): each eightbyte of a
//   record of at most 16 bytes is classed INTEGER / SSE from the leaves it holds (merge: INTEGER
//   wins, unaligned field or > 16 bytes -> MEMORY), then typed like clang's
//   GetINTEGERTypeAtOffset / GetSSETypeAtOffset (`i64` / `ptr` / a small int with only padding
//   after it / `iN` up to the record's end; `double` / `float` / `<2 x float>`). MEMORY or not
//   enough free registers (6 INTEGER less a sret, 8 SSE) -> a `byval` stack copy, except an
//   eightbyte record once no INTEGER register is left (clang's `iN` on the stack). Results:
//   RAX / RDX / XMM0 / XMM1 as `{ lo, hi }`, MEMORY -> sret. `i128` stays the plain scalar, and
//   a record whose IR shape starts with one travels as that `i128`. A union's shape is its
//   best member plus `[N x i8]` padding, which types the second eightbyte (`i8`).
// - AArch64 (R6a.6c, AAPCS64 as clang `AArch64ABIInfo` lowers it; Apple arm64 and Windows ARM64
//   spell it alike for non-variadic calls): a homogeneous aggregate (HFA / HVA: 1-4 members of
//   one f16 / bf16 / f32 / f64 or 64 / 128-bit Simd base, no padding) travels as `[N x base]`
//   (linux adds `alignstack(8 | 16)`) and comes back as the literal `{ base.. }` (v0-v3). Other
//   records of <= 16 bytes: parameters `i64` / `[2 x i64]` (16-aligned: `i128`, an even x-register
//   pair), results `iN` of the record's bits / `[2 x i64]` / `i128`; only the record's own bytes
//   are read or written (CPass::bytes). Larger records: a pointer to a caller copy (x0-x7 or the
//   stack, no byval) and a result through sret (x8). Register exhaustion is the backend's.
// - Every other target: the checker refuses records by value (E0609).
#include "../layout.hpp" // src/layout.hpp (H3.1b engine), not lowering/layout.hpp
#include "lowering/backend.hpp"
#include "target.hpp"

#include <algorithm>
#include <cassert>
#include <functional>
#include <stdexcept>

namespace crux::lowering {
namespace {
enum class Eight : uint8_t { None, Integer, Sse, Memory };
Eight merge(Eight a, Eight b) {
    if (a == b || b == Eight::None) {
        return a;
    }
    if (a == Eight::None) {
        return b;
    }
    if (a == Eight::Memory || b == Eight::Memory) {
        return Eight::Memory;
    }
    return a == Eight::Integer || b == Eight::Integer ? Eight::Integer : Eight::Sse;
}
uint64_t round_up(uint64_t value, uint64_t align) {
    return (value + align - 1) / align * align;
}
// One scalar of a record at bit `bit` (`bits` wide). `view` = inside the IR shape clang builds
// (a union keeps only its best-aligned, then largest member); a bitfield never types a part.
// `pad` = a byte of the `[N x i8]` tail clang appends to a union's IR shape when its best
// member is shorter than the union: it types a part but holds no user data and no class.
struct Leaf {
    uint64_t bit = 0, bits = 0;
    IrType type;
    bool fp = false, view = true, bitfield = false, pad = false;
};
// LLVM x86_64 datalayout: alloc size / ABI alignment of a coercion part.
uint64_t part_size(IrType type) {
    if (type->kind == IrTypeNode::Int) {
        return type->bits <= 8 ? 1 : type->bits <= 16 ? 2 : type->bits <= 32 ? 4 : 8;
    }
    return type->kind == IrTypeNode::Float ? 4 : 8;
}
} // namespace

CPass Backend::c_pass(const Type& type, bool result, CRegisters* registers, CAggregateRule rule) {
    if (type.null_niche()) {
        // R6a.7 slice 2: the null niche, one pointer register like any C pointer.
        if (registers && !result && registers->integer > 0) {
            --registers->integer;
        }
        CPass out{CPass::Kind::Coerce, types.ptr(), 8};
        out.nullable = true;
        return out;
    }
    if (!memory(type)) {
        if (rule == CAggregateRule::Win64 && type.integer() && type.bits() == 128) {
            if (result) {
                return {CPass::Kind::Coerce, types.vector(2, types.i64()), 16};
            }
            return {CPass::Kind::Indirect, {}, 16};
        }
        return {};
    }
    const auto layout = storage_layout(program, type);
    const uint64_t size = layout.size;
    if (rule == CAggregateRule::SysV) {
        return sysv_pass(type, result, registers);
    }
    if (rule == CAggregateRule::Aapcs64) {
        return aapcs64_pass(type, result);
    }
    if (rule != CAggregateRule::Win64) {
        throw std::logic_error("internal error: C record by value on a target without the rule");
    }
    if (size == 1 || size == 2 || size == 4 || size == 8) {
        return {CPass::Kind::Coerce, types.integer(static_cast<unsigned>(size * 8)), layout.align};
    }
    return {CPass::Kind::Indirect, {}, layout.align};
}
CPass Backend::sysv_pass(const Type& type, bool result, CRegisters* registers) {
    const auto layout = storage_layout(program, type);
    const uint64_t size = layout.size;
    std::vector<Leaf> leaves;
    bool unaligned = false;
    std::function<void(const Type&, uint64_t, bool)> walk = [&](const Type& t, uint64_t at,
                                                                bool view) {
        if (t.form == Type::Array) {
            const auto element = storage_layout(program, *t.element);
            unaligned = unaligned || at % element.align != 0;
            for (uint64_t i = 0; i < t.length; ++i) {
                walk(*t.element, at + i * element.size, view);
            }
            return;
        }
        if (t.pointer() || t.fn_pointer() || t.null_niche()) {
            leaves.push_back({at * 8, 64, types.ptr(), false, view});
            return;
        }
        const Structure* record = nullptr;
        if (t.form == Type::Named && !t.args && program.structures) {
            const auto found = program.structures->find(t.name.str());
            record = found != program.structures->end() ? found->second : nullptr;
        }
        if (record && record->distinct) {
            walk(record->fields.at(0).type, at, view);
            return;
        }
        if (record && record->c_layout) {
            std::vector<StorageLayout> own;
            own.reserve(record->fields.size());
            for (const auto& field : record->fields) {
                own.push_back(layout::field_layout(storage_layout(program, field.type), *record,
                                                   field, *program.target));
            }
            if (record->c_union) {
                // clang's union IR: the member of the largest alignment, then size (first wins).
                size_t best = 0;
                for (size_t i = 1; i < own.size(); ++i) {
                    const auto a = storage_layout(program, record->fields[i].type);
                    const auto b = storage_layout(program, record->fields[best].type);
                    if (a.align > b.align || (a.align == b.align && a.size > b.size)) {
                        best = i;
                    }
                }
                for (size_t i = 0; i < own.size(); ++i) {
                    walk(record->fields[i].type, at, view && i == best);
                }
                const uint64_t whole = storage_layout(program, t).size;
                for (uint64_t byte = own.empty() ? 0 : own[best].size; byte < whole; ++byte) {
                    leaves.push_back({(at + byte) * 8, 8, types.i8(), false, view, false, true});
                }
                return;
            }
            if (layout::has_bitfields(*record)) {
                const auto places = layout::c_struct_places(*record, own, *program.target);
                for (size_t i = 0; i < own.size(); ++i) {
                    const auto& place = places.fields[i];
                    const uint64_t offset = at + place.byte_offset;
                    if (place.bit_width != 0) {
                        leaves.push_back({offset * 8 + place.bit_offset, place.bit_width,
                                          types.integer(static_cast<unsigned>(place.bit_width)),
                                          false, view, true});
                        continue;
                    }
                    unaligned = unaligned ||
                                offset % storage_layout(program, record->fields[i].type).align != 0;
                    walk(record->fields[i].type, offset, view);
                }
                return;
            }
            uint64_t offset = 0;
            for (size_t i = 0; i < own.size(); ++i) {
                offset = round_up(offset, own[i].align);
                const auto natural = storage_layout(program, record->fields[i].type);
                unaligned = unaligned || (at + offset) % natural.align != 0;
                walk(record->fields[i].type, at + offset, view);
                offset += own[i].size;
            }
            return;
        }
        if (t.form == Type::Named && t.floating()) {
            const bool wide = t.bits() == 64;
            leaves.push_back(
                {at * 8, wide ? 64U : 32U, wide ? types.f64() : types.f32(), true, view});
            return;
        }
        if (t.form == Type::Named && t.bits() != 0) {
            const auto bits = static_cast<uint64_t>(storage_layout(program, t).size * 8);
            leaves.push_back(
                {at * 8, bits, types.integer(static_cast<unsigned>(bits)), false, view});
            return;
        }
        // Unreachable: the checker admits only scalars, pointers, arrays, c enums / distinct
        // and c records in a by-value C record (test_sysv_record_leaves_all_classed).
        assert(false && "C record field without a SysV class");
    };
    walk(type, 0, true);
    Eight lo = Eight::None, hi = Eight::None;
    if (size > 16 || unaligned) {
        lo = Eight::Memory;
    } else {
        for (const auto& leaf : leaves) {
            if (leaf.pad) {
                continue;
            }
            const Eight kind = leaf.fp ? Eight::Sse : Eight::Integer;
            for (uint64_t e = leaf.bit / 64; e <= (leaf.bit + leaf.bits - 1) / 64; ++e) {
                (e == 0 ? lo : hi) = merge(e == 0 ? lo : hi, kind);
            }
        }
    }
    const auto no_user_data = [&](uint64_t from, uint64_t to) {
        return std::none_of(leaves.begin(), leaves.end(), [&](const Leaf& leaf) {
            return !leaf.pad && leaf.bit < to && leaf.bit + leaf.bits > from;
        });
    };
    const auto leaf_at = [&](uint64_t bit, bool fp) -> const Leaf* {
        for (const auto& leaf : leaves) {
            if (leaf.view && !leaf.bitfield && leaf.fp == fp && leaf.bit == bit) {
                return &leaf;
            }
        }
        return nullptr;
    };
    const auto integer_part = [&](uint64_t offset) {
        if (const auto* leaf = leaf_at(offset * 8, false)) {
            if (leaf->type == types.ptr() || leaf->type == types.i64()) {
                return leaf->type;
            }
            if ((leaf->bits == 8 || leaf->bits == 16 || leaf->bits == 32) &&
                no_user_data(offset * 8 + leaf->bits, offset * 8 + 64)) {
                return leaf->type;
            }
        }
        return types.integer(static_cast<unsigned>(std::min<uint64_t>(size - offset, 8) * 8));
    };
    const auto sse_part = [&](uint64_t offset) {
        const auto* first = leaf_at(offset * 8, true);
        if (!first || first->type == types.f64()) {
            return types.f64();
        }
        const auto* second = size - offset > 4 ? leaf_at(offset * 8 + 32, true) : nullptr;
        return second && second->type == types.f32() ? types.vector(2, types.f32()) : types.f32();
    };
    // Memory, or not enough registers: clang getIndirectResult (byval; an eightbyte record once
    // no INTEGER register is left travels as `iN` on the stack instead).
    const auto indirect = [&]() -> CPass {
        if (result) {
            if (registers && registers->integer > 0) {
                --registers->integer; // the sret pointer
            }
            return {CPass::Kind::Indirect, {}, layout.align};
        }
        const uint64_t align = std::max<uint64_t>(layout.align, 8);
        if (registers && registers->integer == 0 && align == 8 && size <= 8) {
            return {CPass::Kind::Coerce, types.integer(static_cast<unsigned>(size * 8)),
                    layout.align};
        }
        CPass out{CPass::Kind::Indirect, {}, align};
        out.byval = true;
        return out;
    };
    if (lo == Eight::Memory || hi == Eight::Memory) {
        return indirect();
    }
    // A zero-size record by value is E0609 on every target, and a sized record's first
    // eightbyte holds a leaf or padding bytes (test_sysv_record_leaves_all_classed).
    assert(lo != Eight::None && "SysV record with an empty first eightbyte");
    const unsigned need_int = (lo == Eight::Integer) + (hi == Eight::Integer);
    const unsigned need_sse = (lo == Eight::Sse) + (hi == Eight::Sse);
    if (registers && !result && (registers->integer < need_int || registers->sse < need_sse)) {
        return indirect();
    }
    if (registers && !result) {
        registers->integer -= need_int;
        registers->sse -= need_sse;
    }
    CPass out{CPass::Kind::Coerce, lo == Eight::Integer ? integer_part(0) : sse_part(0),
              layout.align};
    // An `i128` at offset 0 of the IR shape (both eightbytes INTEGER): clang passes the record
    // as that one `i128` (RAX:RDX / two GPRs) instead of the `{ i64, i64 }` pair.
    if (const auto* wide = leaf_at(0, false);
        wide && wide->bits == 128 && lo == Eight::Integer && hi == Eight::Integer) {
        out.coerce = wide->type;
        return out;
    }
    if (hi != Eight::None) {
        out.coerce_hi = hi == Eight::Integer ? integer_part(8) : sse_part(8);
        // GetX86_64ByValArgumentPair: the second part must start at byte 8.
        const uint64_t hi_align = part_size(out.coerce_hi); // = its ABI alignment
        if (round_up(part_size(out.coerce), hi_align) != 8) {
            out.coerce = out.coerce->kind == IrTypeNode::Float ? types.f64() : types.i64();
        }
    }
    return out;
}
std::optional<Backend::Homogeneous> Backend::homogeneous(const Type& type, bool x86) {
    // clang isHomogeneousAggregate: the first base fixes vector-ness and size; every leaf must
    // match both (so f16 + bf16 mix, the base type is the first). Members add up in a struct,
    // take the max in a union, multiply in an array; a record with padding is no aggregate.
    IrType base;
    uint64_t base_size = 0;
    bool base_vector = false;
    std::vector<std::pair<uint64_t, IrType>> slots; // first leaf at each base-sized offset
    std::function<bool(const Type&, uint64_t, uint64_t&)> walk = [&](const Type& t, uint64_t at,
                                                                     uint64_t& members) {
        members = 0;
        if (t.form == Type::Array) {
            const auto element = storage_layout(program, *t.element);
            for (uint64_t i = 0; i < t.length; ++i) {
                uint64_t one = 0;
                if (!walk(*t.element, at + i * element.size, one)) {
                    return false;
                }
                members += one;
            }
            return members > 0;
        }
        if (t.form != Type::Named) {
            return false;
        }
        const Structure* record = nullptr;
        if (!t.args && program.structures) {
            const auto found = program.structures->find(t.name.str());
            record = found != program.structures->end() ? found->second : nullptr;
        }
        if (record && record->distinct) {
            return walk(record->fields.at(0).type, at, members);
        }
        if (record && record->c_layout) {
            if (layout::has_bitfields(*record) || record->fields.empty()) {
                return false;
            }
            uint64_t offset = 0;
            for (const auto& field : record->fields) {
                const auto own = layout::field_layout(storage_layout(program, field.type), *record,
                                                      field, *program.target);
                uint64_t one = 0;
                offset = record->c_union ? 0 : round_up(offset, own.align);
                if (!walk(field.type, at + offset, one)) {
                    return false;
                }
                members = record->c_union ? std::max(members, one) : members + one;
                offset += own.size;
            }
            return base_size * members == storage_layout(program, t).size;
        }
        IrType leaf;
        const bool vector = t.simd();
        const uint64_t bytes = storage_layout(program, t).size;
        if (vector &&
            (x86 ? bytes == 16 || bytes == 32 || bytes == 64 : bytes == 8 || bytes == 16)) {
            leaf = ir(t);
        } else if (!vector && t.floating()) {
            leaf = t.name == "f16"    ? types.f16()
                   : t.name == "bf16" ? types.bf16()
                   : t.name == "f32"  ? types.f32()
                                      : types.f64();
        } else {
            return false;
        }
        if (!base) {
            base = leaf;
            base_size = bytes;
            base_vector = vector;
        } else if (vector != base_vector || bytes != base_size) {
            return false;
        }
        if (std::none_of(slots.begin(), slots.end(),
                         [&](const auto& s) { return s.first == at; })) {
            slots.emplace_back(at, leaf);
        }
        members = 1;
        return true;
    };
    uint64_t members = 0;
    if (!walk(type, 0, members) || members < 1 || members > 4 || slots.size() != members) {
        return std::nullopt;
    }
    std::sort(slots.begin(), slots.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    Homogeneous out{base, members, {}};
    out.fields.reserve(slots.size());
    for (const auto& slot : slots) {
        out.fields.push_back(slot.second);
    }
    return out;
}
CPass Backend::aapcs64_pass(const Type& type, bool result) {
    const auto layout = storage_layout(program, type);
    const uint64_t size = layout.size;
    if (const auto found = homogeneous(type, false)) {
        if (result) {
            return {CPass::Kind::Coerce, types.literal(found->fields, true), layout.align};
        }
        CPass out{CPass::Kind::Coerce, types.array(found->members, found->base), layout.align};
        const std::string_view os = program.target->os;
        if (os != "macos" && os != "windows") {
            out.stack_align = layout.align >= 16 ? 16 : 8; // AAPCS64 C.? NSAA rounding
        }
        return out;
    }
    if (size > 16) {
        return {CPass::Kind::Indirect, {}, layout.align}; // caller copy / sret in x8
    }
    if (result && size <= 8) {
        return {CPass::Kind::Coerce, types.integer(static_cast<unsigned>(size * 8)), layout.align};
    }
    if (layout.align >= 16) {
        return {CPass::Kind::Coerce, types.integer(128), layout.align};
    }
    CPass out{CPass::Kind::Coerce, size <= 8 ? types.i64() : types.array(2, types.i64()),
              layout.align};
    out.bytes = size == 8 || size == 16 ? 0 : size;
    return out;
}
// The Coerce value from the record bytes at `base` (CPass::bytes: only the record's own bytes,
// zero-extended into the wider AArch64 type).
Value Backend::c_load_coerced(const CPass& how, const Value& base, unsigned align) {
    if (how.bytes == 0) {
        return fn.raw_load(how.coerce, base, align, false);
    }
    const auto tail = [&](const Value& at, uint64_t bytes) {
        auto part = fn.raw_load(types.integer(static_cast<unsigned>(bytes * 8)), at, align, false);
        return bytes == 8 ? part : fn.cast(CastOp::Zext, part, types.i64());
    };
    if (how.coerce->kind == IrTypeNode::Int) {
        return tail(base, how.bytes);
    }
    auto pair = fn.poison(how.coerce);
    pair = fn.insert(pair, fn.raw_load(types.i64(), base, align, false), 0);
    return fn.insert(pair, tail(c_high_half(base), how.bytes - 8), 1);
}
// Stores the Coerce value `value` as the record bytes at `base` (CPass::bytes: truncated).
void Backend::c_store_coerced(const CPass& how, const Value& value, const Value& base,
                              unsigned align) {
    if (how.bytes == 0) {
        fn.raw_store(value, base, align, false);
        return;
    }
    const auto tail = [&](const Value& part, const Value& at, uint64_t bytes) {
        fn.raw_store(bytes == 8 ? part
                                : fn.cast(CastOp::Trunc, part,
                                          types.integer(static_cast<unsigned>(bytes * 8))),
                     at, align, false);
    };
    if (how.coerce->kind == IrTypeNode::Int) {
        tail(value, base, how.bytes);
        return;
    }
    fn.raw_store(fn.extract(value, 0), base, align, false);
    tail(fn.extract(value, 1), c_high_half(base), how.bytes - 8);
}
// H6.1b vectorcall parameters (clang WinX86_64ABIInfo::computeInfo): the first pass gives each
// scalar float / double among the first six parameters one of six XMM registers and every HFA /
// HVA record a pointer to a caller copy; the second pass, in parameter order, moves each HFA /
// HVA into the XMM registers still free (`inreg` literal `{ base.. }`, one per member) while
// enough are left. Other records and `i128` keep the win64 rule.
std::vector<CPass> Backend::vectorcall_params(const Function& f) {
    std::vector<CPass> out;
    unsigned free_sse = 6;
    for (size_t i = 0; i < f.parameters.size(); ++i) {
        const auto& type = f.parameters[i].type;
        if (i < 6 && !memory(type) && type.form == Type::Named && type.floating()) {
            --free_sse;
        }
        out.push_back(c_pass(type, false, nullptr, CAggregateRule::Win64));
    }
    for (size_t i = 0; i < f.parameters.size(); ++i) {
        const auto& type = f.parameters[i].type;
        if (!memory(type) || type.form == Type::Array) {
            continue;
        }
        const auto found = homogeneous(type, true);
        if (!found) {
            continue;
        }
        const auto align = storage_layout(program, type).align;
        if (free_sse >= found->members) {
            free_sse -= static_cast<unsigned>(found->members);
            out[i] = {CPass::Kind::Coerce, types.literal(found->fields, true), align};
            out[i].inreg = true;
        } else {
            out[i] = {CPass::Kind::Indirect, {}, align};
        }
    }
    return out;
}
Callee Backend::c_signature(const Function& f) {
    const bool extend = c_extends_small_integers(*program.target, f.abi);
    const auto rule = c_aggregate_rule(*program.target, f.abi);
    const bool extend_bool = c_bool_zeroext(*program.target);
    const auto extension = [&](const Type& written) {
        // R6a.7 slice 3: a `c enum` (a distinct) extends as its representation.
        const Type* base = &written;
        for (size_t links = 0; links < 64 && base->form == Type::Named; ++links) {
            const auto found = program.structures->find(base->name);
            if (found == program.structures->end() || !found->second->distinct) {
                break;
            }
            base = &found->second->fields[0].type;
        }
        const Type& type = *base;
        Attributes attributes;
        if (type.form == Type::Named && type.name == "bool") {
            if (extend_bool) {
                attributes.kinds.push_back(Attribute::ZeroExt);
            }
        } else if (extend && type.integer() && type.bits() < 32) {
            attributes.kinds.push_back(type.signed_int() ? Attribute::SignExt : Attribute::ZeroExt);
        }
        return attributes;
    };
    // SysV: free argument registers, consumed in order (the sret pointer first).
    CRegisters free{6, 8};
    CRegisters* registers = rule == CAggregateRule::SysV ? &free : nullptr;
    // H6.1b (clang WinX86_64ABIInfo, IsVectorCall): an HFA / HVA result comes back in XMM0-3
    // as its literal shape; parameters get theirs from vectorcall_params.
    const bool vectorcall =
        f.abi == Abi::VectorCall && std::string_view(program.target->arch) == "x86_64";
    const auto result_hfa =
        vectorcall && memory(f.result) ? homogeneous(f.result, true) : std::nullopt;
    const auto result = result_hfa
                            ? CPass{CPass::Kind::Coerce, types.literal(result_hfa->fields, true),
                                    storage_layout(program, f.result).align}
                            : c_pass(f.result, true, registers, rule);
    const auto vector_params = vectorcall ? vectorcall_params(f) : std::vector<CPass>{};
    const auto result_type = [&]() {
        if (result.kind == CPass::Kind::Indirect) {
            return types.void_type();
        }
        if (result.kind == CPass::Kind::Coerce) {
            return result.coerce_hi ? types.literal({result.coerce, result.coerce_hi}, true)
                                    : result.coerce;
        }
        return ir(f.result);
    };
    Callee callee{f.link_name,
                  result_type(),
                  {},
                  {},
                  result.kind == CPass::Kind::Indirect ? ir(f.result) : IrType()};
    if (result.kind == CPass::Kind::Scalar) {
        callee.result_attributes = extension(f.result);
    }
    callee.foreign = f.c_abi == Function::CAbi::Extern;
    callee.c_abi = true;
    callee.call_conv = abi_call_conv(*program.target, f.abi);
    callee.c_result = result;
    if (vectorcall) {
        uint64_t bytes = 0;
        for (const auto& p : f.parameters) {
            bytes += round_up(storage_layout(program, p.type).size, 8);
        }
        callee.symbol = "\x01" + f.link_name + "@@" + std::to_string(bytes);
    }
    for (size_t index = 0; index < f.parameters.size(); ++index) {
        const auto& p = f.parameters[index];
        if (registers && !memory(p.type)) {
            // A scalar takes one register of its class while any is left (`i128`: two).
            if (p.type.form == Type::Named && p.type.floating()) {
                free.sse -= free.sse > 0 ? 1 : 0;
            } else if (p.type.integer() && p.type.bits() == 128) {
                free.integer -= free.integer >= 2 ? 2 : 0;
            } else {
                free.integer -= free.integer > 0 ? 1 : 0;
            }
        }
        const auto how = vectorcall ? vector_params[index] : c_pass(p.type, false, registers, rule);
        callee.c_params.push_back(how);
        if (how.kind == CPass::Kind::Coerce) {
            callee.params.push_back(how.coerce);
            callee.pointees.push_back(IrType());
            callee.param_attributes.emplace_back();
            callee.param_attributes.back().stack_align = how.stack_align;
            if (how.inreg) {
                callee.param_attributes.back().kinds.push_back(Attribute::InReg);
            }
            if (how.coerce_hi) {
                callee.params.push_back(how.coerce_hi);
                callee.pointees.push_back(IrType());
                callee.param_attributes.emplace_back();
            }
            continue;
        }
        if (how.kind == CPass::Kind::Indirect) {
            callee.params.push_back(types.ptr());
            callee.pointees.push_back(ir(p.type));
            Attributes attributes;
            if (how.byval) {
                attributes.byval = ir(p.type);
                attributes.byval_align = how.align;
            }
            callee.param_attributes.push_back(std::move(attributes));
            continue;
        }
        if (passing(p.type) != Passing::Scalar) {
            throw std::logic_error("internal error: C signature element is not a scalar");
        }
        const auto type = ir(p.type);
        callee.params.push_back(type == types.i1() ? types.i8() : type);
        callee.pointees.push_back(IrType());
        callee.param_attributes.push_back(extension(p.type));
    }
    callee.variadic = f.c_variadic;
    callee.fixed = callee.params.size();
    return callee;
}
// H9.1a: a variadic call's own signature: the declaration's params plus one per extra argument
// (promoted scalars, pointers, `T*?`; the checker's E0870 admits nothing else), no attributes:
// promoted types need no extension (clang emits none either).
Callee Backend::c_variadic_call(const Callee& declared, const Expr& call, size_t first_extra) {
    Callee out = declared;
    for (size_t i = first_extra; i < call.args.size(); ++i) {
        const auto& type = call.args[i]->type;
        const auto how = c_pass(type, false, nullptr, c_aggregate_rule(*program.target));
        out.c_params.push_back(how);
        out.params.push_back(how.kind == CPass::Kind::Coerce ? how.coerce : ir(type));
        out.pointees.push_back(IrType());
        out.param_attributes.emplace_back();
    }
    return out;
}
const Callee* Backend::c_callee(const Expr& call) {
    if (call.kind == Expr::Call && call.dyn_slot == Expr::fn_pointer_slot && !call.args.empty() &&
        call.args[0]->type.c_fn_pointer()) {
        // R6a.7: a call through an `extern C fn(..)` pointer: the C signature of its type, with
        // a leading Scalar row for args[0] (the pointer operand) so c_params index call.args.
        const auto& pointer = call.args[0]->type;
        auto key = display_type(pointer);
        auto found = c_pointer_callees.find(key);
        if (found == c_pointer_callees.end()) {
            Function shape;
            shape.c_abi = Function::CAbi::Export;
            shape.abi = pointer.fn_abi();
            shape.link_name = "cfnptr";
            shape.result = *pointer.element;
            for (const auto& type : *pointer.params) {
                crux::Parameter p{};
                p.type = type;
                shape.parameters.push_back(std::move(p));
            }
            shape.c_variadic = pointer.c_variadic();
            auto signature = c_signature(shape);
            signature.c_params.insert(signature.c_params.begin(), CPass{});
            found = c_pointer_callees.emplace(std::move(key), std::move(signature)).first;
        }
        if (found->second.variadic) {
            // H9.1a: a variadic call's own signature (its extra arguments differ per call), so
            // it is cached per call; args[0] is the pointer: extras start after it and the
            // fixed arguments.
            auto own = c_variadic_callees.find(&call);
            if (own == c_variadic_callees.end()) {
                own = c_variadic_callees
                          .emplace(&call,
                                   c_variadic_call(found->second, call, pointer.params->size() + 1))
                          .first;
            }
            return &own->second;
        }
        return &found->second;
    }
    if (call.dyn_slot >= 0 || call.link_name.empty()) {
        return nullptr;
    }
    const auto& callee = module.callee(call.link_name);
    if (callee.variadic && call.args.size() > callee.c_params.size()) {
        auto found = c_variadic_callees.find(&call);
        if (found == c_variadic_callees.end()) {
            found = c_variadic_callees
                        .emplace(&call, c_variadic_call(callee, call, callee.c_params.size()))
                        .first;
        }
        return &found->second;
    }
    return callee.c_abi ? &callee : nullptr;
}
// The pointer to byte 8 of the record at `base` (a SysV second eightbyte).
Value Backend::c_high_half(const Value& base) {
    return fn.pointer_offset(base, types.i8(), fn.integer(types.i64(), "8"), true);
}
// The C argument(s) from the caller copy `copy` (Coerce / Indirect) or the value in it (Scalar).
void Backend::c_arguments(const CPass& how, const Addr& copy, std::vector<Arg>& out) {
    if (how.nullable) {
        out.emplace_back(c_load_result(how, copy));
        return;
    }
    switch (how.kind) {
    case CPass::Kind::Coerce: {
        const auto base = copy.value(types);
        out.emplace_back(c_load_coerced(how, base, static_cast<unsigned>(how.align)));
        if (how.coerce_hi) {
            out.emplace_back(fn.raw_load(how.coerce_hi, c_high_half(base),
                                         static_cast<unsigned>(std::min<uint64_t>(how.align, 8)),
                                         false));
        }
        return;
    }
    case CPass::Kind::Indirect:
        out.emplace_back(copy, types);
        return;
    case CPass::Kind::Scalar:
        break;
    }
    auto value = fn.load(copy);
    out.emplace_back(value.type == types.i1() ? widen_bool(value) : value);
}
// Stores the Coerce part(s) `lo` (and `hi`) into `dest` (the record's bytes).
void Backend::c_store_parts(const CPass& how, const Value& lo, const Value* hi, const Addr& dest) {
    if (how.nullable) {
        // C pointer -> `T*?`: the same word (H4.2c null niche, D889).
        fn.store(lo, dest);
        return;
    }
    const auto align = dest.align != 0 && dest.align < how.align ? dest.align : how.align;
    const auto base = dest.value(types);
    c_store_coerced(how, lo, base, static_cast<unsigned>(align));
    if (hi) {
        fn.raw_store(*hi, c_high_half(base), static_cast<unsigned>(std::min<uint64_t>(align, 8)),
                     false);
    }
}
// Stores a Coerce result `value` (`{ lo, hi }` for two eightbytes) into `dest`.
void Backend::c_store_result(const CPass& how, const Value& value, const Addr& dest) {
    if (how.coerce_hi) {
        const auto hi = fn.extract(value, 1);
        c_store_parts(how, fn.extract(value, 0), &hi, dest);
        return;
    }
    c_store_parts(how, value, nullptr, dest);
}
// The Coerce result read back from `slot` (`{ lo, hi }` for two eightbytes).
Value Backend::c_load_result(const CPass& how, const Addr& slot) {
    if (how.nullable) {
        // `T*?` -> C pointer: the same word (H4.2c null niche, D889).
        return fn.load(slot);
    }
    const auto base = slot.value(types);
    auto lo = c_load_coerced(how, base, static_cast<unsigned>(how.align));
    if (!how.coerce_hi) {
        return lo;
    }
    auto hi = fn.raw_load(how.coerce_hi, c_high_half(base),
                          static_cast<unsigned>(std::min<uint64_t>(how.align, 8)), false);
    auto pair = fn.poison(types.literal({how.coerce, how.coerce_hi}, true));
    pair = fn.insert(pair, lo, 0);
    return fn.insert(pair, hi, 1);
}
} // namespace crux::lowering
