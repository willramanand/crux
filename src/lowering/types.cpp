#include "../layout.hpp" // src/layout.hpp (H3.1b engine), not lowering/layout.hpp
#include "lowering/backend.hpp"
#include "lowering/layout.hpp"
#include "utf8.h"

namespace crux::lowering {
std::optional<IrType> ir_shape(IrTypes& types, const Type& t, const NamedShape& named,
                               bool sized_only) {
    auto part = [&](const Type& inner) { return ir_shape(types, inner, named, sized_only); };
    if (t.form == Type::Result) {
        std::vector<IrType> value;
        if (t.element->name != "void") {
            auto ok = part(*t.element);
            if (!ok) {
                return std::nullopt;
            }
            value.push_back(*ok);
        }
        auto error = part(*t.error);
        if (!error) {
            return std::nullopt;
        }
        return types.literal(
            {types.i32(), types.literal(value, false), types.literal({*error}, false)}, true);
    }
    if (t.slice()) {
        return types.slice_type();
    }
    if (t.interface_reference() || t.owned_closure()) {
        return types.fat_ptr_type(); // R4d d1: {data, vtable}
    }
    // H4.2c (D889): `T*?` is one pointer word, None = null (Type::null_niche).
    if (t.reference() || t.form == Type::Owner || t.pointer() || t.fn_pointer() || t.null_niche()) {
        return types.ptr();
    }
    if (t.form == Type::Array || t.form == Type::Optional) {
        if (t.form == Type::Array && sized_only && t.length == Type::unsized) {
            return std::nullopt;
        }
        auto element = part(*t.element);
        if (!element) {
            return std::nullopt;
        }
        return t.form == Type::Array ? types.array(t.length, *element)
                                     : types.literal({types.i1(), *element}, true);
    }
    if (t.form != Type::Named) {
        return std::nullopt;
    }
    // f32 / f64 report bits() too, so the floats go first; bits() runs once.
    if (t.name == "f32") {
        return types.f32();
    }
    if (t.name == "f64") {
        return types.f64();
    }
    if (t.name == "f16") {
        return types.f16();
    }
    if (t.name == "bf16") {
        return types.bf16();
    }
    if (const int bits = t.bits()) {
        return types.integer(static_cast<unsigned>(bits));
    }
    if (t.simd()) {
        return types.vector(t.length, *part(*t.element)); // H7.3: `<N x T>`
    }
    return named(t);
}
namespace {
// H3.1b3 (D701): `c union` body (layout.hpp named_body). The integer head carries the alignment
// (i8 .. i128 align 1 .. 16 on every target.cpp datalayout) and covers every byte with the tail,
// so a by-value copy (leaves) moves all bytes whichever member was written.
std::optional<IrType> union_body(IrTypes& types, const Structure& structure,
                                 const NamedShape& field, std::vector<IrType>* union_members) {
    std::vector<IrType> members;
    std::vector<StorageLayout> sizes;
    members.reserve(structure.fields.size());
    sizes.reserve(structure.fields.size());
    for (const auto& member : structure.fields) {
        auto value = field(member.type);
        if (!value) {
            return std::nullopt;
        }
        members.push_back(*value);
        sizes.push_back(layout::field_aligned({types.alloc_size(*value), types.alignment(*value)},
                                              layout::record_alignment(member.annotations)));
    }
    const auto whole =
        layout::aligned(layout::union_of(sizes), layout::record_alignment(structure.annotations));
    std::vector<IrType> fields;
    if (whole.size > 0) {
        const uint64_t head = std::min<uint64_t>(whole.align, 16);
        fields.push_back(types.integer(static_cast<unsigned>(head * 8)));
        if (whole.size > head) {
            fields.push_back(types.array(whole.size - head, types.i8()));
        }
    }
    if (whole.align > (fields.empty() ? 1 : 16)) {
        fields.push_back(types.align_marker(whole.align));
    }
    if (union_members) {
        *union_members = std::move(members);
    }
    return types.literal(fields, false);
}
} // namespace
std::optional<IrType> named_body(IrTypes& types, const Program& program, std::string_view name,
                                 const NamedShape& field, std::vector<IrType>* union_members) {
    const std::string key(name);
    auto fields_of = [&](const auto& list, std::vector<IrType>& out) {
        out.reserve(out.size() + list.size());
        for (const auto& member : list) {
            auto value = field(member.type);
            if (!value) {
                return false;
            }
            out.push_back(*value);
        }
        return true;
    };
    if (program.enumerations) {
        if (auto found = program.enumerations->find(key); found != program.enumerations->end()) {
            if (found->second->repr_type) {
                return field(*found->second->repr_type);
            }
            std::vector<IrType> fields{types.i32()};
            for (const auto& variant : found->second->variants) {
                std::vector<IrType> payload;
                if (!fields_of(variant.fields, payload)) {
                    return std::nullopt;
                }
                fields.push_back(types.literal(payload, false));
            }
            return types.literal(fields, true);
        }
    }
    if (program.structures) {
        if (auto found = program.structures->find(key); found != program.structures->end()) {
            if (found->second->c_union) {
                return union_body(types, *found->second, field, union_members);
            }
            if (found->second->distinct) {
                return field(found->second->fields[0].type); // H3.1c: T's own shape
            }
            if (layout::has_bitfields(*found->second)) {
                // H3.3a slice 1: a bitfield record is its engine bytes `[size x i8]` + an
                // alignment marker (field access lands in slice 2, E0901 until then).
                std::vector<StorageLayout> own;
                own.reserve(found->second->fields.size());
                for (const auto& member : found->second->fields) {
                    auto value = field(member.type);
                    if (!value) {
                        return std::nullopt;
                    }
                    own.push_back(
                        layout::field_layout({types.alloc_size(*value), types.alignment(*value)},
                                             *found->second, member, *program.target));
                }
                const auto whole = layout::aligned(
                    layout::c_struct_places(*found->second, own, *program.target).whole,
                    layout::record_alignment(found->second->annotations));
                // Integer head + byte tail like union_body, so by-value copies have leaves.
                std::vector<IrType> bytes;
                const uint64_t head = std::min<uint64_t>(whole.align, 16);
                bytes.push_back(types.integer(static_cast<unsigned>(head * 8)));
                if (whole.size > head) {
                    bytes.push_back(types.array(whole.size - head, types.i8()));
                }
                if (whole.align > 16) {
                    bytes.push_back(types.align_marker(whole.align));
                }
                return types.literal(bytes, false);
            }
            std::vector<IrType> fields;
            fields.reserve(found->second->fields.size());
            const auto cap = layout::packed_cap(found->second->annotations);
            for (const auto& member : found->second->fields) {
                auto value = field(member.type);
                if (!value) {
                    return std::nullopt;
                }
                // H3.1b2: a field `@layout::align(N)` above its natural alignment puts a
                // zero-byte marker right before it, so LLVM places it at the next multiple of
                // N; IrTypes::physical maps field numbers past the markers (D698).
                const auto natural = types.alignment(*value);
                // H3.2b: the engine's per-target rule (src/layout.hpp field_alignment, L13).
                const auto want =
                    layout::field_alignment(natural, *found->second, member, *program.target);
                if (cap != 0 && natural > cap) {
                    // H3.2a (D708): a field above the pack cap becomes a `[S x i8]` stand-in at
                    // the engine's alignment (a marker before it when > 1); LLVM's own layout
                    // then equals the engine's and field access uses the field's shape
                    // (IrTypes::set_packed).
                    if (want > 1) {
                        fields.push_back(types.align_marker(want));
                    }
                    fields.push_back(types.array(types.alloc_size(*value), types.i8()));
                    continue;
                }
                if (want > natural) {
                    fields.push_back(types.align_marker(want));
                }
                fields.push_back(*value);
            }
            // H3.1b: an alignment above the natural one ends the body with a zero-byte marker
            // (src/layout.hpp); at or below it (L2) the body is today's, no IR change.
            const auto raise = layout::record_alignment(found->second->annotations);
            if (raise > types.alignment(types.literal(fields, false))) {
                fields.push_back(types.align_marker(raise));
            }
            return types.literal(fields, false);
        }
    }
    return std::nullopt;
}
uint64_t field_offset(IrTypes& types, IrType shape, const std::vector<size_t>& indices) {
    uint64_t offset = 0;
    for (const size_t logical : indices) {
        const auto* body = types.fields(shape);
        const size_t index = body ? types.physical(shape, logical) : logical;
        if (!body || index >= body->size()) {
            throw std::logic_error("internal error: IR type mismatch: no field " +
                                   std::to_string(index) + " in " + shape.text());
        }
        uint64_t at = 0;
        for (size_t i = 0; i <= index; ++i) {
            const uint64_t align = types.alignment((*body)[i]);
            at = (at + align - 1) / align * align;
            if (i < index) {
                at += types.alloc_size((*body)[i]);
            }
        }
        offset += at;
        shape = (*body)[index];
    }
    return offset;
}
IrType ir_type(IrTypes& types, const Program& program, const Type& t) {
    auto shape = ir_shape(types, t, [&](const Type& named) -> std::optional<IrType> {
        if (named.name == "void") {
            return types.void_type();
        }
        if (program.structures) {
            // H3.1c: `distinct D: T` is T in every position (never a one-field wrapper).
            const auto found = program.structures->find(named.name.str());
            if (found != program.structures->end() && found->second->distinct) {
                return ir_type(types, program, found->second->fields[0].type);
            }
        }
        if (program.enumerations) {
            const auto found = program.enumerations->find(named.name.str());
            if (found != program.enumerations->end() && found->second->repr_type) {
                return ir_type(types, program, *found->second->repr_type);
            }
        }
        return types.named("crux_user_" + named.name);
    });
    if (!shape) {
        throw std::logic_error("internal error: unsupported type reached LLVM lowering");
    }
    return *shape;
}
IrType Backend::ir(const Type& t) {
    if (t.form == Type::Named && !t.element) {
        if (const auto* id = t.name.identity()) {
            if (const auto it = ir_named_cache.find(id); it != ir_named_cache.end()) {
                return it->second;
            }
            const IrType resolved = ir_type(types, program, t);
            ir_named_cache.emplace(id, resolved);
            return resolved;
        }
    }
    if (t.slice()) {
        return types.slice_type();
    }
    if (t.interface_reference() || t.owned_closure()) {
        return types.fat_ptr_type();
    }
    if (t.reference() || t.form == Type::Owner || t.pointer() || t.fn_pointer() || t.null_niche()) {
        return types.ptr();
    }
    return ir_type(types, program, t);
}
std::string Backend::ty(const Type& t) {
    return ir(t).text();
}
std::string Backend::text_global_name(const std::string& bytes) {
    auto found = text_constants.find(bytes);
    if (found == text_constants.end()) {
        auto name = "@.text." + std::to_string(text_constants.size());
        auto global = module.global(name, "private unnamed_addr constant",
                                    types.array(bytes.size() + 1, types.i8()), Init::bytes(bytes));
        found = text_constants.emplace(bytes, std::make_pair(global, name)).first;
    }
    return found->second.second;
}
Value Backend::text_view(const std::string& bytes) {
    (void)text_global_name(bytes);
    const auto& global = text_constants.at(bytes).first;
    auto view = fn.insert(fn.poison(types.slice_type()), global.value(types), 0);
    return fn.insert(view, fn.integer(types.i64(), std::to_string(bytes.size())), 1);
}
// R6a.9f: a `w"..."` literal's {ptr, len}: the UTF-8 text re-encoded as UTF-16 units in a
// `[n + 1 x i16]` constant (naturally 2-aligned, NUL unit last); len = n units.
Value Backend::wide_text_view(const std::string& bytes) {
    auto found = wide_constants.find(bytes);
    if (found == wide_constants.end()) {
        std::vector<Init> units;
        const auto* data = reinterpret_cast<const unsigned char*>(bytes.data());
        for (size_t at = 0; at < bytes.size();) {
            const auto scalar = crux_utf8_decode(data + at, bytes.size() - at);
            if (scalar.width == 0) {
                throw std::logic_error("internal error: w\"\" literal is not valid UTF-8");
            }
            at += scalar.width;
            if (scalar.value >= 0x10000) {
                const uint32_t v = scalar.value - 0x10000;
                units.push_back(Init::integer(std::to_string(0xD800 + (v >> 10))));
                units.push_back(Init::integer(std::to_string(0xDC00 + (v & 0x3FF))));
            } else {
                units.push_back(Init::integer(std::to_string(scalar.value)));
            }
        }
        units.push_back(Init::integer("0"));
        const auto count = units.size() - 1;
        auto name = "@.wtext." + std::to_string(wide_constants.size());
        const auto unit = types.integer(16);
        auto global = module.global(name, "private unnamed_addr constant",
                                    types.array(units.size(), unit), Init::array(unit, units));
        found = wide_constants.emplace(bytes, std::pair{global, count}).first;
    }
    auto view = fn.insert(fn.poison(types.literal({types.ptr(), types.i64()}, true)),
                          found->second.first.value(types), 0);
    return fn.insert(view, fn.integer(types.i64(), std::to_string(found->second.second)), 1);
}
Value Backend::embed_dir_view(const Expr& e) {
    const size_t count = e.args.size() / 2;
    if (count == 0) {
        if (!embed_dir_empty) {
            embed_dir_empty = module.global("@.embed_dir.empty", "private unnamed_addr constant",
                                            types.i8(), Init::integer("0"));
        }
        auto view = fn.insert(fn.poison(types.literal({types.ptr(), types.i64()}, true)),
                              embed_dir_empty->value(types), 0);
        return fn.insert(view, fn.integer(types.i64(), "0"), 1);
    }
    const Type& elem_type = *e.type.element->element;
    const auto elem_ir = ir(elem_type);
    const auto* elem_fields = types.fields(elem_ir);
    const auto sv_ir = elem_fields->at(0);
    const auto sv_slice_ir = types.fields(sv_ir)->at(0);
    const auto bytes_ir = elem_fields->at(1);
    std::vector<Init> entries;
    entries.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        const std::string& path = e.args[2 * i]->text;
        const std::string& bytes = e.args[2 * i + 1]->text;
        const auto path_sym = text_global_name(path);
        const auto bytes_sym = text_global_name(bytes);
        auto sv_init = Init::record(
            sv_ir, {Init::record(sv_slice_ir, {Init::address(path_sym),
                                               Init::integer(std::to_string(path.size()))})});
        auto bytes_init = Init::record(
            bytes_ir, {Init::address(bytes_sym), Init::integer(std::to_string(bytes.size()))});
        entries.push_back(Init::record(elem_ir, {std::move(sv_init), std::move(bytes_init)}));
    }
    auto name = "@.embed_dir." + std::to_string(embed_dir_constants++);
    auto global = module.global(name, "private unnamed_addr constant", types.array(count, elem_ir),
                                Init::array(elem_ir, std::move(entries)));
    auto view = fn.insert(fn.poison(types.literal({types.ptr(), types.i64()}, true)),
                          global.value(types), 0);
    return fn.insert(view, fn.integer(types.i64(), std::to_string(count)), 1);
}
Addr Backend::type_label(const Type& type) {
    auto found = type_labels.find(type.name);
    if (found != type_labels.end()) {
        return found->second;
    }
    auto name = "@.resource_type." + std::to_string(type_labels.size());
    auto label =
        module.global(name, "private unnamed_addr constant",
                      types.array(type.name.size() + 1, types.i8()), Init::bytes(type.name));
    type_labels[type.name] = label;
    return label;
}
std::string Backend::drop_name(const Type& type) {
    auto found = drop_names.find(type.name);
    if (found != drop_names.end()) {
        return found->second;
    }
    // Named after the type, not a counter: every CGU that drops the type defines the same
    // helper, which the linker folds (D34).
    auto name = "crux_drop$" + type.name;
    drop_names[type.name] = name;
    drop_types.push_back(type);
    module.declare({name, types.void_type(), {types.ptr()}, {ir(type)}, {}});
    return name;
}
// Registers a named body on first use, so field access through the builder is checked, and
// declares it. A field's own named type is defined (recursively) while the body is built; a
// struct reaches itself only through a pointer, which never names the pointee.
void Backend::define_named(IrType named) {
    // `%crux_user_Res`, or `%"crux_user_Opt<i32>"` (llvm_name quotes a generic instance; a Crux
    // type name holds no `"` / `\` / control byte, so nothing inside is escaped).
    static constexpr std::string_view prefix = "%crux_user_";
    static constexpr std::string_view quoted = "%\"crux_user_";
    const auto& spelling = named.text();
    std::string name;
    if (spelling.starts_with(prefix)) {
        name = spelling.substr(prefix.size());
    } else if (spelling.starts_with(quoted) && spelling.size() > quoted.size() &&
               spelling.back() == '"') {
        name = spelling.substr(quoted.size(), spelling.size() - quoted.size() - 1);
    } else {
        throw std::logic_error("internal error: IR type mismatch: unknown named type " + spelling);
    }
    std::vector<IrType> union_members;
    auto body = named_body(
        types, program, name,
        [&](const Type& field) -> std::optional<IrType> {
            // R9 step 4: a void payload field (`task::Poll<void>.ready`) is an empty record.
            if (field.form == Type::Named && field.name == "void") {
                return types.literal({}, false);
            }
            return ir(field);
        },
        &union_members);
    if (!body) {
        throw std::logic_error("internal error: IR type mismatch: no struct or enum " + name);
    }
    module.define_type(named, *body);
    if (!union_members.empty()) {
        types.set_union(named, std::move(union_members));
    }
    // H3.2a: a packed record's fields keep their own shapes + capped place alignment.
    if (program.structures) {
        const auto found = program.structures->find(name);
        const auto cap = found != program.structures->end() && !found->second->c_union
                             ? layout::packed_cap(found->second->annotations)
                             : 0;
        if (cap != 0) {
            std::vector<IrTypeNode::PackedMember> members;
            for (const auto& member : found->second->fields) {
                const auto shape = ir(member.type);
                const auto natural = types.alignment(shape);
                const auto align =
                    layout::field_alignment(natural, *found->second, member, *program.target);
                members.push_back({shape, align < natural ? align : 0});
            }
            types.set_packed(named, std::move(members));
        }
        // H3.3a slice 2: a bitfield record's fields at the engine's byte / bit places.
        if (found != program.structures->end() && !found->second->c_union &&
            layout::has_bitfields(*found->second)) {
            const auto& record = *found->second;
            std::vector<StorageLayout> own;
            std::vector<IrType> shapes;
            own.reserve(record.fields.size());
            shapes.reserve(record.fields.size());
            for (const auto& member : record.fields) {
                shapes.push_back(ir(member.type));
                own.push_back(layout::field_layout(
                    {types.alloc_size(shapes.back()), types.alignment(shapes.back())}, record,
                    member, *program.target));
            }
            const auto places = layout::c_struct_places(record, own, *program.target);
            std::vector<IrTypeNode::BitMember> members;
            members.reserve(record.fields.size());
            for (size_t i = 0; i < record.fields.size(); ++i) {
                const auto& at = places.fields[i];
                members.push_back({shapes[i], at.byte_offset, static_cast<unsigned>(at.bit_offset),
                                   static_cast<unsigned>(at.bit_width),
                                   record.fields[i].type.signed_int()});
            }
            types.set_bits(named, std::move(members));
        }
    }
}
namespace {
Init constant_value(const Constant& c) {
    return c.expr->floating_constant ? Init::floating(floating_bits(*c.expr->floating_constant))
                                     : Init::integer(number(*c.expr->constant));
}
} // namespace
void Backend::declare_constants(const Unit& unit) {
    for (const auto& c : unit.module.constants) {
        if (static_view_literal(c) || composite_constant(c)) {
            continue; // RF1.c (D1029), PF1.c: uses lower as the literal
        }
        constants[c.link_name] =
            module.global('@' + c.link_name, "internal constant", ir(c.type), constant_value(c));
    }
}
Addr Backend::static_storage(const GlobalDeclaration& g, bool define) {
    ThreadLocal tls = ThreadLocal::none;
    if (g.per_thread) {
        // R8.5: an ELF / Mach-O executable (entry `main`, `crux test`, a fuzz target) takes
        // local-exec. Windows keeps the default: its access reads `_tls_index`, the reference
        // that links the CRT's TLS directory (`_tls_used`, libcmt tlssup); local-exec skips it
        // and the image gets no TLS directory at all (garbage per-thread data).
        const auto& root = program.units[0]->module.functions;
        const bool executable =
            options.test || options.bench || !options.fuzz_target.empty() ||
            std::ranges::any_of(root, [](const auto& f) { return f.name == "main"; });
        const bool windows = std::string_view{program.target->os} == "windows";
        tls = executable && !windows ? ThreadLocal::local_exec : ThreadLocal::general_dynamic;
    }
    return module.static_storage('@' + g.link_name, ir(g.type), g.size, &g.image, define,
                                 g.writable, g.align, tls);
}
void Backend::define_statics() {
    if (!cgu.statics) {
        return;
    }
    for (size_t index = 0; index < program.units.size(); ++index) {
        if (!cgu.whole_program && index != cgu.unit) {
            continue;
        }
        for (const auto& g : program.units[index]->module.globals) {
            if (g.is_static) {
                constants[g.link_name] = static_storage(g, true);
            }
        }
    }
}
const Addr& Backend::constant(const std::string& link_name) {
    auto found = constants.find(link_name);
    if (found != constants.end()) {
        return found->second;
    }
    const auto imported = partition.constants.find(link_name);
    if (imported == partition.constants.end()) {
        // R6a.7 slice 4: an `extern C let / var` is an external global, never folded (spec 14);
        // `@link::dllimport` on Windows reads it through the import table (`__imp_name`).
        if (const auto foreign = partition.foreign_globals.find(link_name);
            foreign != partition.foreign_globals.end()) {
            const auto& g = *foreign->second;
            const bool dllimport = g.dllimport && std::string_view{program.target->os} == "windows";
            return constants[link_name] =
                       module.external_global('@' + link_name, ir(g.type), dllimport);
        }
        // H4.3: a static another CGU defines.
        if (const auto other = partition.statics.find(link_name);
            other != partition.statics.end()) {
            return constants[link_name] = static_storage(*other->second, false);
        }
        throw std::logic_error("internal error: IR type mismatch: unknown constant @" + link_name);
    }
    const auto& c = *imported->second;
    return constants[link_name] =
               module.global('@' + link_name, "private constant", ir(c.type), constant_value(c));
}
} // namespace crux::lowering
