#include "annotations.hpp"
#include "crux.hpp"
#include "hash.hpp"
#include "layout.hpp"
#include "lowering/layout.hpp"
#include "memory_ops.hpp"
#include "stack.hpp"
#include "target.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstring>
#include <limits>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace crux {
const Unit* exact_unit(const Program& program, const Unit& unit, const std::string& prefix) {
    auto logical = unit.module.name;
    if (!unit.package_id.empty()) {
        logical.erase(0, unit.package_id.size() + 1);
    }
    if (prefix == logical) {
        return &unit;
    }
    if (auto found = unit.imports.find(prefix); found != unit.imports.end()) {
        return program.units[found->second].get();
    }
    if (auto found = unit.import_paths.find(prefix); found != unit.import_paths.end()) {
        return program.units[found->second].get();
    }
    return nullptr;
}
namespace {
const Unit::ImportedSymbol* imported_symbol(const Unit& unit, const std::string& name) {
    if (auto found = unit.imported_symbols.find(name); found != unit.imported_symbols.end()) {
        return &found->second;
    }
    if (auto found = unit.symbol_paths.find(name); found != unit.symbol_paths.end()) {
        return &found->second;
    }
    return nullptr;
}
// IS1 A6: `fn Vec3.Mul<f32>.mul` keeps `Vec3.mul` as its name (receiver + method, so `Self` /
// method_type work) and declares / links as `Vec3.Mul<f32>.mul`.
// The written spelling of an interface qualifier with its args (`Mul<f32>`).
std::string qualifier_text(const Type& q) {
    std::string text = display_type(q);
    if (q.args && !q.args->empty() && text.find('<') == std::string::npos) {
        for (size_t i = 0; i < q.args->size(); ++i) {
            text += (i ? ", " : "<") + display_type((*q.args)[i].type);
        }
        text += '>';
    }
    return text;
}
std::string qualified_member_name(const Function& f) {
    const auto dot = f.name.rfind('.');
    return f.name.substr(0, dot) + '.' + qualifier_text(*f.conformance_qualifier) +
           f.name.substr(dot);
}
// D733: an unqualified interface name the module does not declare may be a symbol import
// (`import std::ops::Add;` / `import std::ops::Add as Plus;`): its home module + real name.
Module* imported_interface(const Program& program, const Unit& unit, std::string& name) {
    for (const auto& i : unit.module.interfaces) {
        if (i.name == name) {
            return nullptr;
        }
    }
    const auto* symbol = imported_symbol(unit, name);
    if (!symbol || symbol->kind != Unit::ImportedSymbol::Interface) {
        return nullptr;
    }
    name = symbol->name;
    return &program.units[symbol->unit]->module;
}
bool imported_type(const Unit& unit, const std::string& name) {
    const auto* symbol = imported_symbol(unit, name);
    return symbol && (symbol->kind == Unit::ImportedSymbol::Structure ||
                      symbol->kind == Unit::ImportedSymbol::Enumeration ||
                      symbol->kind == Unit::ImportedSymbol::Alias);
}
// D555: a StringView may view borrowed bytes (`utf8::view`), so it is a borrowed type like
// `Slice<u8>` (spec section 6 `ref struct` storage rule): locals, parameters and returns only,
// never a struct / enum field, `own` payload or array element. The borrow engine still sees
// StringView as a plain value; the storage ban is what keeps a borrowed view from escaping.
// `stores_borrow` lives in crux.hpp (D665 instance check shares it).
// DF.3a (D122): E0204 text for a borrowed argument bound to a plain `T` (hint: `<ref T>`).
std::string borrowed_argument_message(const GenericParam& p, const Type& argument,
                                      std::string_view owner) {
    std::string message = "generic type arguments cannot be borrowed references: type ";
    message += display_type(argument);
    message += " borrows, but '";
    message += p.name;
    message += "' in '";
    message += owner;
    message += "' does not admit borrowed types (declare `<ref ";
    message += p.name;
    message += ">`)";
    return message;
}
// The completion probe to fill when `name` (a '.'-joined path) ends in the probe identifier
// inside the root unit and nothing was recorded yet (D207); null otherwise.
CompletionProbe* open_probe(const Program& program, const Unit& unit, std::string_view name) {
    if (!program.resolutions || !program.resolutions->probing ||
        program.resolutions->probe.kind != CompletionProbe::None || program.units.empty() ||
        program.units.front().get() != &unit) {
        return nullptr;
    }
    const auto dot = name.find_last_of('.');
    const auto last = dot == std::string_view::npos ? name : name.substr(dot + 1);
    return last == probe_identifier ? &program.resolutions->probe : nullptr;
}
Constant* find_constant(Module& module, const std::string& name) {
    if (!module.constant_index) {
        throw std::logic_error("constant lookup before the declare pass");
    }
    auto found = module.constant_index->find(name);
    return found == module.constant_index->end() ? nullptr : &module.constants[found->second];
}
TypeAlias* find_alias(Module& module, const std::string& name) {
    if (!module.alias_index) {
        throw std::logic_error("type alias lookup before the declare pass");
    }
    auto found = module.alias_index->find(name);
    return found == module.alias_index->end() ? nullptr : &module.aliases[found->second];
}
Module* exact_module(Program& program, Unit& unit, const std::string& prefix) {
    // Every unit is owned mutable by `program`; exact_unit is const only to serve the LSP.
    const auto* found = exact_unit(program, unit, prefix);
    return found ? &const_cast<Unit*>(found)->module : nullptr;
}
// `prefix::name` through a module import: the module and the member's name in it. A member the
// module only re-exports (`pub import`, R5.3d) resolves to the defining module and item; the
// module is null when `prefix` names no imported module.
std::pair<Module*, std::string> exact_member(Program& program, Unit& unit,
                                             const std::string& prefix, const std::string& name) {
    const auto* found = exact_unit(program, unit, prefix);
    if (!found) {
        return {nullptr, name};
    }
    if (auto re = found->imported_symbols.find(name);
        found != &unit && re != found->imported_symbols.end() && re->second.reexported) {
        return {&program.units[re->second.unit]->module, re->second.name};
    }
    return {&const_cast<Unit*>(found)->module, name};
}
std::optional<std::pair<Module*, std::string>> module_member(Program& program, Unit& unit,
                                                             const std::string& name) {
    if (const auto* symbol = imported_symbol(unit, name)) {
        return std::pair{&program.units[symbol->unit]->module, symbol->name};
    }
    auto boundary = name.find_last_of('.');
    while (boundary != std::string::npos) {
        if (const auto* symbol = imported_symbol(unit, name.substr(0, boundary))) {
            return std::pair{&program.units[symbol->unit]->module,
                             symbol->name + name.substr(boundary)};
        }
        if (const auto* found = exact_unit(program, unit, name.substr(0, boundary))) {
            auto rest = name.substr(boundary + 1);
            // R5.3d: `facade::X` names what the facade's `pub import` re-exports: the
            // defining declaration (same identity), never a copy in the facade.
            const auto first = rest.find('.');
            if (auto re = found->imported_symbols.find(rest.substr(0, first));
                found != &unit && re != found->imported_symbols.end() && re->second.reexported) {
                return std::pair{&program.units[re->second.unit]->module,
                                 re->second.name +
                                     (first == std::string::npos ? "" : rest.substr(first))};
            }
            return std::pair{&const_cast<Unit*>(found)->module, std::move(rest)};
        }
        boundary = boundary == 0 ? std::string::npos : name.find_last_of('.', boundary - 1);
    }
    // A built-in type import (`import std::ffi::CStr;`, D780 / D785) binds no symbol: its
    // static members (`CStr.from_bytes_with_nul_unchecked`) live in the lang item's leaf module.
    const auto root = name.find('.');
    if (const auto builtin = unit.builtin_types.find(name.substr(0, root));
        root != std::string::npos && builtin != unit.builtin_types.end()) {
        const std::string_view internal = builtin->second;
        const auto dot = internal.rfind('.');
        for (auto& candidate : program.units) {
            if (candidate->module.name == internal.substr(0, dot)) {
                return std::pair{&candidate->module,
                                 std::string(internal.substr(dot + 1)) + name.substr(root)};
            }
        }
    }
    return {};
}
// R4d d1: the interface a written `&X` / `&mut X` referent names (`I`, `m::I`, an imported
// `I`), else null. Privacy and generic interfaces are refused here (E0111 / E0901).
const Interface* reference_interface(Program& program, Unit& unit, const Type& written, Span span) {
    if (written.form != Type::Named) {
        return nullptr;
    }
    std::string name = written.name;
    Module* home = &unit.module;
    if (auto dot = name.rfind('.'); dot != std::string::npos) {
        std::tie(home, name) =
            exact_member(program, unit, name.substr(0, dot), name.substr(dot + 1));
    } else if (Module* imported = imported_interface(program, unit, name)) {
        home = imported;
    }
    if (!home) {
        return nullptr;
    }
    for (const auto& candidate : home->interfaces) {
        if (candidate.name != name) {
            continue;
        }
        if (home != &unit.module && !candidate.public_symbol) {
            unit.source->fail("E0111",
                              "interface '" + written.name + "' is private to module " + home->name,
                              span);
        }
        if (!candidate.generics.empty() || written.args) {
            unit.source->fail("E0901",
                              "a reference to generic interface '" + written.name +
                                  "' (dynamic dispatch) is not implemented",
                              span);
        }
        return &candidate;
    }
    return nullptr;
}
// R4d d1: the interface an interface reference's referent names (Type::Interface).
const Interface* interface_of(const Program& program, const Type& referent) {
    const std::string& name = referent.name;
    const auto dot = name.rfind('.');
    if (dot == std::string::npos) {
        return nullptr;
    }
    for (const auto& u : program.units) {
        if (u->module.name != std::string_view(name).substr(0, dot)) {
            continue;
        }
        for (const auto& candidate : u->module.interfaces) {
            if (candidate.name == std::string_view(name).substr(dot + 1)) {
                return &candidate;
            }
        }
    }
    return nullptr;
}
Unit* unit_of(Program& program, const Module& module) {
    for (auto& u : program.units) {
        if (&u->module == &module) {
            return u.get();
        }
    }
    return nullptr;
}
// IS1 A7 slice 2 (D726): one spelling-independent text per written type, so a qualifier
// read through an import alias, a module path or a type alias (`o::Mul<F>`, `m::Vec3`)
// compares equal to its declaration's (`Mul<f32>`). Unresolved names keep their text; a
// const value argument has no canonical text (nullopt: only the written spelling matches).
std::optional<std::string> spelling_key(Program& program, Unit& unit, const Type& type,
                                        int depth = 0) {
    if (depth > 64) {
        return std::nullopt; // an alias cycle; resolve_type reports it
    }
    if (type.form != Type::Named) {
        // A leaf form keeps its name (`T` / `U` of Type::Parameter differ).
        std::string text = std::to_string(static_cast<int>(type.form)) + '(' + type.name.str();
        if (type.element) {
            auto element = spelling_key(program, unit, *type.element, depth + 1);
            if (!element) {
                return std::nullopt;
            }
            text += *element;
        }
        if (type.error) {
            auto error = spelling_key(program, unit, *type.error, depth + 1);
            if (!error) {
                return std::nullopt;
            }
            text += ',' + *error;
        }
        if (type.form == Type::Array) {
            text += '[' +
                    (type.length_text.empty() ? std::to_string(type.length) : type.length_text) +
                    ']';
        }
        return text + ')';
    }
    std::string args;
    if (type.args) {
        for (const auto& a : *type.args) {
            if (a.value) {
                return std::nullopt;
            }
            auto text = spelling_key(program, unit, a.type, depth + 1);
            if (!text) {
                return std::nullopt;
            }
            args += (args.empty() ? "<" : ",") + *text;
        }
        args += args.empty() ? "" : ">";
    }
    const std::string name = type.name.str();
    Module* home = &unit.module;
    std::string local = name;
    if (auto member = module_member(program, unit, name)) {
        home = member->first;
        local = member->second;
    }
    for (const auto& alias : home->aliases) {
        if (alias.name == local && alias.generics.empty() && !type.args) {
            Unit* owner = unit_of(program, *home);
            return owner ? spelling_key(program, *owner, alias.target, depth + 1) : std::nullopt;
        }
    }
    const bool declared =
        std::ranges::any_of(home->structures, [&](const auto& s) { return s.name == local; }) ||
        std::ranges::any_of(home->enumerations, [&](const auto& e) { return e.name == local; }) ||
        std::ranges::any_of(home->interfaces, [&](const auto& i) { return i.name == local; });
    if (declared || home != &unit.module) {
        return home->name + "::" + local + args;
    }
    return name + args; // a primitive or an unknown name
}
// D780: a lang item's type (its struct's, traits included) once its leaf module is declared; the
// bare name before (signature passes never run without the leaf loaded). SA.5: CStr / WStr too.
static Type lang_item_type(const Program& program, std::string_view name) {
    if (const auto found = program.structures->find(std::string(name));
        found != program.structures->end()) {
        return found->second->type;
    }
    return canonical_type(std::string(name));
}
static Type string_view_type(const Program& program) {
    return lang_item_type(program, Type::string_view_name);
}
void validate_array_storage(const Program& program, Source& source, const Type& type, Span span);
void charge_nominal_results(Program& program, Source& source, const Type& type, Span span);
// Answers whether a plain name is a local binding where a type is resolved inside a body.
using LocalNames = std::function<bool(const std::string&)>;
Type resolve_type(Program& program, Unit& unit, const Type& type, Span span,
                  const LocalNames* locals);
Type result_shape(Program& program, Unit& unit, const Type& result, Span span);
// H2.3a (D666, D668): the IR shape lowering gives `t`, from the walker lowering itself uses
// (lowering/layout.hpp ir_shape + named_body), named structs / enums expanded to their literal
// bodies, so IrTypes answers LLVM's alloc size and ABI alignment (one datalayout family,
// tests/layout_probe.cpp). Empty when the type is not laid out yet: a generic parameter
// (lowering answers per instance), void, an unsized array or an unknown name.
std::optional<lowering::IrType> laid_out(lowering::IrTypes& types, const Program& program,
                                         const Type& t, std::set<std::string>& open) {
    const lowering::NamedShape named = [&](const Type& user) -> std::optional<lowering::IrType> {
        if (user.name == "void") {
            return std::nullopt;
        }
        const std::string name = user.name.str();
        if (!open.insert(name).second) {
            return std::nullopt; // a by-value cycle is refused where the type is declared
        }
        auto body = lowering::named_body(types, program, name, [&](const Type& field) {
            return laid_out(types, program, field, open);
        });
        open.erase(name);
        return body;
    };
    return lowering::ir_shape(types, t, named, true);
}
// H3.1b3 (D702, D692 leftover): folds the named const arguments of `directives` (`@layout::
// align(PAGE)`) into `number` with the parser's literal range rules; E0802 when the name is no
// folded non-negative integer const of the argument's range. Constants are checked first.
void fold_directive_constants(Program& program, Unit& unit,
                              std::vector<BuiltinAnnotation>& directives) {
    for (auto& a : directives) {
        if (!a.constant) {
            continue; // a literal; a named one folds again on every check (its const may change)
        }
        auto& source = *unit.source;
        const std::string shown = "@" + a.space + "::" + a.name;
        Module* target = &unit.module;
        std::string member = *a.constant;
        if (auto selected = module_member(program, unit, member)) {
            target = selected->first;
            member = selected->second;
        }
        const Constant* found = find_constant(*target, member);
        if (!found || (target != &unit.module && !found->public_symbol)) {
            source.fail("E0802",
                        shown + " argument '" + *a.constant + "' names no visible const item",
                        a.constant_span);
        }
        if (found->poisoned) {
            throw Poisoned{};
        }
        if (!found->type.integer() || !found->expr->constant || *found->expr->constant < 0 ||
            *found->expr->constant > std::numeric_limits<uint64_t>::max()) {
            // A const folded from the annotated type's own layout (`const N = size_of<S>()` on
            // `S`'s directive) never folds: the layout waits on the directive (a cycle).
            std::string message = shown + " argument '" + *a.constant +
                                  "' must be a const item with a non-negative integer value";
            if (found->type.integer() && !found->expr->constant) {
                message += " (a const computed from the annotated type's own layout, like "
                           "size_of<S>() on S, is a cycle and never folds)";
            }
            source.fail("E0802", message, a.constant_span);
        }
        const auto value = static_cast<uint64_t>(*found->expr->constant);
        const auto* entry = annotations::find(a.space, a.name);
        if (entry && entry->argument == annotations::Argument::BitWidth) {
            // H3.3a: the width range depends on the field type (check_bitfield, E0842).
        } else if (value == 0 || (value & (value - 1)) != 0 || value > annotations::max_alignment) {
            source.fail("E0802",
                        shown + " takes a power of two from 1 to 2^32; '" + *a.constant + "' is " +
                            std::to_string(value),
                        a.constant_span);
        }
        a.number = value;
    }
}
// H3.3a (layout-control.md "Bitfields", L8, L20): `@layout::bits(W)` on a struct / `c struct`
// field of an integer type with 1 <= W <= its width (`bool`: W = 1), else E0842. Native and
// packed records share the target's C rule (H3.3b, D-C58, D814); a c union member takes none
// (E0801).
void check_bitfield(Source& source, const Structure& structure, const Field& field) {
    const auto at =
        std::find_if(field.annotations.begin(), field.annotations.end(),
                     [](const auto& a) { return a.space == "layout" && a.name == "bits"; });
    if (at == field.annotations.end()) {
        return;
    }
    if (structure.c_union) {
        source.fail("E0801", "@layout::bits attaches to fields of struct, c struct", at->span);
    }
    if (std::any_of(field.annotations.begin(), field.annotations.end(),
                    [](const auto& a) { return a.space == "layout" && a.name == "align"; })) {
        // clang tests the unit straddle against the type's natural alignment, then rounds the
        // offset up to the explicit one; the engine does not model that yet.
        source.fail("E0901", "'@layout::align' on a bitfield field is not modelled yet (H3.3b)",
                    at->span);
    }
    const auto width = at->number.value_or(0);
    const Type& t = field.type;
    if (t.form != Type::Named || (!t.integer() && t.name != "bool")) {
        source.fail("E0842",
                    "@layout::bits needs an integer field type; field '" + field.name +
                        "' has type " + display_type(t),
                    at->span);
    }
    const auto limit = t.name == "bool" ? 1ULL : static_cast<unsigned long long>(t.bits());
    if (width == 0 || width > limit) {
        source.fail("E0842",
                    "@layout::bits(" + std::to_string(width) + ") on field '" + field.name +
                        "' of type " + display_type(t) + " needs a width from 1 to " +
                        std::to_string(limit),
                    at->span);
    }
}
// H3.1b3: whether `t` names a `c union` (member access unsafe, E0612).
bool c_union_type(const Program& program, const Type& t) {
    if (t.form != Type::Named || !program.structures) {
        return false;
    }
    const auto found = program.structures->find(t.name.str());
    return found != program.structures->end() && found->second->c_union;
}
// H3.2a: the record `t` names when it is `@layout::packed[(N)]`, else null.
const Structure* packed_record(const Program& program, const Type& t) {
    if (t.form != Type::Named || !program.structures) {
        return nullptr;
    }
    const auto found = program.structures->find(t.name.str());
    return found != program.structures->end() && !found->second->c_union &&
                   layout::packed_cap(found->second->annotations) != 0
               ? found->second
               : nullptr;
}
// H3.1b2 (spec section 15 C interop, D699): a `c struct` field type: fixed-width numbers, raw
// pointers, sized arrays of those, other `c struct`s. Native bool / char / enums, views, owners,
// references, results and native structs need a C-facing wrapper (E0609).
// R6a.7 slice 2: `T*?` / `(extern C fn ..)?` in a C signature crosses as one C pointer
// (None = null; lowering/c_abi.cpp c_pass `nullable`). H4.2c (D889): stored as that one word
// everywhere (Type::null_niche), so it is a c struct field too.
bool c_nullable(const Type& t) {
    return t.null_niche();
}
bool c_compatible(const Program& program, const Type& t, std::set<std::string>& open_distinct) {
    switch (t.form) {
    case Type::Pointer:
    case Type::ConstPointer:
        return true;
    case Type::Optional:
        return t.null_niche();
    case Type::FnPointer:
        // R6a.7: `extern C fn(..)` is a code pointer with the C convention (WNDCLASS-style
        // callback fields); a native `fn(..)` has the Crux convention.
        return t.c_fn_pointer();
    case Type::Array:
        return t.length != Type::unsized && c_compatible(program, *t.element, open_distinct);
    case Type::Named: {
        if (t.numeric() || t.simd()) {
            return true; // H7.3: Simd = clang `vector_size` / `__m128` field layout
        }
        if (!program.structures) {
            return false;
        }
        const auto found = program.structures->find(t.name.str());
        if (found != program.structures->end() && found->second->distinct) {
            // H3.1c (spec section 15 C ABI rule 5): a distinct has its representation's ABI.
            // A distinct cycle (`distinct A: A`) is the recursive by-value E0102's to report, so
            // a link already open here is accepted rather than followed again.
            if (!open_distinct.insert(t.name.str()).second) {
                return true;
            }
            const bool ok = c_compatible(program, found->second->fields[0].type, open_distinct);
            open_distinct.erase(t.name.str());
            return ok;
        }
        return found != program.structures->end() && found->second->c_layout;
    }
    default:
        return false;
    }
}
bool c_compatible(const Program& program, const Type& t) {
    std::set<std::string> open_distinct;
    return c_compatible(program, t, open_distinct);
}
// R6a.6: the `c struct` / `c union` declaration `t` names (a C ABI record by value), else null.
const Structure* c_record(const Program& program, const Type& t) {
    if (t.form != Type::Named || t.args || !program.structures) {
        return nullptr;
    }
    const auto found = program.structures->find(t.name.str());
    return found != program.structures->end() && found->second->c_layout && !found->second->distinct
               ? found->second
               : nullptr;
}
// H7.2: an `f16` / `bf16` anywhere inside a c struct / c union / fixed array (lowering/c_abi.cpp
// classifies no 16-bit float part yet, so such a record cannot pass by value).
static bool c_record_holds_half(const Program& program, const Type& root) {
    std::vector<const Type*> pending{&root};
    std::set<std::string> seen;
    while (!pending.empty()) {
        const Type& t = *pending.back();
        pending.pop_back();
        if (t.form == Type::Named && t.half()) {
            return true;
        }
        if (t.form == Type::Array && t.element) {
            pending.push_back(t.element.get());
        } else if (const auto* record = c_record(program, t);
                   record && seen.insert(t.name.str()).second) {
            for (const auto& field : record->fields) {
                pending.push_back(&field.type);
            }
        }
    }
    return false;
}
// H3.1c: the `distinct D: T` declaration `t` names, else null.
const Structure* distinct_structure(const Program& program, const Type& t) {
    if (t.form != Type::Named || !program.structures) {
        return nullptr;
    }
    const auto found = program.structures->find(t.name.str());
    return found != program.structures->end() && found->second->distinct ? found->second : nullptr;
}
// R6a.7 slice 3: a `c enum` crosses the C boundary as its integer representation; R6a.9b: so
// does any `distinct D: T` over an integer (bind-c handles, `distinct VkBuffer: u64`).
bool c_distinct_value(const Program& program, const Type& t) {
    const auto* d = distinct_structure(program, t);
    if (!d) {
        return false;
    }
    const auto& repr = d->fields[0].type;
    if (repr.form != Type::Named) {
        return false;
    }
    // R6a.9d: a `pub type F = extern C fn(E)` alias resolves before E's repr field does, so
    // the repr may still be spelled `c_int` (any C scalar name but c_bool is an integer).
    if (!repr.args && program.target) {
        if (const char* fixed = c_scalar_type(*program.target, repr.name.str())) {
            return std::string_view(fixed) != "bool";
        }
    }
    return repr.integer() && repr.bits() <= 64;
}
// H2.3b (spec section 15 Raw memory rule 7, D672): whether every bit pattern of `t` is a valid
// value. Plain = integers, floats, sized arrays of Plain, structs (incl. instances) of all-Plain
// fields with no padding bytes and no destructor; a type parameter is Plain when bounded
// `T: Plain`. Not Plain: bool, char, enums, pointers, references, owners, optionals, results,
// views, void. Inferred from the layout the interface already carries (D673).
// c-raw-mem-ed4: the one rule list; with `why` set it also names the first failing rule for the
// E0832 message (D-C99, editors show it on hover), so plain_type and plain_failure cannot drift.
bool plain_rule(const Program& program, const Type& t, std::set<std::string>& open,
                std::string* why) {
    // Reason text is built only when asked (plain_type runs on hot paths with why == nullptr).
    const auto fail = [&](auto&& reason) {
        if (why) {
            *why = reason();
        }
        return false;
    };
    const auto shown = [&] { return "`" + display_type(t) + "`"; };
    switch (t.form) {
    case Type::Parameter:
        // The param `t` resolved to: the first non-const one of its name (resolve_type_shape's
        // rule), not any same-name param with the bound.
        if (program.type_parameters) {
            for (const auto& p : *program.type_parameters) {
                if (p.name == t.name && !p.const_type) {
                    if (p.plain_bound) {
                        return true;
                    }
                    break;
                }
            }
        }
        return fail([&] { return shown() + " has no `" + display_type(t) + ": Plain` bound"; });
    case Type::Array: {
        if (t.length == Type::unsized) {
            return fail([&] { return "an unsized array view"; });
        }
        std::string inner;
        if (plain_rule(program, *t.element, open, why ? &inner : nullptr)) {
            return true;
        }
        return fail([&] { return "its element " + inner; });
    }
    case Type::Pointer:
    case Type::ConstPointer:
        return fail([&] { return shown() + " is a pointer (not every address is valid)"; });
    case Type::SharedReference:
    case Type::MutableReference:
        return fail([&] { return shown() + " is a reference"; });
    case Type::Interface:
        // R4d d1: only ever behind a reference, never a value of its own.
        return fail([&] { return shown() + " is an interface"; });
    case Type::FnPointer:
        // R4d d2: not every address is a function (as for raw pointers).
        return fail([&] { return shown() + " is a function pointer"; });
    case Type::Owner:
        return fail([&] { return shown() + " is an owner"; });
    case Type::Optional:
        return fail([&] { return shown() + " is an optional (its tag has invalid bit patterns)"; });
    case Type::Result:
        return fail([&] { return shown() + " is a result"; });
    case Type::Named:
        break;
    }
    if (t.integer() || t.floating()) {
        return true;
    }
    if (t.simd()) {
        // H7.3 (D-H7.2): Plain iff no tail padding (`Simd<f32, 3>` is 16 bytes, 12 of data).
        if (simd_layout(t).size * 8 == t.length * static_cast<uint64_t>(t.element->bits())) {
            return true;
        }
        return fail([&] {
            return shown() + " has tail padding (" + std::to_string(t.length) + " lanes in " +
                   std::to_string(simd_layout(t).size) + " bytes)";
        });
    }
    const std::string name = t.name.str();
    if (name == "bool") {
        return fail([&] { return "`bool` has only 2 valid bit patterns"; });
    }
    if (name == "char") {
        return fail([&] {
            return "`char` bit patterns above 0x10FFFF or in the surrogate range are invalid";
        });
    }
    if (name == "void") {
        return fail([&] { return "`void` has no bytes"; });
    }
    // D680: a never-dropped `Uninit<T>` holds poison until assume_init: never Plain, so safe
    // bitcast / bytes_of cannot read it.
    if (t.traits && t.traits->never_drops) {
        return fail([&] { return shown() + " may hold uninitialized bytes until assume_init"; });
    }
    if (t.traits && t.traits->parametric) {
        return fail([&] {
            return shown() + " depends on a type parameter (only concrete instances can be "
                             "Plain)";
        });
    }
    if (!program.structures || program.structures->find(name) == program.structures->end()) {
        return fail([&] {
            return shown() + " is not a struct of Plain fields (enums, views and interfaces have "
                             "invalid bit patterns)";
        });
    }
    const auto& structure = *program.structures->find(name)->second;
    if (structure.destructor) {
        return fail([&] { return shown() + " has a destructor"; });
    }
    if (structure.c_union) {
        // H3.1b3: bytes past the written member are undefined (no padding-free proof).
        return fail([&] { return shown() + " is a c union (members overlap)"; });
    }
    if (!open.insert(name).second) {
        return fail([&] { return shown() + " contains itself by value"; });
    }
    lowering::IrTypes types;
    uint64_t packed = 0;
    std::vector<uint64_t> sizes;
    for (const auto& field : structure.fields) {
        const auto named = [&] {
            return "field `" + field.name + ": " + display_type(field.type) + "`";
        };
        std::set<std::string> layout_open;
        const auto laid = laid_out(types, program, field.type, layout_open);
        std::string inner;
        if (!plain_rule(program, field.type, open, why ? &inner : nullptr)) {
            open.erase(name);
            return fail([&] {
                return named() + (inner.empty() ? std::string(" is not Plain") : ": " + inner);
            });
        }
        if (!laid) {
            open.erase(name);
            return fail([&] { return named() + " has no layout here"; });
        }
        sizes.push_back(types.alloc_size(*laid));
        packed += sizes.back();
    }
    open.erase(name);
    std::set<std::string> layout_open;
    const auto whole = laid_out(types, program, t, layout_open);
    if (!whole) {
        return fail([&] { return shown() + " has no layout here"; });
    }
    // Padding: all-Plain fields have none inside, so any gap shows as a larger struct size.
    const uint64_t size = types.alloc_size(*whole);
    if (layout::has_bitfields(structure)) {
        // H3.3a: a bitfield record is Plain when its fields cover every bit.
        uint64_t bits = 0;
        for (size_t i = 0; i < structure.fields.size(); ++i) {
            const auto width = layout::bit_width(structure.fields[i]);
            bits += width != 0 ? width : sizes[i] * 8;
        }
        if (bits == size * 8) {
            return true;
        }
        return fail(
            [&] { return std::to_string(size * 8 - bits) + " padding bits (bitfield record)"; });
    }
    if (size == packed) {
        return true;
    }
    if (!why) {
        return false;
    }
    // Walk the fields in offset order; the first gap is the reported one.
    std::vector<std::pair<uint64_t, size_t>> placed;
    placed.reserve(structure.fields.size());
    for (size_t i = 0; i < structure.fields.size(); ++i) {
        placed.emplace_back(lowering::field_offset(types, *whole, {i}), i);
    }
    std::sort(placed.begin(), placed.end());
    uint64_t end = 0;
    for (const auto& [offset, index] : placed) {
        if (offset > end) {
            return fail([&] {
                return "padding at offset " + std::to_string(end) + " (" +
                       std::to_string(offset - end) + " bytes before field `" +
                       structure.fields[index].name + "`)";
            });
        }
        end = std::max(end, offset + sizes[index]);
    }
    return fail([&] {
        return "padding at offset " + std::to_string(end) + " (" + std::to_string(size - end) +
               " trailing bytes)";
    });
}
bool plain_type(const Program& program, const Type& t) {
    std::set<std::string> open;
    return plain_rule(program, t, open, nullptr);
}
// c-raw-mem-ed3 (D-C99): why `t` is not Plain, for the E0832 message; empty when it is Plain.
std::string plain_failure(const Program& program, const Type& t) {
    std::set<std::string> open;
    std::string why;
    plain_rule(program, t, open, &why);
    return why;
}
// The E0832 tail: ": <reason>" or nothing.
std::string plain_failure_tail(const Program& program, const Type& t) {
    const std::string reason = plain_failure(program, t);
    return reason.empty() ? std::string() : ": " + reason;
}
// The scope's type parameter `t` names (the innermost, last, non-const one), else null;
// check_instance_bounds and marker_rule read the same one.
const GenericParam* scope_type_parameter(const Program& program, const Type& t) {
    const GenericParam* found = nullptr;
    if (program.type_parameters) {
        for (const auto& p : *program.type_parameters) {
            if (p.name == t.name && !p.const_type) {
                found = &p;
            }
        }
    }
    return found;
}
// (type name, share) pairs whose parts are being checked (marker_rule's coinductive set).
using MarkerOpen = std::set<std::pair<std::string, bool>>;
// H4.1 (spec 12 rules 6-7, memory-model.md E): whether `t` is Share (`share`) or Transfer.
// Structural, computed on demand like Plain: scalars, bool, char, floats, fn pointers and
// payload-free enums have both; raw pointers, InteriorMut, interface references / owners have
// neither; `&T` is Share and Transfer iff T is Share; `&mut T` is Share iff T is Share and
// Transfer iff T is Transfer; owners, arrays, views, optionals, results, struct fields and enum
// payloads (private too, generic instances after substitution) need every part. A declaration's
// `impl unsafe Share` / `impl unsafe Transfer` grants it for every instance. A type reached again
// while its own fields are checked counts as holding the marker (coinductive, like Rust's auto
// traits): the other parts decide. `why` (when asked) gets the path to the first failing part.
bool marker_rule(const Program& program, const Type& t, bool share, MarkerOpen& open,
                 std::string* why) {
    const auto fail = [&](auto&& reason) {
        if (why) {
            *why = reason();
        }
        return false;
    };
    const auto shown = [&] { return "`" + display_type(t) + "`"; };
    const char* marker = share ? "Share" : "Transfer";
    switch (t.form) {
    case Type::Parameter:
        if (const auto* p = scope_type_parameter(program, t);
            p && (share ? p->share_bound : p->transfer_bound)) {
            return true;
        }
        return fail(
            [&] { return shown() + " has no `" + display_type(t) + ": " + marker + "` bound"; });
    case Type::Pointer:
    case Type::ConstPointer:
        return fail([&] { return shown() + " is a raw pointer"; });
    case Type::Interface:
        return fail([&] { return shown() + " is an interface (dynamic type unknown)"; });
    case Type::FnPointer:
        return true;
    case Type::SharedReference:
    case Type::MutableReference: {
        if (t.element->form == Type::Interface) {
            return fail([&] { return shown() + " is an interface reference"; });
        }
        // `&T`: both need T Share; `&mut T`: the same marker of T.
        const bool inner_share = share || t.form == Type::SharedReference;
        std::string inner;
        if (marker_rule(program, *t.element, inner_share, open, why ? &inner : nullptr)) {
            return true;
        }
        return fail([&] { return "its referent " + inner; });
    }
    case Type::Owner:
        if (t.element->form == Type::Interface) {
            return fail([&] { return shown() + " owns an interface value"; });
        }
        [[fallthrough]];
    case Type::Array:
    case Type::Optional: {
        std::string inner;
        if (marker_rule(program, *t.element, share, open, why ? &inner : nullptr)) {
            return true;
        }
        return fail([&] { return "its element " + inner; });
    }
    case Type::Result: {
        std::string inner;
        if (!marker_rule(program, *t.element, share, open, why ? &inner : nullptr)) {
            return fail([&] { return "its value " + inner; });
        }
        if (!marker_rule(program, *t.error, share, open, why ? &inner : nullptr)) {
            return fail([&] { return "its error " + inner; });
        }
        return true;
    }
    case Type::Named:
        break;
    }
    if (t.traits && t.traits->interior_root) {
        return fail([&] { return shown() + " is InteriorMut (mutable behind `&`)"; });
    }
    const std::string name = t.name.str();
    const auto fields_hold = [&](const std::vector<Field>& fields, const std::string& owner) {
        for (const auto& field : fields) {
            std::string inner;
            if (!marker_rule(program, field.type, share, open, why ? &inner : nullptr)) {
                return fail([&] {
                    std::string text = "`";
                    text += owner;
                    text += '.';
                    text += field.name;
                    text += ": ";
                    text += display_type(field.type);
                    text += "` -> ";
                    text += inner;
                    return text;
                });
            }
        }
        return true;
    };
    // H4.1b: an opt-in holds for every instance (no needs) or for one whose arguments have the
    // markers the conditional statement's head names; an unmet need fails, no field fallback.
    const auto override_holds = [&](const std::vector<GenericParam>& generics,
                                    const std::vector<uint8_t>& needs,
                                    const std::vector<Type>& args) {
        for (size_t i = 0; i < needs.size() && i < args.size(); ++i) {
            for (const bool need_share : {true, false}) {
                if (!(needs[i] & (need_share ? marker_need_share : marker_need_transfer))) {
                    continue;
                }
                std::string inner;
                if (!marker_rule(program, args[i], need_share, open, why ? &inner : nullptr)) {
                    return fail([&] {
                        std::string text = shown();
                        text += " opts in only when its parameter '";
                        text += i < generics.size() ? generics[i].name : std::string("?");
                        text += need_share ? "' is Share" : "' is Transfer";
                        text += "; its argument ";
                        text += inner;
                        return text;
                    });
                }
            }
        }
        return true;
    };
    if (program.structures) {
        if (auto found = program.structures->find(name); found != program.structures->end()) {
            const auto& s = *found->second;
            const auto* root = s.instance_of ? s.instance_of : &s;
            if (share ? root->unsafe_share : root->unsafe_transfer) {
                return override_holds(root->generics,
                                      share ? root->share_needs : root->transfer_needs,
                                      s.instance_args);
            }
            if (!open.insert({name, share}).second) {
                return true;
            }
            const bool holds = fields_hold(s.fields, display_type(t));
            open.erase({name, share});
            return holds;
        }
    }
    if (program.enumerations) {
        if (auto found = program.enumerations->find(name); found != program.enumerations->end()) {
            const auto& e = *found->second;
            const auto* root = e.instance_of ? e.instance_of : &e;
            if (share ? root->unsafe_share : root->unsafe_transfer) {
                return override_holds(root->generics,
                                      share ? root->share_needs : root->transfer_needs,
                                      e.instance_args);
            }
            if (!open.insert({name, share}).second) {
                return true;
            }
            bool holds = true;
            for (const auto& variant : e.variants) {
                if (!fields_hold(variant.fields, display_type(t) + "." + variant.name)) {
                    holds = false;
                    break;
                }
            }
            open.erase({name, share});
            return holds;
        }
    }
    // Scalars, bool, char, void and the other builtin leaves.
    return true;
}
bool marker_type(const Program& program, const Type& t, bool share) {
    MarkerOpen open;
    return marker_rule(program, t, share, open, nullptr);
}
// The E0863 tail: ": <path to the failing part>" or nothing.
std::string marker_failure_tail(const Program& program, const Type& t, bool share) {
    MarkerOpen open;
    std::string why;
    marker_rule(program, t, share, open, &why);
    return why.empty() ? std::string() : ": " + why;
}
// The unmet-bound message tail for the builtin structural bounds (Plain, Share, Transfer).
std::string bound_failure_tail(const Program& program, const std::string& bound_name,
                               const Type& argument) {
    if (bound_name == "Plain") {
        return plain_failure_tail(program, argument);
    }
    if (bound_name == "Share" || bound_name == "Transfer") {
        return marker_failure_tail(program, argument, bound_name == "Share");
    }
    return {};
}
// SA.6: a `/// help: <text>` line in a function's doc block is its own unmet-bound hint
// ("; <text>"), so std says what to call instead without a checker name check
// (`fn Cell<T: Copy>.get`: "use `replace` or `into_inner`"). Empty when it has none.
// The checker sees no attached docs (doc tooling attaches them), so the `///` block is read
// from the source lines directly above the declaration.
std::string declared_bound_help(const Program& program, const Function& f) {
    constexpr std::string_view tag = "/// help: ";
    for (const auto& unit : program.units) {
        const std::string_view text = unit->source->text;
        for (const auto& declared : unit->module.functions) {
            if (declared.name != f.name || declared.span.start != f.span.start ||
                f.span.start > text.size()) {
                continue;
            }
            size_t end = text.rfind('\n', f.span.start == 0 ? 0 : f.span.start - 1);
            while (end != std::string_view::npos && end > 0) {
                const size_t begin = text.rfind('\n', end - 1);
                const size_t from = begin == std::string_view::npos ? 0 : begin + 1;
                auto line = text.substr(from, end - from);
                line.remove_prefix(std::min(line.find_first_not_of(" \t"), line.size()));
                if (line.ends_with('\r')) {
                    line.remove_suffix(1);
                }
                if (!line.starts_with("///")) {
                    break;
                }
                if (line.starts_with(tag)) {
                    std::string hint = "; ";
                    hint += line.substr(tag.size());
                    return hint;
                }
                end = begin;
            }
            return {};
        }
    }
    return {};
}
// R5c.1 X2 (collections-r5c.md): the E0414 tail for a nominal type that lacks an interface
// bound: how to declare it (Crux has no derive): "; add `struct P impl ops::Eq;` + `fn P.eq`".
// Empty for generic instances, built-in types and interfaces without requirements.
std::string missing_bound_hint(const Program& program, const Type& argument,
                               const Interface* interface) {
    if (!interface || interface->requirements.empty() || argument.form != Type::Named ||
        argument.args) {
        return {};
    }
    const char* keyword = nullptr;
    if (const auto found = program.structures->find(argument.name);
        found != program.structures->end() && !found->second->instance_of) {
        keyword = "struct ";
    } else if (program.enumerations->contains(argument.name)) {
        keyword = "enum ";
    }
    if (!keyword) {
        return {};
    }
    std::string type = argument.name;
    type = type.substr(type.rfind('.') + 1);
    std::string path = interface->module_name;
    path = path.substr(path.rfind('.') + 1);
    path += "::";
    path += interface->name;
    std::string method = interface->requirements[0].name;
    method = method.substr(method.rfind('.') + 1);
    std::string hint = "; add `";
    hint += keyword;
    hint += type;
    hint += " impl ";
    hint += path;
    hint += "` and `fn ";
    hint += type;
    hint += '.';
    hint += method;
    hint += "(..)`";
    return hint;
}
// D671: `memory::size_of` / `align_of` / `offset_of` named by a call, else empty.
std::optional<std::string> layout_query_name(Program& program, Unit& unit, const Expr& e) {
    if (e.kind != Expr::Call) {
        return std::nullopt;
    }
    const auto selected = module_member(program, unit, e.text);
    if (!selected || !is_memory_module(selected->first->name)) {
        return std::nullopt;
    }
    const auto& name = selected->second;
    if (name != "size_of" && name != "align_of" && name != "offset_of") {
        return std::nullopt;
    }
    return name;
}
// `memory::offset_of<T>(.field.path)` (spec section 13, D669): the byte offset of a nested
// struct field from the shared layout walker (field_offset). The path is field names only,
// through by-value structs (generic instances too): a step into a reference, pointer, view,
// enum, array or scalar, an unknown field or a non-path operand is E0834; a private field is
// E0111 like `x.f`; a type not laid out here (a generic `T`) is E0834.
uint64_t offset_path(const Program& program, const Unit& unit, const Type& root, const Expr& call) {
    auto& source = *unit.source;
    if (call.args.size() != 1) {
        source.fail("E0834", "memory::offset_of<T>(.field.path) takes one field path", call.span);
    }
    std::vector<std::pair<std::string, Span>> path;
    const Expr* step = call.args[0].get();
    while (step->kind == Expr::Member) {
        path.emplace_back(step->text, step->span);
        step = step->args[0].get();
    }
    if (step->kind != Expr::Variant || !step->text.starts_with('.') || !step->args.empty() ||
        step->parenthesized) {
        source.fail("E0834", "offset_of needs a field path `.field.path`", call.args[0]->span);
    }
    path.emplace_back(step->text.substr(1), step->span);
    std::reverse(path.begin(), path.end());
    Type at = root;
    std::vector<size_t> indices;
    std::vector<Type> parents; // the record type each path step indexes
    for (const auto& [name, span] : path) {
        const auto found =
            at.form == Type::Named ? program.structures->find(at.name) : program.structures->end();
        if (found == program.structures->end()) {
            source.fail("E0834",
                        "offset_of path steps into `" + display_type(at) +
                            "`, which is not a struct; the path never goes through references, "
                            "pointers, views, enums or arrays",
                        span);
        }
        const auto& structure = *found->second;
        const auto& fields = structure.fields;
        const auto field = std::find_if(fields.begin(), fields.end(),
                                        [&](const Field& f) { return f.name == name; });
        if (field == fields.end()) {
            source.fail("E0834",
                        "offset_of path: unknown field '" + name + "' on " + display_type(at),
                        span);
        }
        if (structure.module_name != unit.module.name &&
            (!structure.public_symbol || !field->public_symbol)) {
            source.fail("E0111",
                        "field '" + name + "' is private to module " + structure.module_name, span);
        }
        if (layout::bit_width(*field) != 0) {
            source.fail("E0834",
                        "offset_of path names bitfield '" + name +
                            "', which has no byte offset of its own (D-C59)",
                        span);
        }
        indices.push_back(static_cast<size_t>(field - fields.begin()));
        parents.push_back(at);
        at = field->type;
    }
    lowering::IrTypes types;
    std::set<std::string> open;
    const auto laid = laid_out(types, program, root, open);
    if (!laid) {
        source.fail("E0834",
                    "offset_of needs a laid-out struct; `" + display_type(root) +
                        "` is not one here (a generic parameter answers per instance only for "
                        "size_of / align_of)",
                    call.span);
    }
    // H3.3a: a bitfield record's bytes are opaque to field_offset; the engine places its fields.
    const auto bitfield_record = [&](const Type& t) -> const Structure* {
        const auto found = program.structures->find(t.name);
        return found != program.structures->end() && !found->second->c_union &&
                       layout::has_bitfields(*found->second)
                   ? found->second
                   : nullptr;
    };
    if (std::none_of(parents.begin(), parents.end(), [&](const Type& t) {
            return c_union_type(program, t) || bitfield_record(t);
        })) {
        return lowering::field_offset(types, *laid, indices);
    }
    // H3.1b3: a `c union` member sits at offset 0; the other steps add their struct offset.
    uint64_t offset = 0;
    for (size_t i = 0; i < parents.size(); ++i) {
        if (c_union_type(program, parents[i])) {
            continue;
        }
        if (const auto* record = bitfield_record(parents[i])) {
            std::vector<StorageLayout> own;
            own.reserve(record->fields.size());
            for (const auto& member : record->fields) {
                std::set<std::string> member_open;
                const auto shape = laid_out(types, program, member.type, member_open);
                own.push_back(
                    layout::field_layout({types.alloc_size(*shape), types.alignment(*shape)},
                                         *record, member, *program.target));
            }
            offset += layout::c_struct_places(*record, own, *program.target)
                          .fields[indices[i]]
                          .byte_offset;
            continue;
        }
        std::set<std::string> step_open;
        const auto parent = laid_out(types, program, parents[i], step_open);
        offset += lowering::field_offset(types, *parent, {indices[i]});
    }
    return offset;
}
// c5 slice 7 (D484): a const argument of a generic type's instance (`Buf<u8, 4>`) is kept in
// the instance's args as a Named type spelled by its decimal value (no type name starts with
// a digit or '-'), so names, link names and lookups treat it like any other argument.
bool const_argument(const Type& t) {
    if (t.form != Type::Named) {
        return false;
    }
    const auto& n = t.name;
    return !n.empty() && (n[0] == '-' || (n[0] >= '0' && n[0] <= '9'));
}
Wide const_argument_value(const Type& t) {
    const std::string text = t.name.str();
    const bool negative = text[0] == '-';
    Wide value = 0;
    for (size_t i = negative ? 1 : 0; i < text.size(); ++i) {
        value = value * 10 + (text[i] - '0');
    }
    return negative ? -value : value;
}
std::string const_argument_text(Wide value) {
    const bool negative = value < 0;
    if (negative) {
        value = -value;
    }
    std::string digits;
    do {
        digits.insert(digits.begin(), static_cast<char>('0' + static_cast<int>(value % 10)));
        value /= 10;
    } while (value != 0);
    return negative ? "-" + digits : digits;
}
// The const parameter `name` in scope (a generic type's own fields or an instance's), if any.
const GenericParam* const_parameter(const Program& program, std::string_view name) {
    if (!program.type_parameters) {
        return nullptr;
    }
    for (const auto& p : *program.type_parameters) {
        if (p.const_type && p.name == name) {
            return &p;
        }
    }
    return nullptr;
}
// Folds an array length: integer literals, integer const items, layout queries (D671) and
// + - * / with parentheses. Every operand and intermediate stays in [0, 2^64); recursion is
// bounded by the parser's expression depth limit.
// Set when a fold reached a template's own const parameter (placeholder 1): arithmetic over it
// is checked per instance, not on the template (`u8[N - 2]` is valid for N >= 2).
thread_local bool fold_placeholder = false;
// Top-level fold entries clear the flag and restore it on exit, so a fold that reaches a bare
// const-parameter leaf (no Unary / Binary around it) never leaks the flag into a later fold.
struct PlaceholderScope {
    bool saved = std::exchange(fold_placeholder, false);
    PlaceholderScope() = default;
    PlaceholderScope(const PlaceholderScope&) = delete;
    PlaceholderScope& operator=(const PlaceholderScope&) = delete;
    ~PlaceholderScope() {
        fold_placeholder = saved;
    }
};
Wide fold_length_value(Program& program, Unit& unit, const Expr& e, const LocalNames* locals) {
    auto& source = *unit.source;
    auto invalid = [&](const std::string& what) {
        source.fail("E0501", "invalid array length arithmetic: " + what, e.span);
    };
    const Wide limit = (Wide{1} << 64) - 1;
    switch (e.kind) {
    case Expr::Integer: {
        if (e.literal == Expr::Literal::Text || e.literal == Expr::Literal::Bytes ||
            e.literal == Expr::Literal::CText || e.literal == Expr::Literal::WText) {
            source.fail("E0102", "an array length must be an integer, not a string literal",
                        e.span);
        }
        // HX1.4: a char / byte literal is not a count (its scalar was folded as the length).
        if (e.literal == Expr::Literal::Char || e.literal == Expr::Literal::Byte) {
            source.fail("E0102", "an array length must be an integer, not a character literal",
                        e.span);
        }
        const auto& text = e.text;
        unsigned base = 10;
        size_t at = 0;
        if (text.starts_with("0x") || text.starts_with("0b")) {
            base = text[1] == 'x' ? 16 : 2;
            at = 2;
        }
        if (at == text.size()) {
            source.fail("E0003", "integer literal requires digits", e.span);
        }
        Wide value = 0;
        bool previous_digit = false;
        for (; at < text.size(); ++at) {
            const char c = text[at];
            if (c == '_') {
                if (!previous_digit || at + 1 == text.size()) {
                    source.fail("E0003", "numeric separators must occur between digits", e.span);
                }
                previous_digit = false;
                continue;
            }
            const unsigned digit = c >= '0' && c <= '9'   ? static_cast<unsigned>(c - '0')
                                   : c >= 'a' && c <= 'f' ? static_cast<unsigned>(c - 'a' + 10)
                                   : c >= 'A' && c <= 'F' ? static_cast<unsigned>(c - 'A' + 10)
                                                          : 99;
            if (digit >= base) {
                source.fail("E0003", "invalid array length literal", e.span);
            }
            value = value * base + digit;
            if (value > limit) {
                invalid("literal exceeds 2^64 - 1");
            }
            previous_digit = true;
        }
        return value;
    }
    case Expr::Name: {
        if (const auto* p = const_parameter(program, e.text)) {
            // D484: an instance's const argument; the template's own field check (a parametric
            // leaf) folds a placeholder 1 so `T[N]` checks its element type once.
            if (!const_argument(p->type)) {
                fold_placeholder = true;
                return 1;
            }
            const Wide value = const_argument_value(p->type);
            if (value < 0) {
                invalid("const parameter '" + e.text + "' is negative");
            }
            return value;
        }
        const auto root = e.text.substr(0, e.text.find('.'));
        if (locals && (*locals)(root)) {
            source.fail("E0102",
                        "array lengths name const items; '" + root + "' is a local binding",
                        e.span);
        }
        Module* target = &unit.module;
        std::string member = e.text;
        if (auto selected = module_member(program, unit, e.text)) {
            target = selected->first;
            member = selected->second;
        } else if (e.text.find('.') != std::string::npos) {
            source.fail("E0110", "unknown module qualification in array length '" + e.text + "'",
                        e.span);
        }
        if (const Constant* found = find_constant(*target, member)) {
            const Constant& constant = *found;
            if (target != &unit.module && !constant.public_symbol) {
                source.fail("E0111",
                            "constant '" + e.text + "' is private to module " + target->name,
                            e.span);
            }
            if (constant.poisoned) {
                throw Poisoned{};
            }
            if (!constant.expr->constant) {
                source.fail("E0102",
                            "array length constant '" + e.text +
                                "' must be declared before use with an integer value",
                            e.span);
            }
            if (!constant.type.integer()) {
                source.fail("E0102",
                            "array length constant '" + e.text + "' must have an integer type",
                            e.span);
            }
            const Wide value = *constant.expr->constant;
            if (value < 0) {
                invalid("constant '" + e.text + "' is negative");
            }
            return value;
        }
        source.fail("E0100", "unknown constant '" + e.text + "' in array length", e.span);
    }
    case Expr::Unary:
        if (e.text == "-") {
            const bool outer = std::exchange(fold_placeholder, false);
            const Wide value = fold_length_value(program, unit, *e.args[0], locals);
            const bool parametric = fold_placeholder;
            fold_placeholder = outer || parametric;
            if (value != 0 && !parametric) {
                invalid("negative result");
            }
            return 0;
        }
        break;
    case Expr::Binary: {
        const auto& op = e.text;
        if (op != "+" && op != "-" && op != "*" && op != "/") {
            break;
        }
        const bool outer = std::exchange(fold_placeholder, false);
        const Wide a = fold_length_value(program, unit, *e.args[0], locals);
        const Wide b = fold_length_value(program, unit, *e.args[1], locals);
        const bool parametric = fold_placeholder;
        fold_placeholder = outer || parametric;
        if (parametric) {
            return 1; // template placeholder: the instance folds the real length
        }
        if (op == "+") {
            if (a + b > limit) {
                invalid("overflow");
            }
            return a + b;
        }
        if (op == "-") {
            if (a < b) {
                invalid("negative result");
            }
            return a - b;
        }
        if (op == "*") {
            if (b != 0 && a > limit / b) {
                invalid("overflow");
            }
            return a * b;
        }
        if (b == 0) {
            invalid("division by zero");
        }
        return a / b;
    }
    case Expr::Call:
        if (const auto query = layout_query_name(program, unit, e)) {
            // D671: struct fields and signatures resolve in these phases, so no layout yet.
            if (program.checking_phase == Program::phase_constants ||
                program.checking_phase == Program::phase_signatures) {
                source.fail("E0901",
                            "memory::" + *query +
                                " in a struct field or signature array length is not "
                                "implemented (fields resolve before layouts); use it in a "
                                "body or a const item",
                            e.span);
            }
            if (!e.type_args || e.type_args->size() != 1 || (*e.type_args)[0].value) {
                source.fail("E0102", "memory::" + *query + " takes one type argument", e.span);
            }
            const Type t =
                resolve_type(program, unit, (*e.type_args)[0].type, (*e.type_args)[0].span, locals);
            if (*query == "offset_of") {
                return Wide(offset_path(program, unit, t, e));
            }
            if (!e.args.empty()) {
                source.fail("E0102", "memory::" + *query + "<T>() takes no arguments", e.span);
            }
            lowering::IrTypes types;
            std::set<std::string> open;
            const auto laid = laid_out(types, program, t, open);
            if (!laid) {
                source.fail("E0102",
                            "memory::" + *query + "<" + display_type(t) +
                                ">() is not a constant here (a sized, concrete type is needed)",
                            e.span);
            }
            return Wide(*query == "size_of" ? types.alloc_size(*laid) : types.alignment(*laid));
        }
        [[fallthrough]];
    case Expr::MethodCall:
        source.fail("E0901",
                    "array lengths cannot call functions; const fn evaluation is not implemented",
                    e.span);
    default:
        break;
    }
    source.fail("E0102",
                "array length must be a constant expression of integer literals, const names and "
                "+ - * /",
                e.span);
}
uint64_t fold_length(Program& program, Unit& unit, const Expr& e, const LocalNames* locals) {
    const PlaceholderScope placeholder_scope;
    const Wide value = fold_length_value(program, unit, e, locals);
    // Representation bound: lowering indexes and counts elements in i64.
    if (value > Wide{INT64_MAX}) {
        unit.source->fail("E0002", "array length exceeds 2^63 - 1 elements (64-bit signed index)",
                          e.span);
    }
    return static_cast<uint64_t>(value);
}
Type resolve_type(Program& program, Unit& unit, const Type& type, Span span,
                  const LocalNames* locals = nullptr);
// Aliases make short source expand to large types, so resolved types are bounded: structural
// depth and resolve_type recursion (lazy alias chains nest resolutions) and alias chain length
// by stack-derived guards (depth_limits), and the text of distinct type names (which spell out
// the whole tree, e.g. doubling `type B = Result<A, A>` chains) by a budget relative to the
// program's source (Program::type_name_budget). Alias uses are interned and cost O(1).
constexpr size_t type_name_bytes_per_source_byte = Program::type_name_bytes_per_source_byte;
// What this check (and, for a root recheck, the checks before it: D243) spent on distinct type
// names. Interning is per thread; a lookup on another thread (editor navigation) sees no spend.
size_t type_names_spent(const Program& program) {
    const size_t now = interned_type_name_bytes();
    const size_t own =
        now >= program.type_name_bytes_start ? now - program.type_name_bytes_start : 0;
    return own > SIZE_MAX - program.type_name_bytes_prior ? SIZE_MAX
                                                          : program.type_name_bytes_prior + own;
}
// Spends `amount` positions of the result budget; units[0]'s share is kept apart so a root
// recheck can give it back (D243).
void spend_result_positions(Program& program, const Source& source, size_t amount) {
    const auto add = [](size_t a, size_t b) { return a > SIZE_MAX - b ? SIZE_MAX : a + b; };
    program.alias_result_positions = add(program.alias_result_positions, amount);
    if (!program.units.empty() && program.units[0]->source == &source) {
        program.root_result_positions = add(program.root_result_positions, amount);
    }
}
// Same type and the same alias spellings throughout (display only, so operator== ignores them).
// Shared subtrees (element and error may name the same type) are compared once per (a, b)
// pair: a pair seen before either matched or is being compared further up, where a mismatch
// already decides the answer, so the walk is linear in the distinct pairs.
bool same_spellings(const Type& a, const Type& b,
                    std::set<std::pair<const Type*, const Type*>>& seen) {
    if (&a == &b || !seen.emplace(&a, &b).second) {
        return true;
    }
    if (a.form != b.form || a.name != b.name || a.spelling != b.spelling ||
        a.length_text != b.length_text || !a.element != !b.element || !a.error != !b.error) {
        return false;
    }
    return (!a.element || same_spellings(*a.element, *b.element, seen)) &&
           (!a.error || same_spellings(*a.error, *b.error, seen));
}
bool same_spellings(const Type& a, const Type& b) {
    // Fast path: a leaf pair (no element, no error: most types) compares its own fields only;
    // the set is built just for nested types, where shared subtrees need it.
    if (&a == &b) {
        return true;
    }
    if (!a.element && !a.error && !b.element && !b.error) {
        return a.form == b.form && a.name == b.name && a.spelling == b.spelling &&
               a.length_text == b.length_text;
    }
    std::set<std::pair<const Type*, const Type*>> seen;
    return same_spellings(a, b, seen);
}
size_t type_nesting_limit() {
    return depth_limits().type;
}
std::string type_nesting_message() {
    return "type nesting exceeds the compiler's stack-derived limit of " +
           std::to_string(type_nesting_limit()) + " levels, including expanded type aliases";
}
// Canonical, length-prefixed spelling of a resolved type for instance mangling (D116): form,
// then the leaf name / array length / children, so distinct types never share an encoding.
void canonical_type_text(const Type& t, std::string& out) {
    out += std::to_string(static_cast<int>(t.form));
    if (t.form == Type::Named || t.form == Type::Parameter) {
        out += 'N' + std::to_string(t.name.size()) + ':';
        out.append(t.name);
        return;
    }
    if (t.form == Type::Array) {
        out += 'A' + std::to_string(t.length) + ':';
    }
    if (t.element) {
        canonical_type_text(*t.element, out);
    }
    if (t.error) {
        canonical_type_text(*t.error, out);
    }
}
} // namespace
} // namespace crux
std::string crux::instance_link_name(const std::string& base, const std::vector<Type>& args) {
    std::string text = "crux-instance-1\n" + std::to_string(args.size()) + ';';
    for (const auto& argument : args) {
        canonical_type_text(argument, text);
        text += ';';
    }
    return base + "$g" + to_hex(hash_bytes(text)).substr(0, 32);
}
namespace crux {
namespace {
// L4: the type of `@build::embed(...)`: a shared view of static bytes.
Type embed_bytes_type() {
    return Type::compose(Type::SharedReference, Type::array(Type{"u8"}, Type::unsized));
}
Unit& owner_unit(Program& program, const Module& module) {
    for (auto& unit : program.units) {
        if (&unit->module == &module) {
            return *unit;
        }
    }
    throw std::logic_error("type alias module has no unit");
}
// The type alias that `name` spells from `unit` (a local, imported or qualified one) with its
// defining unit; a private alias of another module is not visible. Resolves and reports nothing.
struct VisibleAlias {
    const Unit& owner;
    const TypeAlias& alias;
};
std::optional<VisibleAlias> visible_alias(Program& program, Unit& unit, const std::string& name) {
    Module* target = &unit.module;
    std::string member = name;
    if (auto selected = module_member(program, unit, name)) {
        target = selected->first;
        member = selected->second;
    } else if (name.find('.') != std::string::npos) {
        return {};
    }
    if (!target->alias_index) {
        return {};
    }
    const auto* alias = find_alias(*target, member);
    if (!alias || (target != &unit.module && !alias->public_symbol)) {
        return {};
    }
    return VisibleAlias{owner_unit(program, *target), *alias};
}
// Diagnostics show both spellings of an aliased type (top level only): `Bytes (= u8[4])`.
std::string display(const Type& type) {
    // display_type: the user's spelling (`StringView`, `Slice<u8>`), never the internal
    // `std.string.StringView` / `&u8[]` identity.
    return type.spelling.empty() ? display_type(type)
                                 : type.spelling + " (= " + display_type(type) + ")";
}
size_t type_depth(const Type& type) {
    size_t depth = 0;
    if (type.element) {
        depth = type_depth(*type.element);
    }
    if (type.error) {
        depth = std::max(depth, type_depth(*type.error));
    }
    return depth + 1;
}
// Structural result positions of a type with multiplicity (nominal types are spelled in source,
// so they are not alias amplification), memoized per distinct type: O(distinct nodes).
size_t result_positions(Program& program, const Type& type) {
    if (type.form == Type::Named || type.form == Type::Parameter) {
        return 0;
    }
    if (!program.result_position_memo) {
        program.result_position_memo =
            std::make_unique<std::unordered_map<const std::string*, std::pair<TypeName, size_t>>>();
    }
    auto& memo = *program.result_position_memo;
    if (auto found = memo.find(type.name.identity()); found != memo.end()) {
        return found->second.second;
    }
    size_t count = type.form == Type::Result ? 1 : 0;
    auto add = [&](size_t more) { count = more > SIZE_MAX - count ? SIZE_MAX : count + more; };
    if (type.element) {
        add(result_positions(program, *type.element));
    }
    if (type.error) {
        add(result_positions(program, *type.error));
    }
    memo.emplace(type.name.identity(), std::pair{type.name, count});
    return count;
}
void finish_alias(Program& program, Unit& owner, TypeAlias& alias, size_t outer_level);
// Resolves an alias target once, in its declaring unit (imports and constants are the
// declaring module's). Diagnostics point at the declaration.
void resolve_alias(Program& program, Unit& owner, TypeAlias& alias) {
    if (alias.resolved) {
        return;
    }
    if (alias.active) {
        owner.source->fail("E0102", "cyclic type alias '" + alias.name + "'", alias.span);
    }
    if (alias.poisoned) {
        throw Poisoned{};
    }
    alias.active = true;
    const auto outer_level = std::exchange(program.alias_level, 0);
    try {
        finish_alias(program, owner, alias, outer_level);
    } catch (...) {
        // Poisoned (D201): uses abort silently, and the stale `active` mark cannot later
        // report a cycle that is not there.
        alias.active = false;
        alias.poisoned = true;
        program.alias_level = outer_level;
        throw;
    }
}
void finish_alias(Program& program, Unit& owner, TypeAlias& alias, size_t outer_level) {
    // Scoped like resolve_type's Nesting: a diagnostic thrown from the target must not leave
    // later uses uncharged (recovery continues with other declarations).
    struct Resolving {
        size_t& count;
        explicit Resolving(size_t& value) : count(++value) {}
        Resolving(const Resolving&) = delete;
        Resolving& operator=(const Resolving&) = delete;
        ~Resolving() {
            --count;
        }
    };
    auto resolved = [&] {
        Resolving resolving{program.alias_targets_resolving};
        // A generic alias's template target checks once with its parameters opaque
        // (D474); uses expand it per argument set (expand_generic_alias).
        const auto* outer = program.type_parameters;
        // A module-level alias never sees outer fn / alias parameters, so a non-generic alias
        // resolved on demand from a generic alias's check clears them.
        program.type_parameters = alias.generics.empty() ? nullptr : &alias.generics;
        struct Restore {
            Program& program;
            const std::vector<GenericParam>* outer;
            Restore(Program& p, const std::vector<GenericParam>* o) : program(p), outer(o) {}
            Restore(const Restore&) = delete;
            Restore& operator=(const Restore&) = delete;
            ~Restore() {
                program.type_parameters = outer;
            }
        } restore{program, outer};
        return resolve_type(program, owner, alias.target, alias.span);
    }();
    alias.level = program.alias_level + 1;
    program.alias_level = outer_level;
    if (const auto limit = depth_limits().alias; alias.level > limit) {
        owner.source->fail("E0002",
                           "type alias chain exceeds the compiler's stack-derived limit of " +
                               std::to_string(limit),
                           alias.span);
    }
    alias.depth = type_depth(resolved);
    if (alias.depth > type_nesting_limit()) {
        owner.source->fail("E0002", type_nesting_message(), alias.span);
    }
    resolved.spelling.clear();
    alias.result_positions = result_positions(program, resolved);
    alias.resolved = std::move(resolved);
    alias.active = false;
}
bool type_mentions_parameter(const Type& t) {
    return t.form == Type::Parameter || (t.traits && t.traits->parametric) ||
           (t.element && type_mentions_parameter(*t.element)) ||
           (t.error && type_mentions_parameter(*t.error));
}
// SA.12: whether `text` holds the identifier `name` as a whole token (`Fn(): T`, `T.Item`).
bool names_token(std::string_view text, std::string_view name) {
    const auto word = [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
    };
    for (size_t at = text.find(name); at != std::string_view::npos; at = text.find(name, at + 1)) {
        const size_t end = at + name.size();
        if ((at == 0 || !word(text[at - 1])) && (end == text.size() || !word(text[end]))) {
            return true;
        }
    }
    return false;
}
// SA.12 (D-C314, D-C315): whether a parameter typed `t` may hand the callee a value of the ref
// type parameter `name`: `t` mentions it (also as `name.X`), a bounded or unknown type
// parameter (an `Fn(): T` bound), an interface / fn type naming it, or is a parametric
// aggregate (no position map: counts). Conservative: a false positive only refuses more.
// `strict` (a dest referent): only `name` itself, no other parameter, counts.
bool may_deliver(const Type& t, const Function& f, std::string_view name, bool strict = false) {
    if (t.form == Type::Parameter) {
        const std::string_view text = t.name.str();
        if (names_token(text, name)) {
            return true;
        }
        const auto found = std::find_if(f.generics.begin(), f.generics.end(),
                                        [&](const GenericParam& g) { return g.name == text; });
        return !strict && (found == f.generics.end() || !found->bounds.empty());
    }
    if ((t.form == Type::Interface || t.form == Type::FnPointer) &&
        names_token(t.name.str(), name)) {
        return true;
    }
    if (t.traits && t.traits->parametric) {
        return true;
    }
    if (t.params) {
        for (const auto& param : *t.params) {
            if (may_deliver(param, f, name, strict)) {
                return true;
            }
        }
    }
    return (t.element && may_deliver(*t.element, f, name, strict)) ||
           (t.error && may_deliver(*t.error, f, name, strict));
}
// SA.12 (D-C314): the store plan of `f`, from its declared signature only (no names): per
// `&mut` parameter whose referent is (exact) or mentions a ref type parameter `T`, the other
// parameters that may deliver a `T`.
StorePlan store_plan(const Function& f) {
    std::vector<StoreInto> plan;
    for (size_t d = 0; d < f.parameters.size(); ++d) {
        const auto& type = f.parameters[d].type;
        if (type.form != Type::MutableReference) {
            continue;
        }
        const Type& referent = *type.element;
        for (const auto& generic : f.generics) {
            // An `Fn`-family bound implies `ref` (spec 6), seen on the parameter's type.
            if (!generic.ref && !generic.type.borrow_parameter()) {
                continue;
            }
            const auto named = [&](const Type& t) {
                return t.form == Type::Parameter && t.name.str() == generic.name;
            };
            const bool exact = named(referent);
            if (!exact && !may_deliver(referent, f, generic.name, true)) {
                continue;
            }
            StoreInto entry{{}, d, exact};
            for (size_t s = 0; s < f.parameters.size(); ++s) {
                const auto& source = f.parameters[s].type;
                if (s == d || !may_deliver(source, f, generic.name)) {
                    continue;
                }
                auto kind = StoreInto::Other;
                if (exact && named(source)) {
                    kind = StoreInto::Value;
                } else if (exact && source.reference() && named(*source.element)) {
                    kind = StoreInto::Referent;
                }
                entry.sources.push_back({s, kind});
            }
            if (!entry.sources.empty()) {
                plan.push_back(std::move(entry));
            }
        }
    }
    if (plan.empty()) {
        return nullptr;
    }
    return std::make_shared<const std::vector<StoreInto>>(std::move(plan));
}
// R4c c5: the generic struct / enum template a type path names (no reports; nulls when the
// path names something else).
std::pair<Structure*, Enumeration*> find_template(Program& program, Unit& unit,
                                                  const std::string& name, Module** owner) {
    Module* target = &unit.module;
    std::string member = name;
    if (auto selected = module_member(program, unit, member)) {
        target = selected->first;
        member = selected->second;
    } else if (member.find('.') != std::string::npos) {
        return {};
    }
    *owner = target;
    const auto key = target->name + "." + member;
    if (auto s = program.structures->find(key);
        s != program.structures->end() && !s->second->generics.empty()) {
        return {s->second, nullptr};
    }
    if (auto e = program.enumerations->find(key);
        e != program.enumerations->end() && !e->second->generics.empty()) {
        return {nullptr, e->second};
    }
    return {};
}
// Nominal traits from concrete fields (instances made after the traits fixpoint finished).
template <typename Fields> void settle_traits(TypeTraits& traits, const Fields& each_field) {
    // c5 slice 5: an instance of a template with a destructor runs it (drop glue per instance).
    traits.copyable = !traits.destructor && !traits.linear_root;
    traits.cleanup = traits.destructor;
    traits.results = false;
    traits.linear = traits.linear_root;
    traits.interior = traits.interior_root;
    traits.mutable_borrows = false;
    traits.loan_drop = false;
    each_field([&](const Type& t) {
        traits.mutable_borrows = traits.mutable_borrows || t.contains_mutable_borrow();
        traits.loan_drop = traits.loan_drop || (!traits.never_drops && t.drop_reads_loans());
        traits.copyable = traits.copyable && t.copyable();
        traits.cleanup = traits.cleanup || (!traits.never_drops && t.needs_cleanup());
        traits.results = traits.results || t.contains_result();
        traits.linear = traits.linear || (!traits.never_drops && t.contains_linear());
        traits.interior = traits.interior || t.contains_interior_mut();
    });
}
// DF.4a (spec 9 Linear): an instance of a `linear struct` (`declared_linear`), or one whose
// `<linear T>` argument is linear whether or not a field holds it (D869), is itself linear.
template <typename Instance>
bool instance_linear_root(const Instance& instance, bool declared_linear) {
    const auto& declared = instance.instance_of->generics;
    for (size_t i = 0; i < declared.size() && i < instance.instance_args.size(); ++i) {
        if (declared[i].linear && instance.instance_args[i].contains_linear()) {
            return true;
        }
    }
    return declared_linear;
}
namespace {
// DF.4a: the first linear-root struct inside `type` (depth-capped: `own` makes types recursive).
const Structure* linear_root_structure(const Program& program, const Type& type, int depth) {
    if (depth > 32 || !type.contains_linear()) {
        return nullptr;
    }
    if (type.form == Type::Named) {
        if (auto s = program.structures->find(type.name); s != program.structures->end()) {
            if (type.traits->linear_root) {
                return s->second;
            }
            for (const auto& field : s->second->fields) {
                if (const auto* found = linear_root_structure(program, field.type, depth + 1)) {
                    return found;
                }
            }
        } else if (auto e = program.enumerations->find(type.name);
                   e != program.enumerations->end()) {
            for (const auto& variant : e->second->variants) {
                for (const auto& field : variant.fields) {
                    if (const auto* found = linear_root_structure(program, field.type, depth + 1)) {
                        return found;
                    }
                }
            }
        }
        return nullptr;
    }
    for (const Type* inner : {type.element.get(), type.error.get()}) {
        if (inner) {
            if (const auto* found = linear_root_structure(program, *inner, depth + 1)) {
                return found;
            }
        }
    }
    return nullptr;
}
} // namespace
std::string linear_hint_text(const Program& program, const Type& type) {
    std::string hint = "; consume it by moving it (a by-value parameter or field, or a return)";
    const Structure* root = linear_root_structure(program, type, 0);
    if (!root) {
        return hint;
    }
    const Structure* declared = root->instance_of ? root->instance_of : root;
    hint += " or with ";
    if (declared->linear_consumers.empty()) {
        hint += "a by-value `self` method of ";
        hint += declared->name;
        hint += " in its module";
        return hint;
    }
    for (size_t i = 0; i < declared->linear_consumers.size(); ++i) {
        hint += i == 0 ? "" : " / ";
        hint += declared->linear_consumers[i];
    }
    return hint;
}
// R4c c5 (D471): `Pair<u8, u64>` -> the instance of template Pair for these arguments: an
// ordinary nominal type named `mod.Pair<u8, u64>` (argument names are canonical type names),
// made once, whose fields re-resolve the template's written field types with each parameter
// bound to its argument. Instances over type parameters (`Opt<T>` inside a generic body) are
// check-only shapes (opaque fields); builds refuse them outside a template (slice 2).
Type make_instance(Program& program, const Structure* structure, const Enumeration* enumeration,
                   std::vector<Type> args, Unit* use = nullptr, Span use_span = {});
// Lays out / storage-checks the instances queued in Program::unsettled_instances (checker.cpp,
// after validate_array_storage); poisons the group when one fails.
void settle_pending_instances(Program& program);
Type expand_generic_alias(Program& program, Unit& owner, const TypeAlias& alias,
                          std::vector<Type> args, const Type& use);
TypeAlias* find_generic_alias(Program& program, Unit& unit, const std::string& name,
                              Module** owner);
// Poisons the queued instances without laying them out (their group failed to resolve).
void discard_pending_instances(Program& program) {
    for (const auto& name : program.unsettled_instances) {
        if (auto found = program.structures->find(name); found != program.structures->end()) {
            found->second->poisoned = true;
        } else if (auto e = program.enumerations->find(name); e != program.enumerations->end()) {
            e->second->poisoned = true;
        }
    }
    program.unsettled_instances.clear();
    program.deferred_storage.clear();
}
// While an instance's fields resolve, their storage checks wait (resolve_type).
class InstanceNesting {
    Program& program;

  public:
    explicit InstanceNesting(Program& owner) : program(owner) {
        ++program.instance_nesting;
    }
    InstanceNesting(const InstanceNesting&) = delete;
    InstanceNesting& operator=(const InstanceNesting&) = delete;
    ~InstanceNesting() {
        --program.instance_nesting;
    }
};
// D484: the argument for `const N: usize`: an integer literal (optionally `-`), folded like an
// array length and range-checked against N's type, or an enclosing const parameter (`Buf<T, N>`
// in Buf's own fields). A type there is E0102.
Type const_type_argument(Program& program, Unit& unit, const GenericParam& param,
                         const std::string& owner, const TypeArgument& written,
                         const LocalNames* locals) {
    auto& source = *unit.source;
    if (!written.value) {
        const auto& t = written.type;
        if (t.form == Type::Named && !t.args) {
            if (const auto* enclosing = const_parameter(program, t.name.str())) {
                if (enclosing->const_type->name != param.const_type->name) {
                    source.fail("E0102",
                                "const parameter '" + param.name + "' of '" + owner +
                                    "' has type " + param.const_type->name + ", got '" +
                                    enclosing->name + "' of type " + enclosing->const_type->name,
                                written.span);
                }
                return enclosing->type;
            }
        }
        source.fail("E0102",
                    "const parameter '" + param.name + "' of '" + owner +
                        "' takes an integer constant, not a type",
                    written.span);
    }
    const Expr& e = *written.value;
    const bool negative = e.kind == Expr::Unary && e.text == "-";
    Wide value = 0;
    {
        const PlaceholderScope placeholder_scope;
        value = fold_length_value(program, unit, negative ? *e.args[0] : e, locals);
    }
    if (negative) {
        value = -value;
    }
    const Type& want = *param.const_type;
    const auto bits = static_cast<int>(want.bits());
    const Wide low = want.signed_int() ? -(Wide{1} << (bits - 1)) : Wide{0};
    const Wide high = want.signed_int() ? (Wide{1} << (bits - 1)) - 1 : (Wide{1} << bits) - 1;
    if (value < low || value > high) {
        source.fail("E0102",
                    "const argument " + const_argument_text(value) + " is out of range for '" +
                        param.name + ": " + want.name + "' of '" + owner + "'",
                    written.span);
    }
    return Type{const_argument_text(value)};
}
// AX (D-C250): a type name other languages use -> a note naming the Crux spelling, or null.
const char* foreign_type_note(std::string_view name) {
    if (name == "Vec") {
        return "Crux's growable list is `std::collection::ArrayList<T>` (`ArrayList<T>.new()`)";
    }
    if (name == "str" || name == "String") {
        return "text views are `StringView`; owned text is `std::string::String` (import it)";
    }
    if (name == "Box") {
        return "an owning heap pointer is `own T`, made with `new T { .. }`";
    }
    if (name == "Option") {
        return "an optional is `T?`: `null`, `v ?? fallback`, `if let x = v { .. }`";
    }
    return nullptr;
}
// Fails `code` at `span`, plus the foreign-spelling note for `name` when there is one.
[[noreturn]] void fail_unknown_type(Source& source, const char* code, std::string message,
                                    Span span, std::string_view name) {
    Diagnostic diagnostic{code, std::move(message), span, source.locate(span)};
    if (const char* note = foreign_type_note(name)) {
        diagnostic.related.push_back({source.locate(span), note});
    }
    source.fail(std::move(diagnostic));
}
bool holds_linear_parameter(const Program& program, const Type& type);
Type instantiate_type(Program& program, Unit& unit, const Type& type, Span span,
                      const LocalNames* locals) {
    const auto& written = *type.args;
    Module* target = nullptr;
    auto [structure, enumeration] = find_template(program, unit, type.name.str(), &target);
    TypeAlias* alias = structure || enumeration
                           ? nullptr
                           : find_generic_alias(program, unit, type.name.str(), &target);
    if (!structure && !enumeration && !alias) {
        // R4c c1 (D114): `Name<..>` on a non-generic type stays refused.
        fail_unknown_type(*unit.source, "E0901",
                          "generic type arguments are parsed but not checked yet",
                          written.empty() ? span : written.front().span, type.name.str());
    }
    const bool is_public = structure     ? structure->public_symbol
                           : enumeration ? enumeration->public_symbol
                                         : alias->public_symbol;
    if (target != &unit.module && !is_public) {
        unit.source->fail("E0111",
                          std::string(alias ? "type alias '" : "type '") + type.name.str() +
                              "' is private to module " + target->name,
                          span);
    }
    const bool poisoned = structure     ? structure->poisoned
                          : enumeration ? enumeration->poisoned
                                        : alias->poisoned;
    if (poisoned && !program.navigating) {
        throw Poisoned{};
    }
    if (alias && !alias->resolved) {
        // The template check (cycles, unknown names) runs once, before any expansion;
        // navigation never resolves (see resolve_type's alias path).
        if (program.navigating) {
            throw Poisoned{};
        }
        resolve_alias(program, owner_unit(program, *target), *alias);
    }
    const auto& generics = structure     ? structure->generics
                           : enumeration ? enumeration->generics
                                         : alias->generics;
    if (written.size() != generics.size()) {
        unit.source->fail("E0102",
                          "type '" + type.name + "' takes " + std::to_string(generics.size()) +
                              " type argument(s), got " + std::to_string(written.size()),
                          span);
    }
    std::vector<Type> args;
    for (size_t i = 0; i < written.size(); ++i) {
        const auto& param = generics[i];
        if (param.const_type) {
            args.push_back(
                const_type_argument(program, unit, param, type.name.str(), written[i], locals));
            continue;
        }
        if (written[i].value) {
            unit.source->fail("E0102",
                              "type parameter '" + param.name + "' of '" + type.name +
                                  "' takes a type, not a constant",
                              written[i].span);
        }
        auto arg = resolve_type(program, unit, written[i].type, written[i].span, locals);
        if (arg.name == "void") {
            unit.source->fail("E0102", "a type argument must be a value type", written[i].span);
        }
        if (!param.ref && stores_borrow(arg)) {
            unit.source->fail("E0204", borrowed_argument_message(param, arg, type.name.str()),
                              written[i].span);
        }
        // HX1.4 (L1418): a `<linear U>` parameter of the enclosing body counts too
        // (`let s: Shared<U>? = ..`, a `Box<U>` parameter), not only a linear struct.
        if (!param.linear && (arg.contains_linear() || holds_linear_parameter(program, arg))) {
            // DF.4a (D824 for types): a plain `T` may drop or leak a linear argument.
            std::string message = "type ";
            message += display_type(arg);
            message += " is linear, but '";
            message += param.name;
            message += "' in '";
            message += type.name.str();
            message += "' does not admit linear types (declare `<linear ";
            message += param.name;
            message += ">`)";
            unit.source->fail("E0102", message, written[i].span);
        }
        args.push_back(std::move(arg));
    }
    if (alias) {
        return expand_generic_alias(program, owner_unit(program, *target), *alias, std::move(args),
                                    type);
    }
    return make_instance(program, structure, enumeration, std::move(args), &unit, span);
}
// R4c c5 slice 2 (D474): `V<u8>` with `type V<T> = Pair<T, T>;` re-resolves the alias's
// written target in its own unit with each parameter bound to its argument, so every use is
// the type it spells (`Pair<u8, u8>`, an ordinary instance) and spends nesting / name / result
// budgets like that spelling. The template check (resolve_alias) already ran.
Type expand_generic_alias(Program& program, Unit& owner, const TypeAlias& alias,
                          std::vector<Type> args, const Type& use) {
    std::vector<GenericParam> bound = alias.generics;
    for (size_t i = 0; i < bound.size(); ++i) {
        bound[i].type = std::move(args[i]);
    }
    struct Scope {
        Program& program;
        const std::vector<GenericParam>* outer;
        Scope(Program& p, const std::vector<GenericParam>* inner)
            : program(p), outer(p.type_parameters) {
            program.type_parameters = inner;
        }
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;
        ~Scope() {
            program.type_parameters = outer;
        }
    } scope(program, &bound);
    program.alias_level = std::max(program.alias_level, alias.level);
    auto expanded = resolve_type(program, owner, alias.target, alias.span);
    expanded.spelling = use.name;
    return expanded;
}
// The generic alias a type path names (no reports; null when it names something else).
TypeAlias* find_generic_alias(Program& program, Unit& unit, const std::string& name,
                              Module** owner) {
    Module* target = &unit.module;
    std::string member = name;
    if (auto selected = module_member(program, unit, member)) {
        target = selected->first;
        member = selected->second;
    } else if (member.find('.') != std::string::npos) {
        return nullptr;
    }
    auto* found = find_alias(*target, member);
    if (!found || found->generics.empty()) {
        return nullptr;
    }
    *owner = target;
    return found;
}
// The nominal a conformance is recorded for: an instance's template (one impl covers every
// instance, D479), else the type itself.
std::string conformance_key(const Program& program, const Type& type) {
    if (auto s = program.structures->find(type.name);
        s != program.structures->end() && s->second->instance_of) {
        return s->second->instance_of->type.name.str();
    }
    if (auto e = program.enumerations->find(type.name);
        e != program.enumerations->end() && e->second->instance_of) {
        return e->second->instance_of->type.name.str();
    }
    return type.name.str();
}
// c7f (D740, user 2026-11-22): a bound on a std::ops operator interface with an associated
// `Output` (Add Sub Mul Div Rem Neg, bit ops, shifts; not Index / IndexMut) implies
// `Output = T` in the generic body, so `a + b + c` chains on T; an instance whose conformance
// has another Output is E0420 at the instantiation site.
bool output_is_self(const Interface* interface) {
    if (!interface || interface->module_name != "std.ops" || interface->name == "Index" ||
        interface->name == "IndexMut") {
        return false;
    }
    return std::ranges::any_of(interface->types, [](const auto& a) { return a.name == "Output"; });
}
// R4c c7 slice 3 (spec 11 Operators, D735): the std::ops interfaces a builtin scalar meets
// through its built-in operators. Integers: Eq, Order, arithmetic, bit ops (Neg signed only);
// floats: Eq + `+ - * /` + Neg, never Order (NaN, spec 11) or Rem (no float `%`); bool: Eq.
bool builtin_operator_conformance(const Type& type, const Interface* interface) {
    if (!interface || type.form != Type::Named || interface->module_name != "std.ops") {
        return false;
    }
    const std::string_view name = interface->name;
    if (name == "Eq") {
        return type.numeric() || type.name == "bool";
    }
    if (type.floating()) {
        return name == "Add" || name == "Sub" || name == "Mul" || name == "Div" || name == "Neg";
    }
    if (!type.integer()) {
        return false;
    }
    if (name == "Neg") {
        return type.signed_int();
    }
    return name == "Order" || name == "Add" || name == "Sub" || name == "Mul" || name == "Div" ||
           name == "Rem" || name == "BitAnd" || name == "BitOr" || name == "BitXor" ||
           name == "Shl" || name == "Shr" || name == "BitNot";
}
// Whether `type` satisfies interface bound `interface`: a checked impl, or (for a type parameter
// in scope) a bound of its own naming the same interface. The one place a bound is matched
// (supertraits extend it here).
bool satisfies_interface(const Program& program, const Type& type, const Interface* interface) {
    if (builtin_operator_conformance(type, interface)) {
        return true;
    }
    if (type.form == Type::Parameter) {
        const auto* scope = program.type_parameters;
        for (size_t i = 0; scope && i < scope->size(); ++i) {
            const auto& p = (*scope)[i];
            if (p.name != type.name) {
                continue;
            }
            for (const auto& [_, bound] : p.interfaces) {
                if (bound == interface) {
                    return true;
                }
            }
        }
        return false;
    }
    if (program.conformances.contains({interface, type.name})) {
        return true;
    }
    const auto key = conformance_key(program, type);
    if (!program.conformances.contains({interface, key})) {
        return false;
    }
    // R5c.1 slice 3 (D-C294): a conditional conformance holds for the instances whose args
    // meet its head's bounds.
    const auto conditions = program.conformance_conditions.find({interface, key});
    if (conditions == program.conformance_conditions.end()) {
        return true;
    }
    const std::vector<Type>* args = nullptr;
    if (auto s = program.structures->find(type.name); s != program.structures->end()) {
        args = &s->second->instance_args;
    } else if (auto e = program.enumerations->find(type.name); e != program.enumerations->end()) {
        args = &e->second->instance_args;
    }
    if (!args) {
        return false;
    }
    for (size_t i = 0; i < conditions->second.size(); ++i) {
        for (const auto* bound : conditions->second[i]) {
            if (i >= args->size() || !satisfies_interface(program, (*args)[i], bound)) {
                return false;
            }
        }
    }
    return true;
}
// c7 slice 5 (D737): a bound with interface args (`T: ops::Mul<f32>`; omitted ones take their
// defaults, `Self` = the type) is met by the conformance with exactly those args (a
// Program::conformance_homes key), so `Mul<i32>` alone no longer meets `T: ops::Mul<f32>` nor
// `T: ops::Mul` (= `Mul<T>`). A builtin scalar meets it through its operator when every arg is
// the scalar itself; a type parameter through its own bound with the same args.
bool satisfies_bound(const Program& program, const Type& type, const Interface* interface,
                     const std::vector<Type>& written) {
    if (!interface || interface->generics.empty()) {
        return satisfies_interface(program, type, interface);
    }
    if (type.form == Type::Parameter) {
        const auto* scope = program.type_parameters;
        for (size_t i = 0; scope && i < scope->size(); ++i) {
            const auto& p = (*scope)[i];
            if (p.name != type.name) {
                continue;
            }
            for (size_t j = 0; j < p.interfaces.size(); ++j) {
                if (p.interfaces[j].second == interface &&
                    (j < p.interface_args.size() ? p.interface_args[j] : std::vector<Type>{}) ==
                        written) {
                    return true;
                }
            }
        }
        return false;
    }
    if (builtin_operator_conformance(type, interface) &&
        std::ranges::all_of(written, [&](const Type& a) { return a == type; })) {
        return true; // otherwise a statement conformance (`f32 impl ops::Mul<V>;`) may claim it
    }
    // A generic instance's conformance is keyed by its template (args may name its params).
    if (auto s = program.structures->find(type.name);
        s != program.structures->end() && s->second->instance_of) {
        return satisfies_interface(program, type, interface);
    }
    if (auto e = program.enumerations->find(type.name);
        e != program.enumerations->end() && e->second->instance_of) {
        return satisfies_interface(program, type, interface);
    }
    return program.conformance_homes.contains({interface, conformance_key(program, type),
                                               bound_arguments_text(*interface, written, type)});
}
} // namespace
std::string bound_arguments_text(const Interface& interface, const std::vector<Type>& written,
                                 const Type& self) {
    std::string text;
    for (size_t i = 0; i < interface.generics.size(); ++i) {
        if (i < written.size()) {
            text += display_type(written[i]);
        } else if (const auto& d = interface.generics[i].default_type;
                   d && d->form == Type::Named && d->name == "Self" && !d->args) {
            text += display_type(self);
        } else if (d) {
            text += display_type(*d);
        }
        text += ',';
    }
    return text;
}
namespace {
// A bound's display name with its written args (`Mul<f32>`).
std::string bound_display(const Interface* interface, const std::vector<Type>& written) {
    std::string out = interface->name;
    for (size_t i = 0; i < written.size(); ++i) {
        out += (i ? ", " : "<") + display_type(written[i]);
    }
    return written.empty() ? out : out + '>';
}
// D740: E0420 when a concrete `argument` meets bound j of `p` (an operator interface with
// `Output`) through a conformance whose Output is not the argument itself.
void check_output_is_self(const Program& program, const GenericParam& p, size_t j,
                          const Type& argument, const std::string& where, Source& source,
                          Span span) {
    const auto* interface = p.interfaces[j].second;
    if (!output_is_self(interface) || argument.form == Type::Parameter) {
        return;
    }
    GenericParam one = p;
    one.interfaces = {p.interfaces[j]};
    one.interface_args.clear();
    if (j < p.interface_args.size()) {
        one.interface_args.push_back(p.interface_args[j]);
    }
    const auto written = one.interface_args.empty() ? std::vector<Type>{} : one.interface_args[0];
    const auto output =
        project_associated(program, one, argument, projection_type(p.type, "Output"));
    if (output.form == Type::Parameter || output == argument) {
        return;
    }
    source.fail("E0420",
                "type " + display_type(argument) + " cannot stand for '" + p.name + "' in " +
                    where + ": its " + bound_display(interface, written) + ".Output is " +
                    display_type(output) + ", but the bound `" + p.name +
                    ": ops::" + bound_display(interface, written) + "` means Output = " + p.name +
                    " in the generic body; use a type whose Output is itself",
                span);
}
// R4c c5 slice 3 (D478): an instance's args meet its template's bounds. A parameter arg
// (`S<T>` in generic code) needs the same bound on its own declaration; a concrete one needs
// Copy / a conformance (checked once every impl is known: Program::instance_bound_checks).
void check_instance_bounds(Program& program, const std::vector<GenericParam>& generics,
                           const std::vector<Type>& args, const std::string& name, Unit& use,
                           Span span) {
    for (size_t i = 0; i < generics.size() && i < args.size(); ++i) {
        const auto& p = generics[i];
        const auto& argument = args[i];
        const GenericParam* declared = nullptr;
        if (argument.form == Type::Parameter) {
            declared = scope_type_parameter(program, argument);
            if (!declared) {
                continue; // a projection `T.Name` or a parameter outside any scope: not checked
            }
        } else if (type_mentions_parameter(argument)) {
            continue; // a parametric composite (`S<Opt<T>>`): checked per concrete instance
        }
        const auto unmet = [&](const std::string& bound_name, const char* code,
                               const std::string& hint = {}) {
            std::string message = "type " + display_type(argument) + " does not implement " +
                                  bound_name + ", required by the bound of '" + p.name + "' in " +
                                  display_type(Type{name});
            message += bound_failure_tail(program, bound_name, argument);
            message += hint;
            use.source->fail(code, message, span);
        };
        if (p.copy_bound &&
            !(declared ? declared->copy_bound || declared->plain_bound : argument.copyable())) {
            unmet("Copy", "E0102");
        }
        if (p.plain_bound && !(declared ? declared->plain_bound : plain_type(program, argument))) {
            unmet("Plain", "E0832");
        }
        // H4.1: a parameter argument meets the marker bound only by declaring it (marker_rule
        // reads the scope's bounds); a concrete one structurally.
        if (p.share_bound && !marker_type(program, argument, true)) {
            unmet("Share", "E0863");
        }
        if (p.transfer_bound && !marker_type(program, argument, false)) {
            unmet("Transfer", "E0863");
        }
        for (size_t j = 0; j < p.interfaces.size(); ++j) {
            const auto* interface = p.interfaces[j].second;
            const auto& written =
                j < p.interface_args.size() ? p.interface_args[j] : std::vector<Type>{};
            if (!satisfies_bound(program, argument, interface, written)) {
                unmet(bound_display(interface, written), "E0414",
                      missing_bound_hint(program, argument, interface));
            }
            check_output_is_self(program, p, j, argument, display_type(Type{name}), *use.source,
                                 span);
        }
    }
}
// D481: instance nesting depth bound (rustc's default recursion limit is 128, clang's template
// instantiation depth 1024); written code nests a handful, self-growth reaches it in < 1 s.
constexpr size_t generic_instance_depth_limit = 256;
// How deep a type nests instances through their args: a concrete instance its stored depth,
// composites their element's, everything else 0.
size_t instance_nesting(Program& program, const Type& type) {
    size_t depth = 0;
    if (type.element) {
        depth = instance_nesting(program, *type.element);
    }
    if (type.error) {
        depth = std::max(depth, instance_nesting(program, *type.error));
    }
    if (type.form == Type::Named) {
        if (auto s = program.structures->find(type.name); s != program.structures->end()) {
            depth = std::max(depth, s->second->instance_depth);
        } else if (auto e = program.enumerations->find(type.name);
                   e != program.enumerations->end()) {
            depth = std::max(depth, e->second->instance_depth);
        }
    }
    return depth;
}
// E0860 (spec 12 Atomics rule 2): why `value` has no lock-free `Atomic<T>` on the target, or
// empty. Checked where the instance is made, so `Atomic<f32>` cannot be formed (the unconditional
// Share / Transfer markers on Atomic<T> are sound because only scalars and raw pointers pass).
std::string atomic_lock_free(const Program& program, const Type& value) {
    if (value.form == Type::Parameter) {
        return {}; // a generic body: each instance is checked where it is made
    }
    const std::string name(value.name.str());
    const bool flag = value.form == Type::Named && name == "bool";
    const bool wide = value.form == Type::Named && (name == "u128" || name == "i128");
    const std::string target = program.target->name;
    if (wide) {
        if (std::string_view(program.target->arch) == "x86_64") {
            return std::string(name)
                .append(" atomics on ")
                .append(target)
                .append(" need cx16 (cpu = \"x86-64-v2\", H5.2); use a Mutex or two 64-bit "
                        "atomics");
        }
    } else if (!value.pointer() && !value.null_niche() && !flag && !value.integer()) {
        // H4.2c (D889): `T*?` is one pointer word (null niche), so `Atomic<T*?>` is lock-free.
        return std::string("no lock-free atomic for `")
            .append(display_type(value))
            .append("` on ")
            .append(target)
            .append(": Atomic<T> holds bool, u8-u64, i8-i64, usize, isize or a raw pointer");
    }
    return {};
}
// The instance of a template for resolved arguments: found by name, else made (fields
// re-resolved from the template's written types with the parameters bound).
Type make_instance(Program& program, const Structure* structure, const Enumeration* enumeration,
                   std::vector<Type> args, Unit* use, Span use_span) {
    const auto& generics = structure ? structure->generics : enumeration->generics;
    bool defer_bounds = false;
    if (use && !program.navigating) {
        bool bounded = false;
        for (const auto& p : generics) {
            bounded = bounded || p.copy_bound || p.plain_bound || p.share_bound ||
                      p.transfer_bound || !p.interfaces.empty();
        }
        bool concrete = true;
        for (const auto& a : args) {
            concrete = concrete && !type_mentions_parameter(a);
        }
        if (bounded && (!concrete || program.instance_bounds_ready)) {
            check_instance_bounds(program, generics, args,
                                  (structure ? structure->name : enumeration->name), *use,
                                  use_span);
        }
        defer_bounds = bounded && concrete && !program.instance_bounds_ready;
    }
    // H4.2: `Atomic<T>` with a T that has no lock-free atomic is E0860 where it is formed.
    if (use && !program.navigating && structure && structure->name == "Atomic" &&
        is_atomic_module(structure->module_name) && args.size() == 1) {
        if (const auto why = atomic_lock_free(program, args[0]); !why.empty()) {
            use->source->fail("E0860", why, use_span);
        }
    }
    std::string name = (structure ? structure->type.name : enumeration->type.name).str() + "<";
    bool parametric = false;
    for (size_t i = 0; i < args.size(); ++i) {
        parametric = parametric || type_mentions_parameter(args[i]);
        if (i) {
            name += ", ";
        }
        name += args[i].name.str();
    }
    name += '>';
    if (defer_bounds) {
        program.instance_bound_checks.emplace_back(name, use, use_span);
    }
    // A root recheck reusing a parametric instance another unit made reads that unit's parameter
    // leaves where a full check may have made it anew from the root's: check in full instead.
    const auto reused = [&](const auto& instance) {
        if (program.root_rechecking && !instance.root_made && instance.type.traits &&
            instance.type.traits->parametric) {
            program.reclaim_failed = true;
        }
    };
    if (auto s = program.structures->find(name); s != program.structures->end()) {
        if (s->second->poisoned && !program.navigating) {
            throw Poisoned{};
        }
        reused(*s->second);
        return s->second->type;
    }
    if (auto e = program.enumerations->find(name); e != program.enumerations->end()) {
        if (e->second->poisoned && !program.navigating) {
            throw Poisoned{};
        }
        reused(*e->second);
        return e->second->type;
    }
    // Navigation reads checker state only (like an unresolved alias): making an instance here
    // would pay layout work and add program state outside checking. Every instance a source
    // spells was made by checking, so a lookup that misses has nothing to describe.
    if (program.navigating) {
        throw Poisoned{};
    }
    // Polymorphic recursion (`struct S<T> { next: own S<Pair<T, T>>?; }`) makes each instance
    // from a bigger one, and the names of the interned composites do not count it: the instance
    // names spend the same per-source-byte budget, so the growth ends in E0002 (a linear growth
    // ends at the type nesting limit).
    program.instance_name_bytes += name.size();
    if (program.instance_name_bytes > program.type_name_budget) {
        auto& unit =
            use ? *use : *(structure ? structure->generic_unit : enumeration->generic_unit);
        unit.source->fail("E0002",
                          "generic instance names exceed " +
                              std::to_string(type_name_bytes_per_source_byte) +
                              " bytes per source byte (at least 64 MiB); a generic type that "
                              "instantiates itself with ever larger arguments never ends",
                          use ? use_span : (structure ? structure->span : enumeration->span));
    }
    // D481: instance args nest through other instances (`Holder<Tag<Holder<..>>>`), which the type
    // nesting limit does not see (an instance is one Named node) and rounds that make instances
    // afresh (destructor rooting) never deepen a request chain: count the nesting per instance
    // so self-growing instantiation stops here, long before the name budget.
    size_t depth = 0;
    for (const auto& a : args) {
        depth = std::max(depth, instance_nesting(program, a));
    }
    ++depth;
    if (depth > generic_instance_depth_limit) {
        auto& unit =
            use ? *use : *(structure ? structure->generic_unit : enumeration->generic_unit);
        unit.source->fail(
            "E0002",
            "generic instance of '" + (structure ? structure->name : enumeration->name) +
                "' nests more than " + std::to_string(generic_instance_depth_limit) +
                " levels of generic type arguments; a generic type or fn that instantiates "
                "itself with ever larger arguments never ends",
            use ? use_span : (structure ? structure->span : enumeration->span));
    }
    // A root recheck keeps only instances made for other units (forget_root_checking): the unit
    // a phase visits decides (a root use through a lib alias resolves in lib's unit).
    const Unit* root = program.units.empty() ? nullptr : program.units[0].get();
    const bool root_made =
        !use || use == root || !program.checking_unit || program.checking_unit == root;
    std::vector<GenericParam> bound = generics;
    for (size_t i = 0; i < bound.size(); ++i) {
        bound[i].type = args[i];
    }
    struct Scope {
        Program& program;
        const std::vector<GenericParam>* outer;
        Scope(Program& p, const std::vector<GenericParam>* inner)
            : program(p), outer(p.type_parameters) {
            program.type_parameters = inner;
        }
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;
        ~Scope() {
            program.type_parameters = outer;
        }
    };
    // Fields resolve with the parameters bound. After traits_final (an instance made in a body)
    // the traits settle at once, but the layout waits until the outermost instance has all its
    // fields: instances reach each other (`next: own L<T>?`), so a layout needs the whole
    // group resolved, and a failure poisons the group (D201) instead of leaving a half-made
    // instance for the next use to find.
    const auto build = [&](bool& poisoned, auto&& resolve_fields, auto&& settle) {
        try {
            {
                InstanceNesting nesting(program);
                Scope scope(program, &bound);
                resolve_fields();
            }
            if (program.traits_final) {
                settle();
                program.unsettled_instances.push_back(name);
                if (program.instance_nesting == 0) {
                    settle_pending_instances(program);
                }
            }
        } catch (...) {
            poisoned = true;
            if (program.instance_nesting == 0) {
                discard_pending_instances(program);
            }
            throw;
        }
    };
    if (structure) {
        auto made = std::make_unique<Structure>();
        auto& instance = *made;
        instance.name = structure->name;
        instance.module_name = structure->module_name;
        instance.span = structure->span;
        instance.public_symbol = structure->public_symbol;
        instance.annotations = structure->annotations; // H3.1b: an instance keeps its layout
        instance.type = Type{name};
        instance.type.traits = std::make_shared<TypeTraits>();
        instance.type.traits->parametric = parametric;
        instance.type.traits->never_drops =
            is_memory_module(structure->module_name) && structure->name == "Uninit";
        instance.type.traits->interior_root =
            is_memory_module(structure->module_name) && structure->name == "InteriorMut";
        instance.type.traits->destructor = structure->destructor != nullptr;
        instance.type.traits->borrows = structure->ref_struct;
        instance.ref_struct = structure->ref_struct;
        instance.closure = structure->closure;
        instance.closure_mutable = structure->closure_mutable;
        instance.closure_once = structure->closure_once;
        instance.instance_of = structure;
        instance.instance_args = std::move(args);
        instance.instance_depth = depth;
        instance.root_made = root_made;
        (*program.structures)[name] = &instance;
        program.structure_instances.push_back(std::move(made));
        build(
            instance.poisoned,
            [&] {
                if (structure->closure) {
                    // d3 slice 7 (D755): a generic closure env has resolved field types (no
                    // written syntax): substitute the template's parameters.
                    const auto& bound_args = instance.instance_args;
                    std::function<Type(const Type&)> map = [&](const Type& t) -> Type {
                        if (t.form == Type::Parameter) {
                            for (size_t i = 0; i < generics.size(); ++i) {
                                if (generics[i].name == t.name.str()) {
                                    return bound_args[i];
                                }
                            }
                            return t;
                        }
                        if (!type_mentions_parameter(t)) {
                            return t;
                        }
                        if (t.form == Type::Named) {
                            return substitute_instance_type(program, t, map);
                        }
                        auto element = map(*t.element);
                        if (t.form == Type::Result) {
                            return Type::result(std::move(element), map(*t.error));
                        }
                        if (t.form == Type::Array) {
                            return Type::array(std::move(element), t.length, t.length_text);
                        }
                        return Type::compose(t.form, std::move(element));
                    };
                    for (const auto& field : structure->fields) {
                        instance.fields.push_back({field.name, map(field.type), field.span,
                                                   field.public_symbol, field.doc,
                                                   field.annotations});
                    }
                    return;
                }
                for (size_t i = 0; i < structure->fields.size(); ++i) {
                    const auto& field = structure->fields[i];
                    auto resolved = resolve_type(program, *structure->generic_unit,
                                                 structure->written_fields.at(i), field.span);
                    instance.fields.push_back({field.name, std::move(resolved), field.span,
                                               field.public_symbol, field.doc, field.annotations});
                }
            },
            [&] {
                instance.linear = structure->linear;
                instance.type.traits->linear_root = instance_linear_root(instance, instance.linear);
                settle_traits(*instance.type.traits, [&](const auto& visit) {
                    for (const auto& f : instance.fields) {
                        visit(f.type);
                    }
                });
                if (structure->closure_once) {
                    instance.type.traits->copyable = false;
                }
            });
        return instance.type;
    }
    auto made = std::make_unique<Enumeration>();
    auto& instance = *made;
    instance.name = enumeration->name;
    instance.module_name = enumeration->module_name;
    instance.span = enumeration->span;
    instance.public_symbol = enumeration->public_symbol;
    instance.type = Type{name};
    instance.type.traits = std::make_shared<TypeTraits>();
    instance.type.traits->enumeration = true;
    instance.type.traits->parametric = parametric;
    instance.type.traits->destructor = enumeration->destructor != nullptr;
    instance.type.traits->borrows = enumeration->ref_enum;
    instance.ref_enum = enumeration->ref_enum;
    instance.linear = enumeration->linear;
    instance.instance_of = enumeration;
    instance.instance_args = std::move(args);
    instance.instance_depth = depth;
    instance.root_made = root_made;
    (*program.enumerations)[name] = &instance;
    program.enumeration_instances.push_back(std::move(made));
    build(
        instance.poisoned,
        [&] {
            for (size_t v = 0; v < enumeration->variants.size(); ++v) {
                const auto& variant = enumeration->variants[v];
                Variant copy{variant.name,    variant.span,  {},
                             variant.doc,     variant.wraps, variant.target_conditions,
                             variant.inactive};
                for (size_t i = 0; i < variant.fields.size(); ++i) {
                    const auto& field = variant.fields[i];
                    auto resolved =
                        resolve_type(program, *enumeration->generic_unit,
                                     enumeration->written_fields.at(v).at(i), field.span);
                    copy.fields.push_back({field.name, std::move(resolved), field.span,
                                           field.public_symbol, field.doc});
                }
                instance.variants.push_back(std::move(copy));
            }
        },
        [&] {
            instance.type.traits->linear_root = instance_linear_root(instance, enumeration->linear);
            settle_traits(*instance.type.traits, [&](const auto& visit) {
                for (const auto& variant : instance.variants) {
                    for (const auto& f : variant.fields) {
                        visit(f.type);
                    }
                }
            });
            instance.type.traits->enumeration = true;
        });
    return instance.type;
}
// H7.3 (spec SIMD rule 1): `TxN` names `Simd<T, N>` when N * bits(T) is 64, 128, 256 or 512
// and T is an integer, float or half lane type; nullopt for every other name.
std::optional<std::pair<std::string, uint64_t>> simd_alias(const std::string& name) {
    const auto x = name.find('x');
    if (x == std::string::npos || x < 2 || x + 1 >= name.size() || name.size() > 8) {
        return std::nullopt;
    }
    const std::string lane = name.substr(0, x);
    uint64_t lanes = 0;
    for (size_t i = x + 1; i < name.size(); ++i) {
        if (name[i] < '0' || name[i] > '9' || (i == x + 1 && name[i] == '0')) {
            return std::nullopt;
        }
        lanes = lanes * 10 + static_cast<uint64_t>(name[i] - '0');
    }
    const Type t{TypeName(lane)};
    if (!(t.integer() || t.floating()) || t.character()) {
        return std::nullopt;
    }
    const uint64_t total = lanes * static_cast<uint64_t>(t.bits());
    if (total != 64 && total != 128 && total != 256 && total != 512) {
        return std::nullopt;
    }
    return std::pair{lane, lanes};
}
// `Simd<lane, lanes>` after the D-H7.1 checks (E0850).
Type simd_type(Source& source, const Type& lane, Wide lanes, Span span) {
    if (lane.form != Type::Named || !(lane.integer() || lane.floating()) || lane.character()) {
        source.fail("E0850",
                    "Simd lane type must be an integer, float, f16 or bf16 type, found " +
                        display_type(lane),
                    span);
    }
    if (lanes < 1 || lanes > 64) {
        source.fail("E0850",
                    "Simd lane count must be 1 to 64 (D-H7.1), found " + const_argument_text(lanes),
                    span);
    }
    return Type::simd_of(lane, static_cast<uint64_t>(lanes));
}
Type resolve_type_shape(Program& program, Unit& unit, const Type& type, Span span,
                        const LocalNames* locals) {
    if (type.fn_pointer()) {
        // R4d d2 (spec 11 Function pointers): a thin `ptr` to code with this signature.
        std::vector<Type> params;
        for (const auto& param : *type.params) {
            auto resolved = resolve_type(program, unit, param, span, locals);
            if (resolved.name == "void") {
                unit.source->fail("E0102", "a function pointer parameter must be a value type",
                                  span);
            }
            params.push_back(std::move(resolved));
        }
        auto result = resolve_type(program, unit, *type.element, span, locals);
        if (type.c_fn_pointer()) {
            // R6a.7: the parts of a C pointer cross the C boundary (R6a.1 / R6a.6 rule).
            // `spelled` is the written part: native `bool` is refused, `c_bool` (which resolves
            // to bool) is the C one, as in an `export C fn` signature.
            const auto c_part = [&](const Type& t, const Type& spelled, bool is_result) {
                const bool native_bool =
                    spelled.form == Type::Named && !spelled.args && spelled.name == "bool";
                const bool scalar = t.form == Type::Named && !t.character() && t.bits() != 0 &&
                                    t.bits() <= 64 && !native_bool;
                if (scalar || t.pointer() || t.c_fn_pointer() || c_nullable(t) ||
                    c_record(program, t) || c_distinct_value(program, t) ||
                    (t.form == Type::Named && t.integer() && t.bits() == 128) ||
                    (is_result && t.form == Type::Named && t.name == "void")) {
                    return;
                }
                unit.source->fail("E0609",
                                  "native type '" + display_name(t.name.str()) +
                                      "' cannot be exposed in a C function pointer type; use "
                                      "C scalars, raw pointers or c struct",
                                  span);
            };
            for (size_t i = 0; i < params.size(); ++i) {
                c_part(params[i], (*type.params)[i], false);
            }
            c_part(result, *type.element, true);
        }
        auto made = Type::function_pointer(std::move(params), std::move(result),
                                           type.c_fn_pointer(), type.c_variadic());
        const auto mentions = [](const auto& self, const Type& t) -> bool {
            if (t.form == Type::Parameter || (t.traits && t.traits->parametric)) {
                return true;
            }
            if (t.params) {
                for (const auto& p : *t.params) {
                    if (self(self, p)) {
                        return true;
                    }
                }
            }
            return (t.element && self(self, *t.element)) || (t.error && self(self, *t.error));
        };
        if (mentions(mentions, made)) {
            unit.source->fail("E0901",
                              "function pointer types over generic parameters are not "
                              "implemented",
                              span);
        }
        if (made.element->contains_borrow()) {
            unit.source->fail("E0901",
                              "a function pointer returning a borrow is not implemented (R4d "
                              "d3 closures)",
                              span);
        }
        return made;
    }
    if (type.form == Type::Named && type.args &&
        (type.name == "Simd" || type.name == "simd.Simd" || type.name == "std.simd.Simd")) {
        // H7.3 (spec SIMD rule 1): compiler-known, no import (like Slice / Result; D907).
        const auto& written = *type.args;
        if (written.size() != 2 || written[0].value || !written[1].value) {
            unit.source->fail("E0102", "Simd takes a lane type and a lane count: Simd<T, N>", span);
        }
        auto lane = resolve_type(program, unit, written[0].type, written[0].span, locals);
        Wide lanes = 0;
        {
            const PlaceholderScope placeholder_scope;
            lanes = fold_length_value(program, unit, *written[1].value, locals);
        }
        return simd_type(*unit.source, lane, lanes, written[1].span);
    }
    if (type.form == Type::Named && !type.args) {
        if (const auto alias = simd_alias(type.name.str())) {
            return Type::simd_of(canonical_type(alias->first), alias->second);
        }
    }
    if (type.args) {
        return instantiate_type(program, unit, type, span, locals);
    }
    if (type.form == Type::Result) {
        auto value = resolve_type(program, unit, *type.element, span, locals);
        auto error = resolve_type(program, unit, *type.error, span, locals);
        if (error.name == "void") {
            unit.source->fail("E0102", "a result requires a non-void error type", span);
        }
        auto result = Type::result(std::move(value), std::move(error));
        return result_shape(program, unit, result, span);
    }
    if (type.form == Type::Array) {
        auto element = resolve_type(program, unit, *type.element, span, locals);
        if (element.name == "void") {
            unit.source->fail("E0102", "array elements must be value types", span);
        }
        if (stores_borrow(element)) {
            unit.source->fail("E0901", "arrays of borrowed elements are not implemented", span);
        }
        if (type.length == Type::unsized) {
            return Type::array(std::move(element), Type::unsized);
        }
        // Parsed lengths carry an expression; internally composed array types are resolved.
        const auto length =
            type.length_expr ? fold_length(program, unit, *type.length_expr, locals) : type.length;
        return Type::array(std::move(element), length);
    }
    if (type.form == Type::Optional) {
        auto element = resolve_type(program, unit, *type.element, span, locals);
        if (element.name == "void") {
            unit.source->fail("E0102", "optional payload must be a value type", span);
        }
        return Type::compose(Type::Optional, std::move(element));
    }
    if (type.fn_interface()) {
        unit.source->fail("E0901",
                          "a closure type " + display(type) +
                              " is only usable behind `&` / `&mut` / `own`; for static "
                              "dispatch write a bound `<F: Fn(..)>`",
                          span);
    }
    if ((type.reference() || type.form == Type::Owner) && type.element->fn_interface()) {
        // R4d d3 slice 3 (D748): `&Fn(A): R` / `&mut FnMut(A): R`, a fat {env, vtable}
        // reference; the signature resolves (and is refused) like a `fn(A): R` pointer's.
        // d4 slice 3 (D753): `own Fn(..)` / `own FnMut(..)` / `own FnOnce(..)` own the env.
        const std::string& spelled = type.element->name.str();
        const std::string kind = spelled.substr(0, spelled.find('('));
        if (kind == "FnOnce" && type.reference()) {
            unit.source->fail("E0901",
                              "`&FnOnce(..)` is not implemented (FnOnce consumes its closure: "
                              "take `own FnOnce(..)` or a bound `<F: FnOnce(..)>`)",
                              span);
        }
        Type pointer = *type.element;
        pointer.form = Type::FnPointer;
        pointer.name = "fn" + spelled.substr(kind.size());
        auto resolved = resolve_type(program, unit, pointer, span, locals);
        if (!resolved.fn_pointer()) {
            return resolved;
        }
        return Type::compose(type.form,
                             Type::fn_interface_type(kind, *resolved.params, *resolved.element));
    }
    if (type.reference()) {
        // R4d d1 (spec 11 Object safety): `&I` / `&mut I` naming an interface is a fat
        // interface reference; a generic interface (`&I<A>`) is not dispatchable yet.
        if (const auto* interface = reference_interface(program, unit, *type.element, span)) {
            Type referent(TypeName(interface->module_name + '.' + interface->name));
            referent.form = Type::Interface;
            return Type::compose(type.form, std::move(referent));
        }
        auto element = resolve_type(program, unit, *type.element, span, locals);
        if (element.name == "void") {
            unit.source->fail("E0102", "reference payload must be a value type", span);
        }
        // R4b b7 (D745) + DF.3b slice 3 (D765, spec 6): a reference to any borrow-carrying
        // value (`& &T`, `&Slice<T>`, `&mut &T`, a ref struct) carries two-level loans;
        // a borrow stored through `&mut` must carry the loans the referent already holds there
        // (DF.2, D128; K8 E0204 in borrowing.cpp).
        return Type::compose(type.form, std::move(element));
    }
    if (type.pointer()) {
        // `void*` / `const void*` are opaque pointers; any pointee is allowed (H2.1a), a
        // `c opaque` one too (only here: R6a.7 slice 3).
        program.opaque_pointee = true;
        return Type::compose(type.form, resolve_type(program, unit, *type.element, span, locals));
    }
    if (type.form == Type::Owner) {
        auto element = resolve_type(program, unit, *type.element, span, locals);
        if (element.contains_ref_struct()) {
            unit.source->fail("E0207", "a ref struct cannot be placed in owned storage", span);
        } else if (stores_borrow(element)) {
            unit.source->fail("E0204", "owned storage cannot contain borrowed references", span);
        }
        if (element.name == "void") {
            unit.source->fail("E0102", "owning pointers require a value payload", span);
        }
        return Type::compose(Type::Owner, std::move(element));
    }
    if (type.bits() || type.name == "void") {
        return canonical_type(type.name);
    }
    if (type.form == Type::Named && program.target) {
        // R6a.1 (spec 14): a target C scalar is its fixed-width type on this target (the
        // spelling stays for display); `c_bool` is bool inside Crux, distinct only in C
        // signatures (E0609 refuses a written native `bool` there).
        if (const char* fixed = c_scalar_type(*program.target, type.name.str())) {
            auto made = canonical_type(fixed);
            made.spelling = type.name.str();
            return made;
        }
    }
    if (type.form == Type::Named && type.name == "never") {
        unit.source->fail("E0102", "`never` is valid only as a function result type", span);
    }
    if (type.name == Type::cstr_path || type.name == Type::cstr_name) {
        return lang_item_type(program, Type::cstr_name); // SA.5: `std::ffi::CStr` by path
    }
    if (type.name == Type::wstr_path || type.name == Type::wstr_name) {
        return lang_item_type(program, Type::wstr_name);
    }
    if (const auto builtin = unit.builtin_types.find(type.name.str());
        builtin != unit.builtin_types.end()) {
        // D780 / SA.5: an imported lang item is its struct (traits included).
        return lang_item_type(program, builtin->second);
    }
    if (type.name == Type::string_view_path || type.name == Type::string_view_name) {
        // `std::string::StringView` by qualified path or explicit import (spec section 5).
        return string_view_type(program);
    }
    if (program.type_parameters && type.name.find('.') == std::string::npos) {
        for (const auto& parameter : *program.type_parameters) {
            if (parameter.name == type.name && !parameter.const_type) {
                return parameter.type;
            }
        }
    }
    if (program.type_parameters && type.form == Type::Named) {
        // R4c c5 slice 2 (D475): `T.Name` = associated type Name of a bound of T, an opaque
        // projection leaf until an instance substitutes T (project_associated).
        const std::string spelled = type.name.str();
        const auto dot = spelled.find('.');
        for (const auto& parameter : *program.type_parameters) {
            if (dot == std::string::npos || parameter.name != spelled.substr(0, dot) ||
                parameter.const_type) {
                continue;
            }
            const auto name = spelled.substr(dot + 1);
            bool declared = false;
            bool borrows = false;
            for (const auto& [_, interface] : parameter.interfaces) {
                for (const auto& a : interface->types) {
                    declared = declared || a.name == name;
                    borrows = borrows || (a.name == name && a.ref);
                }
            }
            if (!declared || parameter.type.form != Type::Parameter) {
                std::string message = "type parameter '" + parameter.name;
                message += "' has no associated type '";
                message += name;
                message += "': no interface in its bounds declares `type ";
                message += name;
                message += ";`";
                unit.source->fail("E0100", message, span);
            }
            if (name == "Output" && std::ranges::any_of(parameter.interfaces, [](const auto& i) {
                    return output_is_self(i.second);
                })) {
                return parameter.type; // D740: `T.Output` of an operator bound is T
            }
            return projection_type(parameter.type, name, borrows);
        }
    }
    Module* target = &unit.module;
    std::string member = type.name;
    if (auto selected = module_member(program, unit, member)) {
        target = selected->first;
        member = selected->second;
    } else if (member.find('.') != std::string::npos) {
        unit.source->fail("E0110",
                          "unknown module qualification '" + member +
                              "'; '::' selects modules and '.' selects type members",
                          span);
    }
    if (TypeAlias* found_alias = find_alias(*target, member)) {
        TypeAlias& alias = *found_alias;
        // Poison gates checking only: an editor lookup still reaches a resolved target (D224).
        if (alias.poisoned && !(program.navigating && alias.resolved)) {
            throw Poisoned{};
        }
        if (!alias.generics.empty()) {
            // A generic alias expands per use (instantiate_type); its parametric template
            // target is no type of its own.
            if (program.navigating) {
                throw Poisoned{};
            }
            unit.source->fail(
                "E0102", "generic type alias '" + type.name.str() + "' needs type arguments", span);
        }
        if (target != &unit.module && !alias.public_symbol) {
            unit.source->fail("E0111",
                              "type alias '" + type.name + "' is private to module " + target->name,
                              span);
        }
        if (!alias.resolved) {
            // Navigation reads checker state only: resolving here would report into the
            // alias's unit and poison or level it outside checking. Checking that stopped
            // before the alias resolved leaves the path blank.
            if (program.navigating) {
                throw Poisoned{};
            }
            resolve_alias(program, owner_unit(program, *target), alias);
        }
        program.alias_level = std::max(program.alias_level, alias.level);
        if (program.type_nesting + alias.depth > type_nesting_limit()) {
            unit.source->fail("E0002", type_nesting_message(), span);
        }
        if (program.alias_targets_resolving == 0) {
            spend_result_positions(program, *unit.source, alias.result_positions);
        }
        if (program.alias_result_positions > program.alias_result_budget) {
            unit.source->fail("E0002",
                              "type alias uses expand to more nested result positions than one "
                              "per source byte (at least 4 Mi); results are tracked per position",
                              span);
        }
        auto resolved = *alias.resolved;
        resolved.spelling = type.name;
        return resolved;
    }
    auto found = program.structures->find(target->name + "." + member);
    auto enumeration = program.enumerations->find(target->name + "." + member);
    if (enumeration != program.enumerations->end()) {
        if (target != &unit.module && !enumeration->second->public_symbol) {
            unit.source->fail(
                "E0111", "type '" + type.name + "' is private to module " + target->name, span);
        }
        if (enumeration->second->poisoned && !program.navigating) {
            throw Poisoned{};
        }
        if (!enumeration->second->generics.empty() && !program.navigating) {
            unit.source->fail("E0102", "generic enum '" + type.name + "' needs type arguments",
                              span);
        }
        return enumeration->second->type;
    }
    if (found == program.structures->end()) {
        if (member == "StringView") {
            unit.source->fail("E0100",
                              "unknown type 'StringView': import it with `import "
                              "std::string::StringView;` (string literals need no import)",
                              span);
        }
        if (member == "String") {
            unit.source->fail("E0100",
                              "unknown type 'String': import it with `import "
                              "std::string::String;`",
                              span);
        }
        if (auto* probe = open_probe(program, unit, type.name.str())) {
            probe->kind = CompletionProbe::Type;
            if (type.name.find('.') != std::string::npos) {
                probe->module = target->name;
            }
        }
        for (const auto& interface : target->interfaces) {
            if (interface.name == member) {
                // Spec 11: `&I` / `&mut I` dispatch dynamically (R4d d1); an owned interface
                // object is not implemented.
                unit.source->fail("E0901",
                                  "interface '" + type.name +
                                      "' used as an owned value type is not implemented; "
                                      "borrow it as `&" +
                                      type.name + "` or use a generic bound `T: " + type.name + "`",
                                  span);
            }
        }
        fail_unknown_type(*unit.source, "E0100", "unknown type '" + type.name + "'", span,
                          type.name.str());
    }
    if (target != &unit.module && !found->second->public_symbol) {
        unit.source->fail("E0111", "type '" + type.name + "' is private to module " + target->name,
                          span);
    }
    if (found->second->poisoned && !program.navigating) {
        throw Poisoned{};
    }
    if (!found->second->generics.empty() && !program.navigating) {
        unit.source->fail("E0102", "generic struct '" + type.name + "' needs type arguments", span);
    }
    return found->second->type;
}
// The enum behind a resolved `T fails E` (created by the first unit that resolves it, D242).
Type result_shape(Program& program, Unit& unit, const Type& result, Span span) {
    if (auto found = program.enumerations->find(result.name);
        found != program.enumerations->end()) {
        auto& shape = *found->second;
        if (!program.navigating) {
            // D242: who creates a shape (its spellings) is whoever resolves it first.
            if (&unit != program.units[0].get()) {
                shape.import_phase = std::min(shape.import_phase, program.checking_phase);
            } else if (program.root_rechecking && !shape.root_seen) {
                shape.root_seen = true;
                const int phase = program.checking_phase;
                const bool root_first =
                    phase < shape.import_phase ||
                    (phase == shape.import_phase && phase == Program::phase_signatures);
                // A full check creates it from the root's spellings when the root is first
                // (a reclaimed shape must match them), else from another unit's (which a
                // reclaimed shape never holds).
                const bool alike = root_first ? same_spellings(shape.type, result) : !shape.reclaim;
                shape.reclaim = false;
                program.reclaim_failed = program.reclaim_failed || !alike;
            }
        }
        return shape.type;
    }
    auto shape = std::make_unique<Enumeration>();
    shape->name = result.name;
    shape->module_name = unit.module.name;
    shape->span = span;
    shape->type = result;
    shape->public_symbol = true;
    if (!program.navigating) {
        if (&unit != program.units[0].get()) {
            shape->import_phase = program.checking_phase;
        } else {
            shape->root_seen = true; // created from the root's own first spellings
        }
    }
    Variant ok{"ok", span, {}}, err{"err", span, {}};
    if (result.element->name != "void") {
        ok.fields.push_back({"payload", *result.element, span, true});
    }
    err.fields.push_back({"payload", *result.error, span, true});
    shape->variants.push_back(std::move(ok));
    shape->variants.push_back(std::move(err));
    (*program.enumerations)[result.name] = shape.get();
    program.result_shapes.push_back(std::move(shape));
    return result;
}

// Once nominal traits are final, every resolved type (including optional/result wrappers) is
// checked against array element rules and the prototype value-size bound.
Type resolve_type(Program& program, Unit& unit, const Type& type, Span span,
                  const LocalNames* locals) {
    const bool pointee = std::exchange(program.opaque_pointee, false);
    if (program.type_nesting >= type_nesting_limit()) {
        unit.source->fail("E0002", type_nesting_message(), span);
    }
    struct Nesting {
        size_t& depth;
        explicit Nesting(size_t& value) : depth(++value) {}
        Nesting(const Nesting&) = delete;
        Nesting& operator=(const Nesting&) = delete;
        ~Nesting() {
            --depth;
        }
    } nesting{program.type_nesting};
    auto resolved = resolve_type_shape(program, unit, type, span, locals);
    if (!pointee && resolved.form == Type::Named && !resolved.args) {
        // R6a.7 slice 3 (spec 14): a `c opaque` type has no size or value; only `N*`.
        if (auto found = program.structures->find(resolved.name);
            found != program.structures->end() && found->second->c_opaque) {
            unit.source->fail("E0607",
                              "c opaque type '" + found->second->name +
                                  "' has no size or value; use it behind a pointer ('" +
                                  found->second->name + "*')",
                              span);
        }
    }
    if (type_names_spent(program) > program.type_name_budget) {
        unit.source->fail("E0002",
                          "distinct type names exceed " +
                              std::to_string(type_name_bytes_per_source_byte) +
                              " bytes per source byte (at least 64 MiB); type aliases expand "
                              "into names that spell the whole type",
                          span);
    }
    // Navigation only names the type: storage rules are checking's (a poisoned type has no
    // layout to check them against).
    if (program.traits_final && !program.navigating) {
        if (program.instance_nesting > 0) {
            // A field of an instance being made: its layout (and `own L<T>?` reaches the
            // pointee's) is not measured yet, settle_pending_instances checks it.
            program.deferred_storage.push_back({resolved, span, &unit});
            return resolved;
        }
        validate_array_storage(program, *unit.source, resolved, span);
        // One charge per spelled use: the outermost frame, not inside an alias target.
        if (program.type_nesting == 1 && program.alias_targets_resolving == 0) {
            charge_nominal_results(program, *unit.source, resolved, span);
        }
    }
    return resolved;
}

// R4c c3 (D115): while a generic fn's signature or body resolves, its type parameter names
// resolve to their opaque types (resolve_type_shape). Restores the outer scope on exit / Stop.
class TypeParameters {
    Program& program;
    const std::vector<GenericParam>* outer;

  public:
    TypeParameters(Program& owner, const Function& f)
        : program(owner), outer(owner.type_parameters) {
        if (!f.generics.empty()) {
            program.type_parameters = &f.generics;
        }
    }
    TypeParameters(Program& owner, const std::vector<GenericParam>& generics)
        : program(owner), outer(owner.type_parameters) {
        program.type_parameters = &generics;
    }
    TypeParameters(const TypeParameters&) = delete;
    TypeParameters& operator=(const TypeParameters&) = delete;
    ~TypeParameters() {
        program.type_parameters = outer;
    }
};
// R4c c5: a generic struct / enum template's own fields resolve with its parameters opaque.
class TemplateFields {
    Program& program;
    const std::vector<GenericParam>* outer;

  public:
    TemplateFields(Program& owner, const std::vector<GenericParam>& generics)
        : program(owner), outer(owner.type_parameters) {
        if (!generics.empty()) {
            program.type_parameters = &generics;
        }
        ++program.template_fields;
    }
    TemplateFields(const TemplateFields&) = delete;
    TemplateFields& operator=(const TemplateFields&) = delete;
    ~TemplateFields() {
        program.type_parameters = outer;
        --program.template_fields;
    }
};
struct Binding {
    Type type;
    int id;
    bool mut;
    WideConstant constant;
    std::optional<double> floating_constant = {};
    std::string link_name;
    bool poisoned = false;
    bool foreign = false; // R6a.7 slice 4: an `extern C let / var` (link_name = the C symbol)
};
// Struct layout arithmetic, saturating just above the storage limit (no overflow).
constexpr uint64_t saturated_size = storage_limit + 1;
// Returns the field's offset (--emit-layout reports it from this one rule).
uint64_t append_field(StorageLayout& record, StorageLayout field) {
    // Alignment is at least 1 for every layout; the floor keeps the division total.
    const auto align = std::max<uint64_t>(field.align, 1);
    auto offset = (record.size + align - 1) / align * align;
    record.size = std::min(saturated_size, offset + field.size);
    record.align = std::max(record.align, align);
    return offset;
}
StorageLayout finish_record(StorageLayout record) {
    record.size = (record.size + record.align - 1) / record.align * record.align;
    return record;
}
// Storage of a type from the storage of its parts (`part` lays out an element / error);
// `nominal` lays out a named struct or enum.
template <typename Part, typename Nominal>
StorageLayout layout_step(const Type& type, const Part& part, const Nominal& nominal) {
    if (type.form == Type::Result) {
        StorageLayout out{4, 4};
        append_field(out, part(*type.element));
        append_field(out, part(*type.error));
        return finish_record(out);
    }
    if (type.slice() || type.interface_reference() || type.owned_closure()) {
        return {16, 8}; // R4d d1: an interface reference = {data, vtable}
    }
    if (type.reference() || type.form == Type::Owner || type.pointer() || type.fn_pointer() ||
        type.null_niche()) {
        return {8, 8}; // H4.2c (D889): `T*?` = one pointer word, None = null
    }
    if (type.form == Type::Array) {
        if (type.length == Type::unsized) {
            return {};
        }
        auto element = part(*type.element);
        auto size = element.size != 0 && type.length > saturated_size / element.size
                        ? saturated_size
                        : element.size * type.length;
        return {size, element.align};
    }
    if (type.form == Type::Optional) {
        StorageLayout out{1, 1};
        append_field(out, part(*type.element));
        return finish_record(out);
    }
    if (type.name == "void" || type.form == Type::Parameter || type.form == Type::Interface) {
        // A type parameter's storage is its instance's (D115: never lowered); an interface
        // leaf exists only behind `&I` (R4d d1).
        return {};
    }
    if (auto bits = static_cast<uint64_t>(type.bits())) {
        auto bytes = (bits + 7) / 8;
        return {bytes, bytes};
    }
    if (type.simd()) {
        // H7.3 (D-H7.2, D903): `<N x T>` = N * size(T) rounded up to a power of two, aligned
        // to that size (x86-64 / riscv64 C ABI; aarch64's 16-byte cap waits for H7.0b).
        return simd_layout(type);
    }
    return nominal(type);
}
template <typename Nominal> StorageLayout layout_with(const Type& type, const Nominal& nominal) {
    return layout_step(
        type, [&](const Type& child) { return layout_with(child, nominal); }, nominal);
}
} // namespace
// R8.1: a generic instance's clone forms `T fails E` shapes nothing spelled (`JoinHandle<bool>
// fails i32` from `R fails i32`); lowering matches on them, so make the enum on demand.
Type instance_result_shape(Program& program, size_t unit, const Type& result) {
    return result_shape(program, *program.units[unit], result, Span{});
}
// R4c c5 (D473): a generic fn instance's clone maps a parametric shape (`Pair<T, u8>`) to the
// concrete instance for its substituted arguments, made on demand after checking.
Type substitute_instance_type(Program& program, const Type& parametric,
                              const std::function<Type(const Type&)>& substitute) {
    const Structure* structure = nullptr;
    const Enumeration* enumeration = nullptr;
    const std::vector<Type>* args = nullptr;
    if (auto s = program.structures->find(parametric.name); s != program.structures->end()) {
        structure = s->second->instance_of;
        args = &s->second->instance_args;
    } else if (auto e = program.enumerations->find(parametric.name);
               e != program.enumerations->end()) {
        enumeration = e->second->instance_of;
        args = &e->second->instance_args;
    }
    if (!args || (!structure && !enumeration)) {
        return parametric;
    }
    std::vector<Type> concrete;
    for (const auto& arg : *args) {
        concrete.push_back(substitute(arg));
    }
    return make_instance(program, structure, enumeration, std::move(concrete));
}
// H4.2: why `type` is an `Atomic<T>` instance whose T has no lock-free atomic (E0860), or empty.
// A generic clone's `Atomic<T>` is made by substitution with no use site, so the clone pass
// checks it.
std::string atomic_instance_lock_free(const Program& program, const Type& type) {
    if (type.form != Type::Named) {
        return {};
    }
    const auto found = program.structures->find(type.name.str());
    if (found == program.structures->end()) {
        return {};
    }
    const Structure* atomic = found->second;
    if (!atomic->instance_of || !is_atomic_module(atomic->module_name) ||
        atomic->name != "Atomic" || atomic->instance_args.size() != 1) {
        return {};
    }
    return atomic_lock_free(program, atomic->instance_args[0]);
}
Type projection_type(const Type& parameter, const std::string& name, bool borrows) {
    Type projection{parameter.name.str() + "." + name};
    projection.form = Type::Parameter;
    if (borrows) {
        // D124 + D760: one opaque loan set, exclusive (a `&mut` may hide inside), not Copy.
        projection.traits = std::make_shared<TypeTraits>();
        projection.traits->borrows = true;
        projection.traits->mutable_borrows = true;
    }
    return projection;
}
std::optional<std::pair<std::string, std::string>> projection_parts(const Type& t) {
    if (t.form != Type::Parameter) {
        return std::nullopt;
    }
    const std::string name = t.name.str();
    const auto dot = name.find('.');
    if (dot == std::string::npos) {
        return std::nullopt;
    }
    return std::pair{name.substr(0, dot), name.substr(dot + 1)};
}
Type project_associated(const Program& program, const GenericParam& parameter, const Type& argument,
                        const Type& projection) {
    const auto parts = projection_parts(projection);
    if (!parts) {
        return projection;
    }
    if (argument.form == Type::Parameter) {
        return projection_type(argument, parts->second, projection.borrow_parameter());
    }
    // c7 slice 3 (D735): a builtin scalar's operator Output is the scalar itself.
    // With bound args naming another type (`f32 impl ops::Mul<V>;`, bound `Mul<V>`) the
    // statement conformance's own Output is looked up below instead.
    for (size_t j = 0; j < parameter.interfaces.size(); ++j) {
        const auto* interface = parameter.interfaces[j].second;
        const auto written =
            j < parameter.interface_args.size() ? parameter.interface_args[j] : std::vector<Type>{};
        if (parts->second == "Output" && builtin_operator_conformance(argument, interface) &&
            std::ranges::all_of(written, [&](const Type& a) { return a == argument; })) {
            return argument;
        }
    }
    // is1-a2 review: a generic template's list conformance keys its associated types by the
    // template; a template parameter maps to the instance's argument.
    const std::vector<GenericParam>* template_params = nullptr;
    const std::vector<Type>* instance_args = nullptr;
    std::string template_key;
    if (auto s = program.structures->find(argument.name);
        s != program.structures->end() && s->second->instance_of) {
        template_params = &s->second->instance_of->generics;
        instance_args = &s->second->instance_args;
        template_key = s->second->instance_of->type.name.str();
    } else if (auto e = program.enumerations->find(argument.name);
               e != program.enumerations->end() && e->second->instance_of) {
        template_params = &e->second->instance_of->generics;
        instance_args = &e->second->instance_args;
        template_key = e->second->instance_of->type.name.str();
    }
    for (size_t j = 0; j < parameter.interfaces.size(); ++j) {
        const auto* interface = parameter.interfaces[j].second;
        auto found = program.associated_types.end();
        // c7 slice 5 (D737): the conformance with the bound's args first (`T: ops::Mul<f32>`
        // with V's `Mul<f32>` and `Mul<V>` projects `Mul<f32>.Output`).
        if (!interface->generics.empty() && template_key.empty()) {
            static const std::vector<Type> none;
            const auto& written =
                j < parameter.interface_args.size() ? parameter.interface_args[j] : none;
            found = program.associated_types.find(
                {interface,
                 argument.name.str() + '|' + bound_arguments_text(*interface, written, argument)});
        }
        if (found == program.associated_types.end()) {
            found = program.associated_types.find({interface, argument.name.str()});
        }
        if (found == program.associated_types.end() && !template_key.empty()) {
            found = program.associated_types.find({interface, template_key});
        }
        if (found == program.associated_types.end()) {
            continue;
        }
        if (auto type = found->second.find(parts->second); type != found->second.end()) {
            if (!template_params || !type_mentions_parameter(type->second)) {
                return type->second;
            }
            // is1-a7: a template parameter anywhere in the definition (`T`, `Pair<T>`,
            // `T*`, `Pair<T>[2]`) maps to the instance's argument. A projection on a template
            // parameter (`type Holder.Item = T.Item`) cannot be written (parser: E0003
            // "module-qualified types use '::'"), so none reaches here (is1-a7 review).
            std::function<Type(const Type&)> map = [&](const Type& t) -> Type {
                if (t.form == Type::Parameter) {
                    for (size_t i = 0; i < template_params->size() && i < instance_args->size();
                         ++i) {
                        if ((*template_params)[i].name == t.name.str()) {
                            return (*instance_args)[i];
                        }
                    }
                    return t;
                }
                if (!type_mentions_parameter(t)) {
                    return t;
                }
                if (t.form == Type::Named) {
                    // Instances are made on one thread (checker / partition), as in
                    // instances.cpp substitute.
                    return substitute_instance_type(const_cast<Program&>(program), t, map);
                }
                auto element = map(*t.element);
                if (t.form == Type::Result) {
                    return Type::result(std::move(element), map(*t.error));
                }
                if (t.form == Type::Array) {
                    return Type::array(std::move(element), t.length, t.length_text);
                }
                return Type::compose(t.form, std::move(element));
            };
            return map(type->second);
        }
    }
    return projection;
}
namespace {
using Measured = std::pair<StorageLayout, size_t>;
std::string aggregate_message(size_t limit) {
    return "aggregate nesting exceeds the compiler's stack-derived limit of " +
           std::to_string(limit) + " levels";
}
bool poisoned_nominal(const Program& program, const Type& type) {
    if (auto found = program.enumerations->find(type.name); found != program.enumerations->end()) {
        return found->second->poisoned;
    }
    auto found = program.structures->find(type.name);
    return found != program.structures->end() && found->second->poisoned;
}
// One nominal type's storage and aggregate depth, memoized in nominal_layouts / nominal_depths:
// the layouts pass and body-made instances (settle_pending_instances) share it, so both report
// a by-value cycle the same way. Owning indirection breaks recursion (`active` holds the types
// being measured).
Measured measure_layout(Program& program, std::set<std::string>& active, const Type& type,
                        Source& source, Span span) {
    const size_t aggregate_limit = depth_limits().aggregate;
    const auto check = [&](const Measured& measured) {
        if (measured.first.size > storage_limit) {
            source.fail("E0002", "aggregate layout exceeds 1 MiB", span);
        }
        if (measured.second > aggregate_limit) {
            source.fail("E0002", aggregate_message(aggregate_limit), span);
        }
        return measured;
    };
    if (type.form == Type::Optional && !type.null_niche()) { // H4.2c: a niche `T*?` is a word
        auto [inner, depth] = measure_layout(program, active, *type.element, source, span);
        StorageLayout out{1, 1};
        append_field(out, inner);
        return check({finish_record(out), depth + 1});
    }
    if (type.bits() || type.form == Type::Owner || type.reference() || type.pointer() ||
        type.fn_pointer() || type.null_niche() || type.form == Type::Parameter || type.simd()) {
        return {layout_with(type, [](const Type&) { return StorageLayout{}; }), 0};
    }
    if (type.form == Type::Array) {
        auto [inner, depth] = measure_layout(program, active, *type.element, source, span);
        auto size = inner.size != 0 && type.length > saturated_size / inner.size
                        ? saturated_size
                        : inner.size * type.length;
        return check({{size, inner.align}, depth + 1});
    }
    // A by-value use of a type that failed poisons the containing layout (D201).
    if (poisoned_nominal(program, type)) {
        throw Poisoned{};
    }
    if (active.contains(type.name)) {
        source.fail("E0102", "recursive by-value struct layout involving " + type.name, span);
    }
    if (auto found = program.nominal_layouts->find(type.name);
        found != program.nominal_layouts->end()) {
        return {found->second, program.nominal_depths->at(type.name)};
    }
    if (active.size() >= aggregate_limit) {
        source.fail("E0002", aggregate_message(aggregate_limit), span);
    }
    active.insert(type.name);
    size_t depth = 1;
    const auto record = [&](const std::vector<Field>& fields, const Structure* owner) {
        StorageLayout out;
        std::vector<StorageLayout> own;
        own.reserve(fields.size());
        for (const auto& field : fields) {
            auto [inner, field_depth] =
                check(measure_layout(program, active, field.type, source, span));
            // H3.1b2: a field `@layout::align(N)` raises the field's alignment, not its size;
            // H3.2a / H3.2b: a packed record caps it (clang pack rule per target, L13).
            own.push_back(
                owner ? layout::field_layout(inner, *owner, field, *program.target)
                      : layout::field_aligned(inner, layout::record_alignment(field.annotations)));
            append_field(out, own.back());
            depth = std::max(depth, field_depth + 1);
            check({out, depth});
        }
        // H3.3a: bitfields share units by the target's C rule (src/layout.cpp).
        if (owner && layout::has_bitfields(*owner)) {
            return layout::c_struct_places(*owner, own, *program.target).whole;
        }
        return finish_record(out);
    };
    StorageLayout result;
    if (type.traits && type.traits->enumeration) {
        result = {4, 4};
        for (const auto& variant : program.enumerations->at(type.name)->variants) {
            append_field(result, record(variant.fields, nullptr));
            check({result, depth});
        }
        result = finish_record(result);
    } else {
        const auto& structure = *program.structures->at(type.name);
        StorageLayout natural;
        if (structure.c_union) {
            // H3.1b3: every member at offset 0 (src/layout.cpp union_of).
            std::vector<StorageLayout> members;
            members.reserve(structure.fields.size());
            for (const auto& field : structure.fields) {
                auto [inner, field_depth] =
                    check(measure_layout(program, active, field.type, source, span));
                members.push_back(
                    layout::field_aligned(inner, layout::record_alignment(field.annotations)));
                depth = std::max(depth, field_depth + 1);
            }
            natural = layout::union_of(members);
        } else {
            natural = record(structure.fields, &structure);
        }
        // H3.1b: `@layout::align(N)` raises the record (one engine rule, src/layout.cpp).
        result = layout::aligned(natural, layout::record_alignment(structure.annotations));
    }
    check({result, depth});
    active.erase(type.name);
    (*program.nominal_layouts)[type.name] = result;
    (*program.nominal_depths)[type.name] = depth;
    return {result, depth};
}
} // namespace
StorageLayout storage_layout(const Program& program, const Type& type) {
    return layout_with(type,
                       [&](const Type& named) { return program.nominal_layouts->at(named.name); });
}
std::string layout_report(const Program& program) {
    std::map<std::string, std::string> records;
    for (const auto& unit : program.units) {
        const auto& module = unit->module;
        if (module.name == "std" || module.name.starts_with("std::") ||
            module.name.starts_with("std.")) {
            continue;
        }
        for (const auto& structure : module.structures) {
            const std::string key = structure.type.name.str();
            if (!structure.generics.empty() || structure.poisoned || !program.nominal_layouts ||
                !program.nominal_layouts->contains(key)) {
                continue;
            }
            const auto whole = program.nominal_layouts->at(key);
            std::string fields;
            StorageLayout running;
            std::vector<StorageLayout> owns;
            owns.reserve(structure.fields.size());
            for (const auto& field : structure.fields) {
                owns.push_back(layout::field_layout(storage_layout(program, field.type), structure,
                                                    field, *program.target));
            }
            // H3.3a: bitfield records place fields by the target's C rule.
            const bool bitfields = !structure.c_union && layout::has_bitfields(structure);
            const auto places = bitfields
                                    ? layout::c_struct_places(structure, owns, *program.target)
                                    : layout::RecordPlaces{};
            for (size_t i = 0; i < structure.fields.size(); ++i) {
                const auto& field = structure.fields[i];
                const auto own = owns[i];
                // A c union member sits at 0; a struct field where the engine's rule puts it.
                const uint64_t offset = structure.c_union ? 0
                                        : bitfields       ? places.fields[i].byte_offset
                                                          : append_field(running, own);
                std::string bits;
                if (bitfields && places.fields[i].bit_width != 0) {
                    bits = ",\"bit_offset\":" + std::to_string(places.fields[i].bit_offset) +
                           ",\"bit_width\":" + std::to_string(places.fields[i].bit_width);
                }
                fields += std::string(fields.empty() ? "" : ",") +
                          "{\"name\":" + json_string(field.name) +
                          ",\"offset\":" + std::to_string(offset) + bits +
                          ",\"size\":" + std::to_string(own.size) +
                          ",\"align\":" + std::to_string(own.align) + "}";
            }
            const char* kind = structure.c_union    ? "c union"
                               : structure.c_layout ? "c struct"
                               : structure.distinct ? "distinct"
                                                    : "struct";
            records[key] = "{\"name\":" + json_string(key) + ",\"kind\":\"" + kind +
                           "\",\"size\":" + std::to_string(whole.size) +
                           ",\"align\":" + std::to_string(whole.align) + ",\"fields\":[" + fields +
                           "]}";
        }
    }
    std::string out = "{\"records\":[";
    bool first = true;
    for (const auto& [name, record] : records) {
        out += (first ? "" : ",") + record;
        first = false;
    }
    return out + "]}\n";
}
namespace {
// Trait-dependent facts of one distinct type, built from its parts' memoized facts so a deep
// alias (`type A4000 = A3999[1]`) costs O(1) per use instead of re-walking its tree per level
// (see validate_array_storage). Valid once traits are final.
TypeFacts& type_facts(const Program& program, const Type& type) {
    auto& memo = *program.type_facts;
    if (auto found = memo.find(type.name.identity()); found != memo.end()) {
        return found->second;
    }
    const TypeFacts* element = type.element ? &type_facts(program, *type.element) : nullptr;
    const TypeFacts* error = type.error ? &type_facts(program, *type.error) : nullptr;
    // Arrays, optionals and results always carry their parts; a missing part adds nothing.
    const bool element_copyable = !element || element->copyable;
    const bool element_cleanup = element && element->cleanup;
    const bool error_copyable = !error || error->copyable;
    const bool error_cleanup = error && error->cleanup;
    TypeFacts facts;
    facts.name = type.name;
    facts.contains_result = !type.reference() && !type.pointer() &&
                            (type.form == Type::Result || (type.traits && type.traits->results) ||
                             (element && element->contains_result));
    facts.contains_linear =
        !type.reference() && !type.pointer() && !type.fn_pointer() &&
        ((type.traits && type.traits->linear) || (element && element->contains_linear) ||
         (error && error->contains_linear));
    facts.parameter_free = type.form != Type::Parameter && (!element || element->parameter_free) &&
                           (!error || error->parameter_free) &&
                           !(type.form == Type::Named && type.traits && type.traits->parametric);
    if (type.form == Type::Array) {
        facts.copyable = element_copyable;
        facts.cleanup = element_cleanup;
    } else if (type.form == Type::Result) {
        facts.copyable = element_copyable && error_copyable;
        facts.cleanup = element_cleanup || error_cleanup;
    } else if (type.form == Type::Named) {
        facts.copyable = !type.traits || type.traits->copyable;
        facts.cleanup = type.traits && type.traits->cleanup;
    } else if (type.form == Type::Parameter) {
        facts.copyable = type.copyable(); // opaque (D115) unless bounded by `Copy` (D458)
    } else {
        facts.copyable = type.form != Type::MutableReference && type.form != Type::Owner &&
                         (type.form != Type::Optional || element_copyable);
        facts.cleanup =
            type.form == Type::Owner || (type.form == Type::Optional && element_cleanup);
    }
    return memo.emplace(type.name.identity(), std::move(facts)).first->second;
}
// storage_layout() through the memo: computed on first need (a reference's referent is never
// laid out for the reference), then O(1).
StorageLayout memoized_layout(const Program& program, const Type& type) {
    auto& facts = type_facts(program, type);
    if (!facts.layout) {
        facts.layout = layout_step(
            type, [&](const Type& child) { return memoized_layout(program, child); },
            [&](const Type& named) { return program.nominal_layouts->at(named.name); });
    }
    return *facts.layout;
}
size_t saturating_add(size_t a, size_t b) {
    return b > SIZE_MAX - a ? SIZE_MAX : a + b;
}
// Result positions reached through struct fields and enum payloads, with multiplicity:
// `struct L1 { a: L0; b: L0; }` doubles them per level while source grows linearly, the same
// amplification as a doubling alias (whose own positions result_positions counts). Memoized
// per distinct type. Counting stops at references (they carry no obligation) and owners: the
// borrow engine keeps the positions behind an owner as one per-type summary, expanded only
// where a place projects into it (R4a.7, D105), which also keeps recursive nominal types finite.
size_t nominal_result_positions(Program& program, const Type& type) {
    if (type.reference() || type.form == Type::Owner || type.pointer()) {
        return 0;
    }
    auto& facts = type_facts(program, type);
    if (facts.nominal_results) {
        return *facts.nominal_results;
    }
    size_t count = 0;
    auto add_field = [&](const Type& field) {
        count = saturating_add(count, saturating_add(result_positions(program, field),
                                                     nominal_result_positions(program, field)));
    };
    if (type.form != Type::Named) {
        if (type.element) {
            count = saturating_add(count, nominal_result_positions(program, *type.element));
        }
        if (type.error) {
            count = saturating_add(count, nominal_result_positions(program, *type.error));
        }
    } else if (type.traits && type.traits->results) {
        if (type.traits->enumeration) {
            if (auto found = program.enumerations->find(type.name);
                found != program.enumerations->end()) {
                for (const auto& variant : found->second->variants) {
                    for (const auto& field : variant.fields) {
                        add_field(field.type);
                    }
                }
            }
        } else if (auto found = program.structures->find(type.name);
                   found != program.structures->end()) {
            for (const auto& field : found->second->fields) {
                add_field(field.type);
            }
        }
    }
    facts.nominal_results = count; // unordered_map references survive the inserts above
    return count;
}
// Each use of a type spends its nominal result positions from the same budget alias uses
// spend theirs from (one per source byte, at least 2^22): result tracking enumerates every
// position of every value.
void charge_nominal_results(Program& program, Source& source, const Type& type, Span span) {
    if (!program.type_facts) {
        program.type_facts = std::make_unique<std::unordered_map<const std::string*, TypeFacts>>();
    }
    spend_result_positions(program, source, nominal_result_positions(program, type));
    if (program.alias_result_positions > program.alias_result_budget) {
        source.fail("E0002",
                    "type uses reach more nested result positions (through aliases, struct fields "
                    "and enum payloads) than one per source byte (at least 4 Mi); results are "
                    "tracked per position",
                    span);
    }
}
// Values whose type is never spelled where they appear (inferred lets, call results, moves,
// match and if-let bindings) are tracked per result position too, so each one spends all of
// its positions, structural and nominal, from the same budget: `let a1 = a0;` copies every
// position of a0 in a few source bytes.
void charge_value_results(Program& program, Source& source, const Type& type, Span span) {
    if (!program.traits_final || !type.contains_result()) {
        return;
    }
    if (!program.type_facts) {
        program.type_facts = std::make_unique<std::unordered_map<const std::string*, TypeFacts>>();
    }
    spend_result_positions(
        program, source,
        saturating_add(result_positions(program, type), nominal_result_positions(program, type)));
    if (program.alias_result_positions > program.alias_result_budget) {
        source.fail("E0002",
                    "values reach more nested result positions (through aliases, struct fields "
                    "and enum payloads) than one per source byte (at least 4 Mi); results are "
                    "tracked per position",
                    span);
    }
}
// Whether nominal type `name` (an enumeration or a structure) holds an array by value; memoized
// once traits are final. A name that is neither has no fields, holds no array and is never
// memoized, so after settle_lowering_memos every lookup is a read (P1c 13).
bool nominal_contains_array(const Program& program, const std::string& name, bool enumeration) {
    if (program.traits_final) {
        if (auto hit = program.nominal_contains_array->find(name);
            hit != program.nominal_contains_array->end()) {
            return hit->second;
        }
    }
    bool found_array = false;
    if (enumeration) {
        for (const auto& variant : program.enumerations->at(name)->variants) {
            for (const auto& field : variant.fields) {
                found_array = found_array || contains_array(program, field.type);
            }
        }
    } else if (auto found = program.structures->find(name); found != program.structures->end()) {
        // H3.2a: a packed body holds `[S x i8]` stand-ins, so it moves through memory
        // (Passing::Indirect), never leaf by leaf.
        // H3.3a: so does a bitfield record (engine bytes `{iA, [n x i8]}`).
        found_array = layout::packed_cap(found->second->annotations) != 0 ||
                      (!found->second->c_union && layout::has_bitfields(*found->second));
        for (const auto& field : found->second->fields) {
            found_array = found_array || contains_array(program, field.type);
        }
    } else {
        return false;
    }
    if (program.traits_final) {
        program.nominal_contains_array->emplace(name, found_array);
    }
    return found_array;
}
} // namespace
void settle_lowering_memos(const Program& program) {
    if (!program.traits_final) {
        return;
    }
    for (const auto& [name, enumeration] : *program.enumerations) {
        (void)enumeration;
        nominal_contains_array(program, name, true);
    }
    for (const auto& [name, structure] : *program.structures) {
        (void)structure;
        nominal_contains_array(program, name, false);
    }
}
bool contains_array(const Program& program, const Type& type) {
    if (type.form == Type::Array) {
        return true;
    }
    if (type.reference() || type.form == Type::Owner || type.pointer()) {
        return false;
    }
    if (type.element && contains_array(program, *type.element)) {
        return true;
    }
    if (type.error && contains_array(program, *type.error)) {
        return true;
    }
    if (type.form != Type::Named || type.bits()) {
        return false;
    }
    return nominal_contains_array(program, type.name, type.traits && type.traits->enumeration);
}
namespace {
// DF.1a (D-DF8): whether `type` is, or by value holds, a `<linear T>` parameter of the body
// being checked: through optional / result / array wrappers and the fields of a generic struct
// or enum instance (the walk of the checker's holds_linear; `seen` stops recursive instances).
// Not memoized: the same spelling `T` names other parameters elsewhere.
bool holds_linear_parameter(const Program& program, const Type& type,
                            std::unordered_set<std::string>& seen) {
    if (type.pointer() || type.reference()) {
        return false;
    }
    if (program.type_facts) {
        // O(1) per distinct parameter-free type (its facts do not depend on the body being
        // checked): Type::contains_linear walks the whole element chain, and
        // validate_array_storage asks this per level of a deep alias (D^3 otherwise). Past
        // that, the walk below only finds a parameter or a parametric instance.
        const auto& facts = type_facts(program, type);
        if (facts.parameter_free) {
            return facts.contains_linear; // DF.4a: a `linear struct` value (or one holding it)
        }
    }
    if (type.contains_linear()) {
        return true; // DF.4a: a `linear struct` value (or one holding it)
    }
    if (type.form == Type::Parameter) {
        return program.type_parameters &&
               std::ranges::any_of(*program.type_parameters, [&](const GenericParam& parameter) {
                   return (parameter.linear || parameter.linear_bound) && parameter.type == type;
               });
    }
    if ((type.element && holds_linear_parameter(program, *type.element, seen)) ||
        (type.error && holds_linear_parameter(program, *type.error, seen))) {
        return true;
    }
    if (type.form != Type::Named || !type.traits || !type.traits->parametric ||
        type.traits->never_drops || !seen.insert(type.name.str()).second) {
        return false;
    }
    // D869: a `<linear T>` argument makes the instance linear, field or no field.
    const auto linear_argument = [&](const auto& instance) {
        if (!instance.instance_of) {
            return false;
        }
        const auto& declared = instance.instance_of->generics;
        for (size_t i = 0; i < declared.size() && i < instance.instance_args.size(); ++i) {
            if (declared[i].linear &&
                holds_linear_parameter(program, instance.instance_args[i], seen)) {
                return true;
            }
        }
        return false;
    };
    if (program.structures) {
        if (auto structure = program.structures->find(type.name);
            structure != program.structures->end()) {
            if (linear_argument(*structure->second)) {
                return true;
            }
            for (const auto& field : structure->second->fields) {
                if (holds_linear_parameter(program, field.type, seen)) {
                    return true;
                }
            }
        }
    }
    if (program.enumerations) {
        if (auto enumeration = program.enumerations->find(type.name);
            enumeration != program.enumerations->end()) {
            if (linear_argument(*enumeration->second)) {
                return true;
            }
            for (const auto& variant : enumeration->second->variants) {
                for (const auto& field : variant.fields) {
                    if (holds_linear_parameter(program, field.type, seen)) {
                        return true;
                    }
                }
            }
        }
    }
    return false;
}
bool holds_linear_parameter(const Program& program, const Type& type) {
    std::unordered_set<std::string> seen;
    return holds_linear_parameter(program, type, seen);
}
// E0901 for an array whose element holds a `<linear T>` parameter, anywhere inside `type`.
void reject_linear_arrays(const Program& program, Source& source, const Type& type, Span span) {
    if (type.form == Type::Array && holds_linear_parameter(program, *type.element)) {
        source.fail("E0901", "arrays of linear elements are not implemented yet", span);
    }
    if (type.element) {
        reject_linear_arrays(program, source, *type.element, span);
    }
    if (type.error) {
        reject_linear_arrays(program, source, *type.error, span);
    }
}
// Trait-dependent array checks run once nominal traits are settled.
// Memoized per distinct type: a type that passed once is not walked again.
void validate_array_storage(const Program& program, Source& source, const Type& type, Span span) {
    if (!program.type_facts) {
        program.type_facts = std::make_unique<std::unordered_map<const std::string*, TypeFacts>>();
    }
    if (type.form == Type::Array && holds_linear_parameter(program, *type.element)) {
        source.fail("E0901", "arrays of linear elements are not implemented yet", span);
    }
    // DF.1b: a view of any other element type is allowed; the per-name memo below would skip
    // the referent array (`Slice<T>` names every `T`), so check it here.
    if (type.slice() && holds_linear_parameter(program, *type.element->element)) {
        source.fail("E0901", "views of linear elements are not implemented yet", span);
    }
    auto& facts = type_facts(program, type);
    if (facts.storage_valid) {
        return;
    }
    if (type.form == Type::Array) {
        // DF.1a: noncopyable / destructor elements are stored (dropped in reverse index
        // order). A result-bearing element is a rule, not a limitation: each result is handled
        // where it is made, never parked in an indexed slot (D-DF8).
        if (type_facts(program, *type.element).contains_result) {
            source.fail("E0301",
                        "an array element cannot hold a result: handle each result where it "
                        "is made",
                        span);
        }
    }
    if (type.element) {
        validate_array_storage(program, source, *type.element, span);
    }
    if (type.error) {
        validate_array_storage(program, source, *type.error, span);
    }
    if (!type.reference() && type.form != Type::Owner &&
        memoized_layout(program, type).size > storage_limit) {
        source.fail("E0002",
                    "implementation limit: a value may occupy at most 1 MiB (" +
                        std::to_string(storage_limit) + " bytes)",
                    span);
    }
    facts.storage_valid = true; // unordered_map references survive the rehashes above
}
// R4c c5: the instances made in a body (traits_final) get their layout once the outermost one
// has every field resolved, through the same measure_layout the layouts pass uses (a by-value
// cycle is E0102, the size and depth limits E0002), then the storage checks of the field types
// resolved meanwhile run. A failure poisons the whole group (D201) and rethrows.
void settle_pending_instances(Program& program) {
    const auto names = std::move(program.unsettled_instances);
    const auto checks = std::move(program.deferred_storage);
    program.unsettled_instances.clear();
    program.deferred_storage.clear();
    try {
        std::set<std::string> active;
        for (const auto& name : names) {
            const Type* type = nullptr;
            const Unit* owner = nullptr;
            Span span;
            if (auto found = program.structures->find(name); found != program.structures->end()) {
                type = &found->second->type;
                owner = found->second->instance_of->generic_unit;
                span = found->second->span;
            } else {
                auto& made = *program.enumerations->at(name);
                type = &made.type;
                owner = made.instance_of->generic_unit;
                span = made.span;
            }
            active.clear();
            measure_layout(program, active, *type, *owner->source, span);
        }
        for (const auto& check : checks) {
            validate_array_storage(program, *check.unit->source, check.type, check.span);
        }
    } catch (...) {
        program.unsettled_instances = names;
        discard_pending_instances(program);
        throw;
    }
}
// `T.from_le_bytes([..])` / `from_be_bytes` / `from_ne_bytes` on an integer T: an array literal
// argument that folds to a scalar (H7.1), so it is no composite constant.
static bool int_bytes_call(const Expr& e) {
    if (e.kind != Expr::Call || e.args.size() != 1 || !e.args[0] ||
        e.args[0]->kind != Expr::ArrayLiteral) {
        return false;
    }
    const auto dot = e.text.find('.');
    if (dot == std::string::npos) {
        return false;
    }
    const std::string_view member = std::string_view(e.text).substr(dot + 1);
    return Type{e.text.substr(0, dot)}.integer() &&
           (member == "from_le_bytes" || member == "from_be_bytes" || member == "from_ne_bytes");
}
// Struct, variant, `new` or array value anywhere in an initializer (iterative: parser-bounded
// but untrusted depth). The byte array of `T.from_le_bytes([..])` folds to a scalar: not one.
bool composite_value(const Expr& root) {
    std::vector<const Expr*> pending{&root};
    while (!pending.empty()) {
        const Expr& e = *pending.back();
        pending.pop_back();
        if (int_bytes_call(e)) {
            for (const auto& byte : e.args[0]->args) {
                if (byte) {
                    pending.push_back(byte.get());
                }
            }
            continue;
        }
        switch (e.kind) {
        case Expr::Initializer:
        case Expr::Variant:
        case Expr::New:
        case Expr::ArrayLiteral:
        case Expr::ArrayRepeat:
            return true;
        default:
            break;
        }
        for (const auto& arg : e.args) {
            if (arg) {
                pending.push_back(arg.get());
            }
        }
    }
    return false;
}
// R4c c2 slice 4 (D570): a resolved impl target other than a struct: an enum or a primitive
// scalar (integer, float, bool, char). Composites and parameters stay E0901.
// R4b b7 (D745): whether a type holds a reference to reference-containing storage (`&R`,
// R a ref struct) anywhere. Two-level loans exist for a parameter's or local's top level only.
static bool references_borrowing(const Type& t) {
    if (t.pointer() || t.fn_pointer()) {
        return false;
    }
    if (t.reference() && t.element && t.element->contains_borrow()) {
        return true;
    }
    return (t.element && references_borrowing(*t.element)) ||
           (t.error && references_borrowing(*t.error));
}
// R4b b7 (D745): whether place `e` is reached through a shared reference (`self.m` with
// `self: &M`): a `&mut` field read there grants no write access (`&` of `&mut` is shared).
static bool through_shared(const Expr& e) {
    for (const Expr* at = &e; at->is_place && !at->args.empty();) {
        if (at->kind == Expr::Dereference) {
            return at->args[0]->type.form == Type::SharedReference;
        }
        if (at->kind != Expr::Member && at->kind != Expr::Index) {
            return false;
        }
        at = at->args[0].get();
    }
    return false;
}
static bool impl_target(const Program& program, const Type& t) {
    if (t.form != Type::Named) {
        return false;
    }
    return program.enumerations->contains(t.name) || t.numeric() || t.name == "bool" ||
           t.character();
}
// R5c.1 (D-R5c.10): the built-in owners of sealed std methods. `View` owners (`Slice`,
// `SliceMut`) take one element param `T`; scalar owners (ints, floats, `StringView`) none.
enum class SealedOwner : uint8_t { None, Scalar, View };
static SealedOwner sealed_owner(const std::string& owner) {
    if (owner == "Slice" || owner == "SliceMut") {
        return SealedOwner::View;
    }
    const Type named{owner};
    return named.numeric() || named.string_view() ? SealedOwner::Scalar : SealedOwner::None;
}
// The internal name of an owner the unit spells through a built-in type import (`fn
// StringView.m` in std after `import std::string::StringView;`), else the owner as written.
static std::string builtin_owner(const Unit& unit, const std::string& owner) {
    const auto alias = unit.builtin_types.find(owner);
    return alias == unit.builtin_types.end() ? owner : alias->second;
}
static const std::vector<GenericParam>& sealed_view_params() {
    static const std::vector<GenericParam> params = [] {
        GenericParam t;
        t.name = "T";
        return std::vector<GenericParam>{t};
    }();
    return params;
}
class Checker {
    Source& s;
    Module& module;
    Unit& unit;
    Program& program;
    std::map<std::string, Function*> functions;
    std::vector<std::map<std::string, Binding>> scopes{1};
    int next_id = 0;
    // Local symbol ids are per module (one Checker per unit) and stored as int: checked, so a
    // module can never wrap them (a module of at most source_size_limit() bytes stays far below).
    int fresh_id(Span span) {
        if (next_id == INT32_MAX) {
            s.fail("E0002", "module has more than 2^31 - 1 local bindings and temporaries", span);
        }
        return next_id++;
    }

  public:
    // R6a.7 slice 4: an `extern C let / var` binds at module scope beside the constants; a
    // Name naming it carries the C symbol as link_name (lowering: an external global).
    void bind_foreign(const GlobalDeclaration& g) {
        auto& scope = scopes.front();
        if (scope.contains(g.name)) {
            s.fail("E0101", "duplicate module item '" + g.name + "'", g.span);
        }
        const int id = fresh_id(g.span);
        scope[g.name] = {g.type, id, g.mutable_binding, {}, {}, g.link_name, false, true};
        foreign_symbols.insert(id);
    }
    // H4.3: a `static` binds at module scope, never assignable; a Name naming it carries its
    // global as link_name (lowering: the defining CGU's global, else a hidden declaration).
    // `name` = the local spelling: the declaration's own, or an `import m::NAME` (HX1.4).
    void bind_static(const GlobalDeclaration& g, const std::string& name, Span span) {
        auto& scope = scopes.front();
        if (scope.contains(name)) {
            s.fail("E0101", "duplicate module item '" + name + "'", span);
        }
        const int id = fresh_id(span);
        scope[name] = {g.type, id, false, {}, {}, g.link_name};
        static_symbols.insert(id);
    }

  private:
    // H4.3: binding ids of this module's statics (E0862 on assignment).
    std::unordered_set<int> static_symbols;
    // Binding ids of `extern C let / var` (E0601 / E0602 checks on a place's root Name).
    std::unordered_set<int> foreign_symbols;
    // The `extern C let / var` binding id at the root of place `e`, or -1.
    int foreign_root(const Expr& e) const {
        const Expr* root = &e;
        while ((root->kind == Expr::Member || root->kind == Expr::Index) &&
               !root->args[0]->type.reference()) {
            root = root->args[0].get();
        }
        return root->kind == Expr::Name && foreign_symbols.contains(root->symbol) ? root->symbol
                                                                                  : -1;
    }
    // One entry per enclosing loop: whether a `break` targets it, its L5 label (empty = none)
    // and whether a labeled jump names it.
    struct LoopFrame {
        bool broke = false;
        bool label_used = false;
        std::string_view label;
    };
    std::vector<LoopFrame> loop_breaks;
    bool constant_initializer = false;
    // The per-expression state a Stop can leave behind mid-expression, restored on scope exit
    // (a balanced expression already restored it, so restoring again is a no-op).
    class Unwind {
        Checker& checker;
        size_t depth, loops;
        bool constant, unsized;

      public:
        explicit Unwind(Checker& owner)
            : checker(owner), depth(owner.scopes.size()), loops(owner.loop_breaks.size()),
              constant(owner.constant_initializer), unsized(owner.allow_unsized) {}
        Unwind(const Unwind&) = delete;
        Unwind& operator=(const Unwind&) = delete;
        ~Unwind() {
            // pop_back, not resize: shrinking never allocates, and a destructor must not throw.
            while (checker.scopes.size() > depth) {
                checker.scopes.pop_back();
            }
            while (checker.loop_breaks.size() > loops) {
                checker.loop_breaks.pop_back();
            }
            checker.constant_initializer = constant;
            checker.allow_unsized = unsized;
        }
    };
    Type result;
    // The function whose body is being checked (null outside bodies: constants, defaults).
    Function* current_function = nullptr;
    // `scopes` index where the current body's own scopes start (below it: module constants).
    size_t scope_floor = 1;
    // Nesting of `unsafe { }` blocks around the statement being checked (D556).
    size_t unsafe_depth = 0;
    // `*p` nodes that are the projected root of a `&raw` operand: address only, no access.
    std::unordered_set<const Expr*> raw_operands;
    // D667: places checked as places, not read as values (assignment targets, borrow / `&raw`
    // operands, member / index bases); any other place rooted at a raw `*p` is a value read.
    std::unordered_set<const Expr*> place_operands;
    // The expression statement being checked: the one place a block `static_assert` may sit.
    const Expr* assert_statement = nullptr;
    struct PlaceMark {
        std::unordered_set<const Expr*>& set;
        const Expr* expr;
        PlaceMark(std::unordered_set<const Expr*>& marks, const Expr* marked)
            : set(marks), expr(marked) {
            set.insert(expr);
        }
        PlaceMark(const PlaceMark&) = delete;
        PlaceMark& operator=(const PlaceMark&) = delete;
        ~PlaceMark() {
            set.erase(expr);
        }
    };
    // D667: `let r = *p` copies the pointee out with no loan, like `p.read()` (D665): a value
    // read of a raw-rooted place whose type holds a borrow is E0102; `&*p` (D662) and writes
    // stay places. Generic instances re-check through `raw_value_read`.
    void raw_value_check(Expr& e) {
        if (place_operands.contains(&e)) {
            return;
        }
        const Expr* root = &e;
        while ((root->kind == Expr::Member || root->kind == Expr::Index) &&
               !root->args[0]->type.reference()) {
            root = root->args[0].get();
        }
        if (root->kind != Expr::Dereference || !root->args[0]->type.pointer()) {
            return;
        }
        e.raw_value_read = true;
        if (stores_borrow(e.type)) {
            s.fail("E0102",
                   "`*p` copies `" + display_type(e.type) +
                       "` out of raw memory with no lifetime; a pointee holding a borrow cannot "
                       "be read by value (D667); reborrow a field with `&(*p).f` instead",
                   e.span);
        }
    }
    struct DepthRestore {
        size_t& depth;
        size_t saved;
        DepthRestore(size_t& d, size_t value) : depth(d), saved(d) {
            depth = value;
        }
        DepthRestore(const DepthRestore&) = delete;
        DepthRestore& operator=(const DepthRestore&) = delete;
        ~DepthRestore() {
            depth = saved;
        }
    };
    // D110: `move local.f..` of a field that needs cleanup -> record its path for lowering's
    // per-field drop flags. Whether the move is allowed is the borrow checker's call. In a
    // generic fn a field of a parameter type may need cleanup in some instance: record it too
    // (instances copy the paths; a flag whose field needs no cleanup there is never read).
    void record_partial_move(const Expr& moved) {
        if (!current_function || moved.kind != Expr::Member ||
            !(moved.type.needs_cleanup() || type_mentions_parameter(moved.type))) {
            return;
        }
        std::vector<size_t> path;
        const Expr* at = &moved;
        for (; at->kind == Expr::Member; at = at->args[0].get()) {
            path.push_back(at->field_indices[0]);
        }
        if (at->kind != Expr::Name || !at->link_name.empty() || at->symbol < 0) {
            return;
        }
        std::reverse(path.begin(), path.end());
        auto& moves = current_function->partial_moves;
        std::pair<int, std::vector<size_t>> entry{at->symbol, std::move(path)};
        auto place = std::lower_bound(moves.begin(), moves.end(), entry);
        if (place == moves.end() || *place != entry) {
            moves.insert(place, std::move(entry));
        }
    }
    Enumeration* enum_named(const std::string& name, Span span,
                            std::shared_ptr<const TypeArguments> args = nullptr) {
        Module* target = &module;
        auto member = name;
        if (auto selected = module_member(program, unit, name)) {
            target = selected->first;
            member = selected->second;
        } else if (name.find('.') != std::string::npos) {
            return nullptr;
        }
        if (find_alias(*target, member)) {
            // `Alias.variant` qualifies through the alias like any other type use; a generic
            // alias takes the path's args (`OptA<u8>.some`, D477).
            Type written{name};
            written.args = std::move(args);
            auto type = resolve_type(program, unit, written, span);
            auto aliased = program.enumerations->find(type.name);
            return aliased == program.enumerations->end() ? nullptr : aliased->second;
        }
        auto found = program.enumerations->find(target->name + '.' + member);
        if (found == program.enumerations->end()) {
            return nullptr;
        }
        if (target != &module && !found->second->public_symbol) {
            s.fail("E0111", "enum '" + name + "' is private to module " + target->name, span);
        }
        if (found->second->poisoned) {
            throw Poisoned{};
        }
        return found->second;
    }
    std::optional<std::pair<Enumeration*, size_t>> variant_named(const std::string& name, Span span,
                                                                 std::optional<Type> expected = {},
                                                                 const Expr* path = nullptr) {
        auto dot = name.find_last_of('.');
        if (dot == std::string::npos) {
            return {};
        }
        Enumeration* enumeration = nullptr;
        if (dot == 0) {
            if (expected && expected->traits && expected->traits->enumeration) {
                enumeration = program.enumerations->at(expected->name);
            }
            if (!enumeration) {
                s.fail("E0102", "a contextual enum variant requires an expected enum type", span);
            }
        } else {
            enumeration = enum_named(name.substr(0, dot), span,
                                     path && path->type_args_on_type ? path->type_args : nullptr);
        }
        if (!enumeration) {
            return {};
        }
        if (!enumeration->generics.empty()) {
            // R4c c5 (D472): `Opt<u8>.some` names the instance; a bare `Opt.some` takes the
            // expected instance of the template (a let annotation, parameter, match scrutinee).
            if (path && path->type_args && path->type_args_on_type) {
                Type written{name.substr(0, dot)};
                written.args = path->type_args;
                auto instance = resolve_type(program, unit, written, span);
                enumeration = program.enumerations->at(instance.name);
            } else if (auto e = expected ? program.enumerations->find(expected->name)
                                         : program.enumerations->end();
                       e != program.enumerations->end() && e->second->instance_of == enumeration) {
                enumeration = e->second;
            } else {
                s.fail("E0102",
                       "generic enum '" + name.substr(0, dot) +
                           "' needs type arguments here: write " + name.substr(0, dot) + "<..>." +
                           name.substr(dot + 1) + " or give an expected type",
                       span);
            }
        }
        auto tag = name.substr(dot + 1);
        for (size_t i = 0; i < enumeration->variants.size(); ++i) {
            const auto& variant = enumeration->variants[i];
            if (variant.name == tag && variant.inactive) {
                // H5.4b (D-H5.11): unresolved in this configuration; say what activates it.
                std::string message = "enum variant '";
                message.append(tag).append("' is inactive in this configuration (needs");
                for (const auto& condition : variant.target_conditions) {
                    message.append(" ").append(annotation_text(condition));
                }
                message.append(")");
                s.fail("E0100", message, span);
            }
            if (variant.name == tag) {
                return std::pair{enumeration, i};
            }
        }
        probe_variant(*enumeration, tag);
        s.fail("E0100", "unknown enum variant '" + tag + "'", span);
    }
    std::pair<const Field*, size_t> variant_field(const Enumeration& enumeration, size_t variant,
                                                  const std::string& name, Span span) {
        const auto& fields = enumeration.variants[variant].fields;
        for (size_t i = 0; i < fields.size(); ++i) {
            if (fields[i].name == name) {
                if (!fields[i].public_symbol && enumeration.module_name != module.name) {
                    s.fail("E0111", "enum payload field '" + name + "' is private", span);
                }
                return {&fields[i], i};
            }
        }
        s.fail("E0100", "unknown enum payload field '" + name + "'", span);
    }
    // H5.4b (D-H5.11): an arm naming a gated variant repeats its conditions (as a set of
    // stacked annotations), so the pairing holds in every configuration.
    void gated_arm(const MatchArm& arm, const Variant& variant) {
        if (variant.target_conditions.empty()) {
            return;
        }
        auto texts = [](const std::vector<TargetPredicate>& conditions) {
            std::vector<std::string> result;
            result.reserve(conditions.size());
            for (const auto& condition : conditions) {
                result.push_back(annotation_text(condition));
            }
            std::sort(result.begin(), result.end());
            result.erase(std::unique(result.begin(), result.end()), result.end());
            return result;
        };
        const auto wanted = texts(variant.target_conditions);
        if (texts(arm.target_conditions) != wanted) {
            std::string needs;
            for (const auto& text : wanted) {
                needs += (needs.empty() ? "" : " ") + text;
            }
            s.fail("E0122",
                   "an arm for gated variant '" + variant.name +
                       "' repeats its conditions: " + needs,
                   arm.span);
        }
    }
    void check_match(Expr& e, std::optional<Type> expected, bool statement_context) {
        e.statement_match = statement_context;
        expression(e.args[0]);
        const bool borrowed = e.args[0]->type.reference();
        const auto& type = borrowed ? *e.args[0]->type.element : e.args[0]->type;
        if (type.integer() || type.character()) {
            check_value_match(e, type, std::move(expected), statement_context);
            return;
        }
        if (const auto* d = distinct_structure(program, type); d && d->c_enum) {
            // R6a.7 slice 3 (spec 14): an open c enum matches its raw value; `.name` arms are
            // its constants, and `_` is required even when every constant is listed (E0604).
            const bool fallback = std::ranges::any_of(
                e.arms, [](const auto& arm) { return arm->wildcard && !arm->guard; });
            if (!fallback) {
                s.fail("E0604",
                       "a match on c enum '" + d->name + "' needs a `_` arm: any " +
                           display_type(d->fields[0].type) + " value is a valid '" + d->name + "'",
                       e.span);
            }
            const Type repr = d->fields[0].type;
            const Type enum_type = type; // `type` views e.args[0], rewrapped below
            dereference(e.args[0]);
            auto wrapped = std::make_unique<Expr>();
            wrapped->kind = Expr::PointerMethod;
            wrapped->text = "distinct_repr";
            wrapped->span = e.args[0]->span;
            wrapped->type = repr;
            wrapped->args.push_back(std::move(e.args[0]));
            e.args[0] = std::move(wrapped);
            for (auto& arm : e.arms) {
                if (arm->variant.empty()) {
                    continue;
                }
                const auto [_, member] = c_enum_member(arm->variant, enum_type);
                if (!member || !arm->fields.empty()) {
                    s.fail("E0100",
                           "c enum '" + d->name + "' has no constant '" + arm->variant.substr(1) +
                               "'",
                           arm->span);
                }
                MatchArm::ValuePattern pattern;
                pattern.span = arm->span;
                pattern.low = c_enum_literal(*member, arm->span);
                arm->values.push_back(std::move(pattern));
                arm->variant.clear();
            }
            check_value_match(e, repr, std::move(expected), statement_context);
            return;
        }
        if (!type.traits || !type.traits->enumeration) {
            s.fail("E0102", "match requires a tagged enum scrutinee", e.span);
        }
        const auto& enumeration = *program.enumerations->at(type.name);
        std::set<size_t> covered;
        bool wildcard = false;
        bool all_return = true;
        std::optional<Type> common = std::move(expected);
        for (auto& arm : e.arms) {
            if (wildcard) {
                s.fail("E0311", "a match arm after the catch-all is unreachable", arm->span);
            }
            scopes.emplace_back();
            // A borrowed scrutinee leaves nested results with their owner (R4a.7, D148): an
            // ignored or omitted payload discards nothing.
            if (arm->wildcard) {
                for (size_t v = 0; v < enumeration.variants.size() && !borrowed; ++v) {
                    if (!covered.contains(v)) {
                        for (const auto& field : enumeration.variants[v].fields) {
                            if (field.type.contains_result()) {
                                s.fail("E0301",
                                       "a catch-all cannot silently discard a nested result; bind "
                                       "and handle it or explicitly discard the scrutinee",
                                       arm->span);
                            } else if (field.type.contains_linear()) {
                                fail_unconsumed(field.type,
                                                "a catch-all cannot drop a linear payload; bind it",
                                                arm->span);
                            }
                        }
                    }
                }
                wildcard = !arm->guard;
            } else {
                if (!arm->values.empty()) {
                    s.fail("E0102", "literal and range patterns need an integer or char scrutinee",
                           arm->span);
                }
                // D486: a variant arm of an owned match takes the value apart (payload moved
                // out or dropped field by field), which would skip the enum's destructor.
                if (!borrowed && enumeration.has_destructor()) {
                    s.fail("E0206",
                           "cannot match '" + enumeration.name +
                               "' by value: it has a custom destructor (match a borrow instead)",
                           arm->span);
                }
                if ((type.form == Type::Result) != arm->positional) {
                    s.fail("E0102",
                           "result patterns use ok(...) / err(...); enum patterns use .variant",
                           arm->span);
                }
                auto variant = variant_named(arm->variant, arm->span, type);
                arm->variant_index = variant->second;
                gated_arm(*arm, enumeration.variants[arm->variant_index]);
                index_variant(arm->variant, arm->span, enumeration, arm->variant_index);
                if (type.form == Type::Result &&
                    arm->fields.size() != enumeration.variants[arm->variant_index].fields.size()) {
                    s.fail("E0102", "result pattern payload count does not match its variant",
                           arm->span);
                }
                // D649: a guarded arm covers nothing; after an unguarded arm of its variant it
                // is unreachable.
                if (arm->guard ? covered.contains(arm->variant_index)
                               : !covered.insert(arm->variant_index).second) {
                    s.fail("E0311", "duplicate enum match arm", arm->span);
                }
                std::set<size_t> fields;
                for (size_t i = 0; i < arm->fields.size(); ++i) {
                    auto [field, index] =
                        variant_field(enumeration, arm->variant_index, arm->fields[i], arm->span);
                    if (!fields.insert(index).second) {
                        s.fail("E0101", "duplicate payload field in match pattern", arm->span);
                    }
                    arm->field_indices.push_back(index);
                    auto binding_type =
                        borrowed ? Type::compose(e.args[0]->type.form, field->type) : field->type;
                    arm->types.push_back(binding_type);
                    charge_value_results(program, s, binding_type, arm->span);
                    arm->symbols.push_back(
                        arm->bindings[i] == "_"
                            ? -1
                            : bind(arm->bindings[i], binding_type, false, arm->span));
                    if (!borrowed && arm->bindings[i] == "_" && field->type.contains_result()) {
                        s.fail("E0301",
                               "a nested result payload must be bound and handled or explicitly "
                               "discarded",
                               arm->span);
                    } else if (!borrowed && arm->bindings[i] == "_" &&
                               field->type.contains_linear()) {
                        fail_unconsumed(field->type, "a linear payload cannot be bound to `_`",
                                        arm->span);
                    }
                }
                const auto& payload = enumeration.variants[arm->variant_index].fields;
                for (size_t i = 0; i < payload.size(); ++i) {
                    if (!borrowed && !fields.contains(i) && payload[i].type.contains_result()) {
                        s.fail(
                            "E0301",
                            "a result-bearing payload field cannot be omitted from a match pattern",
                            arm->span);
                    } else if (!borrowed && !fields.contains(i) &&
                               payload[i].type.contains_linear()) {
                        fail_unconsumed(payload[i].type,
                                        "a linear payload field cannot be omitted from a match "
                                        "pattern",
                                        arm->span);
                    }
                }
            }
            match_guard(*arm);
            match_arm_body(*arm, common, statement_context, all_return);
            scopes.pop_back();
        }
        // H5.4b: exhaustive per configuration: inactive variants need no arm.
        const auto active = static_cast<size_t>(
            std::count_if(enumeration.variants.begin(), enumeration.variants.end(),
                          [](const Variant& variant) { return !variant.inactive; }));
        if (!wildcard && covered.size() != active) {
            s.fail("E0310", "enum match must cover every variant or include a catch-all", e.span);
        }
        e.type = common.value_or(Type{"void"});
        e.terminates = all_return;
    }
    // L8 (D649): the guard runs with the arm's bindings in scope and must not move anything
    // (a failed guard re-dispatches to later arms, which still see the scrutinee whole).
    static const Expr* guard_move(const Expr& e) {
        if (e.kind == Expr::Move) {
            return &e;
        }
        for (const auto& arg : e.args) {
            if (const Expr* found = arg ? guard_move(*arg) : nullptr) {
                return found;
            }
        }
        return nullptr;
    }
    void match_guard(MatchArm& arm) {
        if (!arm.guard) {
            return;
        }
        expression(arm.guard, Type{"bool"});
        if (arm.guard->type != Type{"bool"}) {
            s.fail("E0102",
                   "a match guard must be 'bool', found '" + display_type(arm.guard->type) + "'",
                   arm.guard->span);
        }
        if (const Expr* moved = guard_move(*arm.guard)) {
            s.fail("E0313", "a match guard cannot move a value; borrow it or test a copy instead",
                   moved->span);
        }
    }
    void match_arm_body(MatchArm& arm, std::optional<Type>& common, bool statement_context,
                        bool& all_return) {
        Type arm_type;
        if (arm.body) {
            if (!statement_context) {
                s.fail("E0901",
                       "block arms in value-producing match expressions are not implemented",
                       arm.span);
            }
            arm.terminates = statement(*arm.body, false);
        } else {
            expression(arm.expr, common);
            arm_type = arm.expr->type;
        }
        if (!arm.terminates) {
            if (!common) {
                common = arm_type;
            } else if (*common != arm_type) {
                s.fail("E0102", "match arms must have a common result type", arm.span);
            }
        }
        all_return = all_return && arm.terminates;
    }
    static std::string wide_decimal(Wide n) {
        if (n == 0) {
            return "0";
        }
        const bool negative = n < 0;
        std::string digits;
        for (; n != 0; n /= 10) {
            auto digit = static_cast<int>(n % 10);
            digits.push_back(static_cast<char>('0' + (digit < 0 ? -digit : digit)));
        }
        if (negative) {
            digits.push_back('-');
        }
        return {digits.rbegin(), digits.rend()};
    }
    // Integer / char match (R2.2, D539-D543): literal, inclusive-range and or-patterns. Patterns
    // never overlap (E0311), so lowering may test them in any order; without `_` the patterns
    // must cover the whole domain (E0310).
    void check_value_match(Expr& e, const Type& type, std::optional<Type> expected,
                           bool statement_context) {
        if (e.args[0]->type.reference()) {
            s.fail("E0102", "integer and char matches take a value; dereference the scrutinee",
                   e.args[0]->span);
        }
        struct Interval {
            Wide low, high;
            Span span;
            size_t arm;
        };
        std::vector<Interval> intervals;
        bool wildcard = false;
        bool all_return = true;
        std::optional<Type> common = std::move(expected);
        size_t arm_index = 0;
        for (auto& arm : e.arms) {
            ++arm_index;
            if (wildcard) {
                s.fail("E0311", "a match arm after the catch-all is unreachable", arm->span);
            }
            if (arm->wildcard) {
                wildcard = !arm->guard;
            } else if (arm->values.empty()) {
                s.fail("E0102",
                       "a " + display_type(type) +
                           " match takes literal, `a..=b` range or `_` patterns",
                       arm->span);
            }
            for (auto& pattern : arm->values) {
                auto bound = [&](E& value) {
                    expression(value, type);
                    if (value->type != type) {
                        s.fail("E0102",
                               "pattern of type '" + display_type(value->type) +
                                   "' cannot match a '" + display_type(type) + "' value",
                               value->span);
                    }
                    if (!value->constant) {
                        s.fail("E0102", "a match pattern must be a constant literal", value->span);
                    }
                    return *value->constant;
                };
                const Wide low = bound(pattern.low);
                Wide high = pattern.high ? bound(pattern.high) : low;
                if (pattern.exclusive) {
                    // L8 (D-C220): `a..b` stops before `b`; fold to the inclusive last value.
                    if (high <= low) {
                        s.fail("E0312",
                               "empty range pattern: " + wide_decimal(low) + ".." +
                                   wide_decimal(high) + " matches no value",
                               pattern.span);
                    }
                    high -= 1; // == pattern.last(); the AST bound stays as written
                } else if (high < low) {
                    s.fail("E0312",
                           "empty range pattern: " + wide_decimal(low) + " is above " +
                               wide_decimal(high),
                           pattern.span);
                }
                if (!arm->guard) { // D649: a guarded arm neither covers nor overlaps
                    intervals.push_back({low, high, pattern.span, arm_index});
                }
            }
            scopes.emplace_back();
            match_guard(*arm);
            match_arm_body(*arm, common, statement_context, all_return);
            scopes.pop_back();
        }
        std::sort(intervals.begin(), intervals.end(),
                  [](const Interval& a, const Interval& b) { return a.low < b.low; });
        // Sweep with the interval reaching furthest so far, so a wide pattern clashes with every
        // later-sorted pattern it covers, not only its sort neighbour. Each clash pairs the arm
        // later in source order with the earlier one it overlaps. The first clash's later arm is
        // the diagnostic; every earlier arm it overlaps is related, and every other later arm is
        // a related "also overlaps" location.
        // Related locations are keyed by arm (an or-pattern has one interval per alternative), and
        // each pattern is listed once.
        std::optional<Diagnostic> overlap;
        size_t primary = 0;
        std::vector<size_t> listed;
        auto relate = [&](const Interval& at, std::string message) {
            if (std::find(listed.begin(), listed.end(), at.span.start) == listed.end()) {
                listed.push_back(at.span.start);
                overlap->related.push_back({s.locate(at.span), std::move(message)});
            }
        };
        for (size_t i = 1, reach = 0; i < intervals.size(); ++i) {
            const auto& previous = intervals[reach];
            const auto& next = intervals[i];
            if (next.low <= previous.high) {
                const bool next_later = next.span.start > previous.span.start;
                const auto& later = next_later ? next : previous;
                const auto& earlier = next_later ? previous : next;
                const auto value = wide_decimal(next.low);
                if (!overlap) {
                    primary = later.arm;
                    overlap = Diagnostic{
                        "E0311", "match pattern overlaps an earlier pattern (value " + value + ")",
                        later.span, s.locate(later.span)};
                }
                if (later.arm == primary) {
                    relate(earlier, "earlier pattern (value " + value + ")");
                } else {
                    relate(later, "also overlaps (value " + value + ")");
                }
            }
            if (next.high > previous.high) {
                reach = i;
            }
        }
        if (overlap) {
            s.fail(std::move(*overlap));
        }
        if (!wildcard) {
            // Domain gaps: char excludes the surrogates 0xD800..=0xDFFF.
            const bool character = type.character();
            const Wide first = character ? Wide{0} : minimum(type);
            const Wide last = character ? Wide{0x10FFFF} : maximum(type);
            Wide cursor = first;
            auto skip_hole = [&] {
                if (character && cursor >= 0xD800 && cursor <= 0xDFFF) {
                    cursor = 0xE000;
                }
            };
            skip_hole();
            for (const auto& interval : intervals) {
                if (cursor > last || interval.low > cursor) {
                    break;
                }
                if (interval.high >= cursor) {
                    cursor = interval.high + 1;
                    skip_hole();
                }
            }
            if (cursor <= last) {
                s.fail("E0310",
                       "a " + display_type(type) +
                           " match must cover every value or include a `_` catch-all (first "
                           "uncovered value " +
                           wide_decimal(cursor) + ")",
                       e.span);
            }
        }
        e.type = common.value_or(Type{"void"});
        e.terminates = all_return;
    }
    // Resolves a type written inside a body: array lengths must not name local bindings.
    // The outermost scope holds the module's constants, which lengths may name.
    // Function-local bindings (scopes above the module globals) never name constant lengths.
    LocalNames local_names() const {
        return [this](const std::string& name) {
            for (size_t i = 1; i < scopes.size(); ++i) {
                if (scopes[i].contains(name)) {
                    return true;
                }
            }
            return false;
        };
    }
    Type resolve_local(const Type& type, Span span) {
        const LocalNames locals = local_names();
        return resolve_type(program, unit, type, span, &locals);
    }
    // D687 (H2.5, was D556 std-only): `StringView.from_utf8_unchecked(bytes)` is an ordinary
    // unsafe operation (raw-memory.md list item 9) wherever `StringView` names the std type:
    // imported (any alias) or, inside the shipped std, by its bare name.
    bool retype_primitive(const Expr& e) const {
        constexpr std::string_view member = ".from_utf8_unchecked";
        if (e.kind != Expr::Call || e.type_args || !e.text.ends_with(member) ||
            local_root(e.text)) {
            return false;
        }
        const auto root = e.text.substr(0, e.text.size() - member.size());
        if (const auto found = unit.builtin_types.find(root); found != unit.builtin_types.end()) {
            return found->second == Type::string_view_name;
        }
        return unit.shipped_std && root == "StringView";
    }
    // H2.2c (D573): `Slice.from_raw_parts(..)` / `SliceMut.from_raw_parts_mut(..)`; DF.3c
    // (D772): the split anchor `SliceMut.from_raw_parts_split(anchor, ..)`.
    bool raw_view_call(const Expr& e) const {
        return e.kind == Expr::Call && !e.type_args &&
               (e.text == "Slice.from_raw_parts" || e.text == "SliceMut.from_raw_parts_mut" ||
                e.text == "SliceMut.from_raw_parts_split") &&
               !local_root(e.text);
    }
    bool local_root(const std::string& name) const {
        auto root = name.substr(0, name.find('.'));
        for (auto scope = scopes.rbegin(); scope != scopes.rend(); ++scope) {
            if (scope->contains(root)) {
                return true;
            }
        }
        return false;
    }
    void expand_name(E& e) {
        if (e->kind != Expr::Name || e->text.find('.') == std::string::npos ||
            !local_root(e->text)) {
            return;
        }
        auto text = e->text;
        auto span = e->span;
        size_t dot = text.find('.');
        auto base = std::make_unique<Expr>();
        base->kind = Expr::Name;
        base->text = text.substr(0, dot);
        base->span = span;
        while (dot != std::string::npos) {
            size_t start = dot + 1;
            dot = text.find('.', start);
            auto member = std::make_unique<Expr>();
            member->kind = Expr::Member;
            member->text = text.substr(start, dot - start);
            member->span = span;
            member->args.push_back(std::move(base));
            base = std::move(member);
        }
        e = std::move(base);
    }
    // R4c c5 (D472): `Pair<u8, u64> { .. }` / `new Pair<..> { .. }` (args on a struct
    // literal) and `Opt<u8>.some { .. }` / `Opt<u8>.none` (args on a generic enum's variant
    // path) name instances; other args on a type (`Pair<u8>.make()`) wait for slice 2.
    // A struct literal's written type: its args (`Pair<u8, u64> { .. }`), or for a bare
    // generic name the expected instance of that template (`let p: Pair<u8, u64> = Pair {..}`).
    // c5 slice 7 (D485): a bare generic literal (`Pair { a: 1u8, b: 2 }`) with no expected
    // instance infers the template's params from its field values like a generic call infers
    // from its args: a value that tells its type (name, borrow, typed literal) without being
    // checked binds first, anything else is checked alone (`2` -> i32) and coerced after.
    // `checked` marks the args already checked. Templates with const params need args.
    // `Opt.some { .. }` naming a generic enum template bare (no `Opt<u8>.some`).
    bool bare_generic_variant(const Expr& e) {
        const auto dot = e.text.find_last_of('.');
        if (dot == std::string::npos || dot == 0 || (e.type_args && e.type_args_on_type)) {
            return false;
        }
        Module* owner = nullptr;
        return find_template(program, unit, e.text.substr(0, dot), &owner).second != nullptr;
    }
    std::optional<Type> infer_literal(E& e, const std::optional<Type>& expected,
                                      std::vector<bool>& checked) {
        if (e->type_args || e->text.empty() || e->args.empty()) {
            return {};
        }
        Module* owner = nullptr;
        // A variant payload `Opt.some { v: .. }` infers the enum's instance the same way.
        Enumeration* variant_of = nullptr;
        const std::vector<Field>* fields = nullptr;
        std::string template_name = e->text;
        if (const auto dot = e->text.find_last_of('.'); dot != std::string::npos && dot != 0) {
            if (auto* en = find_template(program, unit, e->text.substr(0, dot), &owner).second) {
                for (const auto& v : en->variants) {
                    if (v.name == e->text.substr(dot + 1)) {
                        variant_of = en;
                        fields = &v.fields;
                        template_name = e->text.substr(0, dot);
                    }
                }
            }
        }
        Structure* generic =
            variant_of ? nullptr : find_template(program, unit, e->text, &owner).first;
        if (!generic && !variant_of) {
            return {};
        }
        if (generic) {
            fields = &generic->fields;
        }
        if (expected) {
            const void* of = nullptr;
            if (auto found = program.structures->find(expected->name);
                found != program.structures->end()) {
                of = found->second->instance_of;
            } else if (auto en = program.enumerations->find(expected->name);
                       en != program.enumerations->end()) {
                of = en->second->instance_of;
            }
            if (of && (of == generic || of == variant_of)) {
                return {};
            }
        }
        const auto& generics = generic ? generic->generics : variant_of->generics;
        for (const auto& p : generics) {
            if (p.const_type) {
                return {};
            }
        }
        Function shape;
        shape.generics = generics;
        Bindings bound(shape.generics.size());
        checked.assign(e->args.size(), false);
        const auto pattern_of = [&](size_t i) -> const Type* {
            for (const auto& f : *fields) {
                if (f.name == e->field_names[i]) {
                    return &f.type;
                }
            }
            return nullptr;
        };
        for (size_t i = 0; i < e->args.size(); ++i) {
            const Type* pattern = pattern_of(i);
            if (!pattern || !mentions_unbound(shape, *pattern, bound)) {
                continue;
            }
            Bindings trial = bound;
            std::optional<Type> told;
            {
                const bool outer = infer_hint;
                infer_hint = true;
                told = hint(e->args[i]);
                infer_hint = outer;
            }
            if (told && unify(shape, *pattern, *told, trial)) {
                bound = std::move(trial);
            }
            if (!mentions_unbound(shape, *pattern, bound)) {
                continue;
            }
            expression(e->args[i]);
            checked[i] = true;
            if (!unify(shape, *pattern, e->args[i]->type, bound)) {
                s.fail("E0102",
                       "field '" + e->field_names[i] + "' of '" + e->text + "' is " +
                           display_type(e->args[i]->type) + ", which does not fit " +
                           display_type(*pattern),
                       e->args[i]->span);
            }
        }
        std::vector<Type> args;
        for (size_t i = 0; i < bound.size(); ++i) {
            if (!bound[i]) {
                std::string message = "cannot infer type parameter '" + shape.generics[i].name +
                                      "' of '" + template_name + "' from its fields; write ";
                message += template_name;
                message += "<..>";
                message += e->text.substr(template_name.size());
                message += " { .. }";
                s.fail("E0102", message, e->span);
            }
            if (!shape.generics[i].ref && stores_borrow(*bound[i])) {
                s.fail("E0204",
                       borrowed_argument_message(shape.generics[i], *bound[i], template_name),
                       e->span);
            }
            args.push_back(*bound[i]);
        }
        return make_instance(program, generic, variant_of, std::move(args), &unit, e->span);
    }
    Type literal_type(const Expr& e, const std::optional<Type>& expected) {
        Type written{e.text};
        if (e.type_args && !e.type_args_on_type) {
            written.args = e.type_args;
            return resolve_type(program, unit, written, e.span);
        }
        Module* owner = nullptr;
        if (auto* generic = find_template(program, unit, e.text, &owner).first;
            generic && expected) {
            if (auto found = program.structures->find(expected->name);
                found != program.structures->end() && found->second->instance_of == generic) {
                return *expected;
            }
        }
        return resolve_type(program, unit, written, e.span);
    }
    bool template_path(const Expr& e) {
        if (e.kind != Expr::Name && e.kind != Expr::Initializer) {
            return false;
        }
        Module* owner = nullptr;
        // D477: a generic alias names its target's instance in a literal / variant path
        // (`Twin<u8> { .. }`, `OptA<u8>.some { .. }`); what it expands to is checked there.
        if (!e.type_args_on_type) {
            return e.kind == Expr::Initializer &&
                   (find_template(program, unit, e.text, &owner).first ||
                    find_generic_alias(program, unit, e.text, &owner));
        }
        const auto dot = e.text.find_last_of('.');
        return dot != std::string::npos && dot != 0 &&
               (find_template(program, unit, e.text.substr(0, dot), &owner).second ||
                find_generic_alias(program, unit, e.text.substr(0, dot), &owner));
    }
    // c5 slice 6 (D483): `Twin<u8>.make()` through a generic alias calls the target template's
    // method on the expanded instance (`Pair<u8, u8>.make()`). An alias whose target template
    // lives in another module keeps E0901.
    void alias_owner_call(const E& e) {
        if (e->kind != Expr::Call || !e->type_args || !e->type_args_on_type) {
            return;
        }
        const auto dot = e->text.find_last_of('.');
        if (dot == std::string::npos || dot == 0) {
            return;
        }
        Module* owner = nullptr;
        if (!find_generic_alias(program, unit, e->text.substr(0, dot), &owner) || !owner) {
            return;
        }
        Type written{e->text.substr(0, dot)};
        written.args = e->type_args;
        const Type instance = resolve_local(written, e->span);
        const std::string* name = nullptr;
        const std::string* module_name = nullptr;
        const std::vector<Type>* args = nullptr;
        if (auto st = program.structures->find(instance.name);
            st != program.structures->end() && st->second->instance_of) {
            name = &st->second->instance_of->name;
            module_name = &st->second->instance_of->module_name;
            args = &st->second->instance_args;
        } else if (auto en = program.enumerations->find(instance.name);
                   en != program.enumerations->end() && en->second->instance_of) {
            name = &en->second->instance_of->name;
            module_name = &en->second->instance_of->module_name;
            args = &en->second->instance_args;
        }
        if (!name || *module_name != owner->name) {
            return;
        }
        const auto start = dot > 1 ? e->text.rfind('.', dot - 1) : std::string::npos;
        const auto prefix =
            start == std::string::npos ? std::string() : e->text.substr(0, start + 1);
        e->text = prefix + *name + e->text.substr(dot);
        auto rewritten = std::make_shared<TypeArguments>();
        for (const auto& a : *args) {
            rewritten->push_back(TypeArgument{a, nullptr, e->span});
        }
        e->type_args = std::move(rewritten);
    }
    // IS1 A6 slice 2 (D720): `Vec3.Mul<f32>.mul(v, x)` calls the qualified member declared as
    // `Vec3.Mul<f32>.mul` (the parser leaves `Vec3.Mul.mul` with the args on the type; a
    // non-generic qualifier `Sq.Score.score(s)` is already its key). The written spelling must
    // match the declaration's (D719); anything else keeps the generic-call path.
    // D726: `m::Vec3.Mul<f32>.mul`, `Vec3.Mul<F>.mul` (module path, import alias, type
    // alias): the qualified member of this module or an import whose owner and qualifier
    // read the same once canonical. Returns the callee text find_function reads (the key,
    // behind the import's alias when foreign), or "" (the generic-call path).
    // is1-a7b review: the caller's reading of the qualifier wins; the owner's module reads it
    // only when the caller names no interface by it (a local `interface Mul` shadows). Members
    // of one canonical owner + qualifier in two modules -> E0416.
    std::string resolved_qualified_call(const std::string& owner_text, const Type& qualifier,
                                        const std::string& method, Span span) {
        const auto owner = spelling_key(program, unit, Type{owner_text});
        if (!owner) {
            return {};
        }
        const auto wanted = spelling_key(program, unit, qualifier);
        const bool caller_interface = [&] {
            const std::string name = qualifier.name.str();
            const Module* home = &unit.module;
            std::string local = name;
            if (auto member = module_member(program, unit, name)) {
                home = member->first;
                local = member->second;
            }
            return std::ranges::any_of(home->interfaces,
                                       [&](const auto& i) { return i.name == local; });
        }();
        // The qualifier may name an interface only the owner's module sees
        // (`m::Vec3.Mul<m::Vec3>`): its name read there, its args here.
        std::optional<std::string> wanted_there;
        if (auto member =
                caller_interface ? std::nullopt : module_member(program, unit, owner_text)) {
            Unit* there = unit_of(program, *member->first);
            auto name =
                there ? spelling_key(program, *there, Type{qualifier.name.str()}) : std::nullopt;
            auto args = spelling_key(program, unit, qualifier);
            const auto open = args ? args->find('<') : std::string::npos;
            if (name && args) {
                wanted_there = *name + (open == std::string::npos ? "" : args->substr(open));
            }
        }
        const auto search = [&](Unit& u, const std::string& prefix) -> std::string {
            for (const auto& f : u.module.functions) {
                if (!f.conformance_qualifier || f.poisoned) {
                    continue;
                }
                const auto dot = f.name.rfind('.');
                if (dot == std::string::npos || f.name.substr(dot + 1) != method ||
                    spelling_key(program, u, Type{f.name.substr(0, dot)}) != owner) {
                    continue;
                }
                const auto q = spelling_key(program, u, *f.conformance_qualifier);
                if (q && (q == wanted || (wanted_there && q == wanted_there))) {
                    return prefix + qualified_member_name(f);
                }
            }
            return {};
        };
        std::vector<std::pair<std::string, std::string>> hits; // (callee text, module)
        if (auto found = search(unit, ""); !found.empty()) {
            hits.emplace_back(std::move(found), unit.module.name);
        }
        for (const auto& [alias, index] : unit.imports) {
            Unit& there = *program.units[index];
            if (auto found = search(there, alias + '.'); !found.empty()) {
                if (std::ranges::none_of(
                        hits, [&](const auto& h) { return h.second == there.module.name; })) {
                    hits.emplace_back(std::move(found), there.module.name);
                }
            }
        }
        if (hits.size() > 1) {
            std::string modules;
            for (const auto& h : hits) {
                modules += (modules.empty() ? "" : " and ") + ("module " + h.second);
            }
            s.fail("E0416",
                   "method '" + method + "' of " + owner_text +
                       " is ambiguous between conformances; members in " + modules,
                   span);
        }
        return hits.empty() ? std::string() : hits[0].first;
    }
    void qualified_member_call(const E& e) {
        if (e->kind != Expr::Call || !e->type_args || !e->type_args_on_type) {
            return;
        }
        const auto last = e->text.rfind('.');
        if (last == std::string::npos || last == 0) {
            return;
        }
        const auto mid = e->text.rfind('.', last - 1);
        if (mid == std::string::npos || mid == 0) {
            return;
        }
        Type qualifier{e->text.substr(mid + 1, last - mid - 1)};
        qualifier.args = e->type_args;
        auto key = e->text.substr(0, mid + 1) + qualifier_text(qualifier) + e->text.substr(last);
        if (!functions.contains(key)) {
            key = resolved_qualified_call(e->text.substr(0, mid), qualifier,
                                          e->text.substr(last + 1), e->span);
            if (key.empty()) {
                return;
            }
        }
        e->text = std::move(key);
        e->type_args = nullptr;
        e->type_args_on_type = false;
    }
    // H4.3: `m::S.rest` / `m::S.rest(..)` with `S` another module's static -> a member /
    // method chain on the place `m::S` (a qualified constant's members stay a value path).
    void static_path(Expr& e) {
        if ((e.kind != Expr::Name && e.kind != Expr::Call) || e.module_segments == 0) {
            return;
        }
        size_t boundary = e.text.find('.');
        for (size_t i = 1; i < e.module_segments && boundary != std::string::npos; ++i) {
            boundary = e.text.find('.', boundary + 1);
        }
        const auto member_end =
            boundary == std::string::npos ? boundary : e.text.find('.', boundary + 1);
        if (member_end == std::string::npos) {
            return;
        }
        const auto path = e.text.substr(0, member_end);
        const auto imported = module_member(program, unit, path);
        if (!imported || !imported->first) {
            return;
        }
        const auto& [target, member] = *imported;
        const bool is_static = std::ranges::any_of(
            target->globals, [&](const auto& g) { return g.is_static && g.name == member; });
        if (!is_static) {
            return;
        }
        auto chain = std::make_unique<Expr>();
        chain->kind = Expr::Name;
        chain->text = path;
        chain->module_segments = e.module_segments;
        chain->span = e.span;
        std::string rest = e.text.substr(member_end + 1);
        std::string method;
        if (e.kind == Expr::Call) {
            const auto last = rest.rfind('.');
            method = last == std::string::npos ? rest : rest.substr(last + 1);
            rest = last == std::string::npos ? std::string() : rest.substr(0, last);
        }
        size_t start = 0;
        while (!rest.empty() && start <= rest.size()) {
            const auto end = std::min(rest.find('.', start), rest.size());
            auto field = std::make_unique<Expr>();
            field->kind = Expr::Member;
            field->text = rest.substr(start, end - start);
            field->span = e.span;
            field->args.push_back(std::move(chain));
            chain = std::move(field);
            start = end + 1;
        }
        if (e.kind == Expr::Call) {
            e.args.insert(e.args.begin(), std::move(chain));
            e.kind = Expr::MethodCall;
            e.text = method;
            e.module_segments = 0;
        } else {
            e = std::move(*chain);
        }
    }
    void validate_qualification(const E& e) {
        static_path(*e);
        qualified_member_call(e);
        alias_owner_call(e);
        // R4c c1 (D114): `f<T>()` / `Type<T>.member` parse. A call's explicit args (local,
        // qualified `m::f<T>()`, method `S.m<T>()` / `v.m<T>()`; c3 slices 2-3, D468) are
        // checked where the call resolves its callee (generic_call); other uses wait.
        // A method of a call result (`p.f().cast<u8>()`) resolves its args like `v.m<T>()`.
        // D476: `Pair<u8>.make()` binds a generic struct's params on its method.
        const auto owner_args = [&] {
            const auto dot = e->text.find_last_of('.');
            Module* owner = nullptr;
            if (dot == std::string::npos) {
                return false;
            }
            // is1-a6b review: `Bx<i32>.Score.score(&b)` -> the args are the owner's (`Bx`),
            // the callee the qualified member's key `Bx.Score.score` (D719).
            auto owner_end = dot;
            if (auto [generic, generic_enum] =
                    find_template(program, unit, e->text.substr(0, dot), &owner);
                !generic && !generic_enum) {
                const auto mid = dot > 1 ? e->text.rfind('.', dot - 1) : std::string::npos;
                if (mid == std::string::npos || mid == 0) {
                    return false;
                }
                if (auto [g, ge] = find_template(program, unit, e->text.substr(0, mid), &owner);
                    !g && !ge) {
                    return false;
                }
                owner_end = mid;
            }
            const auto* f = find_function(e->text, e->span);
            return f && f->owner_generics &&
                   (owner_end == dot ||
                    (f->conformance_qualifier && qualified_member_name(*f) == e->text));
        };
        if (e->type_args && !template_path(*e) && e->kind != Expr::MethodCall &&
            (e->kind != Expr::Call || (e->type_args_on_type && !owner_args()) ||
             ((e->text.find('.') == std::string::npos || !local_root(e->text)) &&
              !memory_intrinsic_name(e->text) && !find_function(e->text, e->span)))) {
            s.fail("E0901", "explicit type arguments are parsed but not checked yet", e->span);
        }
        if (e->kind != Expr::Name && e->kind != Expr::Call && e->kind != Expr::Initializer) {
            return;
        }
        const auto dot = e->text.find('.');
        if (dot == std::string::npos ||
            (e->kind == Expr::Call && e->text == "char.from_u32" && !local_root(e->text)) ||
            int_static(*e) || simd_static(*e) || retype_primitive(*e) || raw_view_call(*e)) {
            return;
        }
        const auto root = e->text.substr(0, dot);
        const bool local = local_root(e->text);
        if (e->module_segments) {
            size_t boundary = dot;
            for (size_t i = 1; i < e->module_segments; ++i) {
                boundary = e->text.find('.', boundary + 1);
            }
            if (local) {
                s.fail("E0003", "use '.' for value members; '::' qualifies modules", e->span);
            }
            const auto prefix = e->text.substr(0, boundary);
            const auto member_end = e->text.find('.', boundary + 1);
            const bool explicit_symbol = unit.symbol_paths.contains(e->text.substr(0, member_end));
            if (!exact_module(program, unit, prefix) && !explicit_symbol) {
                if (exact_module(program, unit, root) || imported_type(unit, prefix) ||
                    imported_type(unit, root) ||
                    program.structures->contains(module.name + '.' + root) ||
                    program.enumerations->contains(module.name + '.' + root)) {
                    s.fail("E0003", "use '.' for type members; '::' qualifies imported modules",
                           e->span);
                }
                s.fail("E0110", "unknown or unimported module path '" + prefix + "'", e->span);
            }
        } else if (!local && !program.structures->contains(module.name + '.' + root) &&
                   !program.enumerations->contains(module.name + '.' + root) &&
                   !imported_type(unit, root) && !unit.builtin_types.contains(root) &&
                   module_import(e->text)) {
            s.fail("E0003", "module access uses '::', not '.'; migrate this qualified expression",
                   e->span);
        }
    }
    bool module_import(const std::string& name) {
        return module_member(program, unit, name).has_value();
    }
    void dereference_one(E& e) {
        if (e->type.interface_reference()) {
            s.fail("E0102",
                   "an interface reference " + display(e->type) +
                       " has no readable referent; call its methods",
                   e->span);
        }
        if (e->type.form == Type::Owner && !e->is_place) {
            auto temporary = std::make_unique<Expr>();
            temporary->kind = Expr::Temporary;
            temporary->span = e->span;
            temporary->type = e->type;
            temporary->symbol = fresh_id(temporary->span);
            temporary->is_place = temporary->mutable_place = true;
            temporary->args.push_back(std::move(e));
            e = std::move(temporary);
        }
        auto deref = std::make_unique<Expr>();
        deref->kind = Expr::Dereference;
        deref->span = e->span;
        deref->type = *e->type.element;
        deref->is_place = true;
        deref->mutable_place = e->type.form == Type::Owner
                                   ? e->mutable_place
                                   : e->type.form == Type::MutableReference && !through_shared(*e);
        deref->args.push_back(std::move(e));
        e = std::move(deref);
    }
    void dereference(E& e) {
        while (e->type.reference() || e->type.form == Type::Owner) {
            dereference_one(e);
        }
    }
    std::pair<const Field*, size_t> field(const Type& type, const std::string& name, Span span) {
        auto found = program.structures->find(type.name);
        if (found == program.structures->end()) {
            probe_member(type, name);
            s.fail("E0102", "type '" + type.name + "' has no fields", span);
        }
        const auto& structure = *found->second;
        if (structure.poisoned) {
            throw Poisoned{};
        }
        if (structure.c_opaque) {
            s.fail("E0607",
                   "c opaque type '" + structure.name +
                       "' has no fields; use its owner library's functions",
                   span);
        }
        if (structure.c_enum) {
            s.fail("E0102",
                   "c enum '" + structure.name + "' has no fields; use '" + structure.name +
                       ".from_raw(value)', its constants and '.raw()'",
                   span);
        }
        if (structure.distinct) {
            // H3.1c (D-C63): no fields, no initializer; the conversions are explicit.
            s.fail("E0102",
                   "distinct type '" + structure.name + "' has no fields; build it with '" +
                       structure.name + ".from_repr(value)' and read it with '.repr()'",
                   span);
        }
        if (structure.module_name != module.name && !structure.public_symbol) {
            s.fail("E0111", "containing type is private to module " + structure.module_name, span);
        }
        for (size_t i = 0; i < structure.fields.size(); ++i) {
            const auto& f = structure.fields[i];
            if (f.name == name) {
                if (!f.public_symbol && structure.module_name != module.name) {
                    s.fail("E0111",
                           "field '" + name + "' is private to module " + structure.module_name,
                           span);
                }
                return {&f, i};
            }
        }
        probe_member(type, name);
        s.fail("E0100", "unknown field '" + name + "' on " + type.name, span);
    }
    std::pair<Module*, std::string> qualified(const std::string& name, Span span) {
        auto dot = name.find('.');
        auto alias = name.substr(0, dot);
        for (auto i = scopes.rbegin(); i != scopes.rend(); ++i) {
            if (i->contains(alias)) {
                s.fail("E0102", "binding '" + alias + "' is not a module", span);
            }
        }
        auto imported = module_member(program, unit, name);
        if (!imported) {
            probe_name(name);
            s.fail("E0110", "unknown module alias '" + alias + "'", span);
        }
        return *imported;
    }
    // A failed signature makes every call silent (D201).
    static Function* usable(Function* function) {
        if (function->poisoned) {
            throw Poisoned{};
        }
        return function;
    }
    // R4-1 (D946): `T.name(..)` / `T.I.name(..)` with T a type parameter of the current fn
    // (owner params included): its bound param, else nullptr (a local `T` wins).
    const GenericParam* static_bound_param(const std::string& name) const {
        const auto dot = name.find('.');
        if (!current_function || dot == std::string::npos || local_root(name)) {
            return nullptr;
        }
        for (const auto& p : current_function->generics) {
            if (!p.const_type && name.compare(0, dot, p.name) == 0 && p.name.size() == dot) {
                return &p;
            }
        }
        return nullptr;
    }
    Function* find_function(const std::string& name, Span span) {
        // A type param shadows a same-named global type (like a local `T`): checked first.
        const auto* param = static_bound_param(name);
        if (!param && functions.contains(name)) {
            return usable(functions.at(name));
        }
        if (param) {
            // R4-1 (D946): a requirement called on the type parameter, static dispatch.
            const auto member = name.substr(param->name.size() + 1);
            const auto dot = member.find('.');
            return bound_method(param->type,
                                dot == std::string::npos ? member : member.substr(dot + 1), span,
                                dot == std::string::npos ? nullptr : &member);
        }
        if (name.find('.') == std::string::npos) {
            const auto* symbol = imported_symbol(unit, name);
            if (!symbol || symbol->kind != Unit::ImportedSymbol::Function) {
                return nullptr;
            }
        }
        auto [target, member] = qualified(name, span);
        // D726: a foreign qualified member by its key (`m::Vec3.Mul<f32>.mul`); the owner
        // type is the text before the qualifier.
        const Function* keyed = nullptr;
        if (std::ranges::count(member, '.') >= 2) { // `Owner.Qualifier.m`
            for (const auto& f : target->functions) {
                if (f.conformance_qualifier && qualified_member_name(f) == member) {
                    keyed = &f;
                }
            }
        }
        if (member.find('.') != std::string::npos) {
            // A generic struct's method (`m::Pair<u8>.make()`, D476): the bare template is no
            // type, so only its visibility checks (the method's own E0111 below).
            Module* owner = nullptr;
            const auto suffix = keyed ? member.substr(keyed->name.rfind('.')) : std::string();
            const auto prefix = keyed && name.ends_with(suffix)
                                    ? name.substr(0, name.size() - suffix.size())
                                    : name.substr(0, name.find_last_of('.'));
            if (auto [generic, generic_enum] = find_template(program, unit, prefix, &owner);
                generic || generic_enum) {
                if ((generic ? generic->module_name : generic_enum->module_name) != module.name &&
                    !(generic ? generic->public_symbol : generic_enum->public_symbol)) {
                    s.fail("E0111", (generic ? "struct '" : "enum '") + prefix + "' is private",
                           span);
                }
            } else {
                resolve_type(program, unit, Type{prefix}, span);
            }
        }
        for (auto& f : target->functions) {
            if (keyed ? &f == keyed : f.name == member) {
                if (target != &module && !f.public_symbol) {
                    s.fail("E0111", "function '" + name + "' is private to module " + target->name,
                           span);
                }
                return usable(&f);
            }
        }
        return nullptr;
    }
    // R4c c3 (D115): `value.m(..)` on a type parameter: only its bounds give methods. The
    // requirement's signature with Self = the parameter, synthesized once per (param, name).
    std::map<std::pair<const GenericParam*, std::string>, std::unique_ptr<Function>> bound_methods;
    std::vector<std::unique_ptr<Function>> dyn_methods; // R4d d1: `&I` call callees
    // Each synthesized bound method's interface requirement + its unit, for the editor index
    // (c-static-assert-ed4: `x.m()` on a `T: I` goes to I's `fn m`).
    std::map<const Function*, std::pair<const Unit*, const Function*>> bound_requirements;
    Type bound_signature_type(const Type& want, const Type& self, Unit& owner, Span span,
                              const Interface* bound = nullptr) {
        if (want.form == Type::Named && want.name == "Self") {
            return self;
        }
        if (want.form == Type::Named && want.name.starts_with("Self.")) {
            // D475: `Self.Name` on a parameter `T` is the projection `T.Name` (the interface
            // check already proved Name is one of its associated types).
            const auto name = want.name.str().substr(5);
            if (name == "Output" && output_is_self(bound)) {
                return self; // D740: an operator bound's Output is T
            }
            const bool borrows = bound && std::ranges::any_of(bound->types, [&](const auto& a) {
                                     return a.name == name && a.ref;
                                 });
            return projection_type(self, name, borrows);
        }
        if (want.form == Type::Named || !(want.element && mentions_self(want))) {
            return resolve_type(program, owner, want, span);
        }
        auto element = bound_signature_type(*want.element, self, owner, span, bound);
        if (want.form == Type::Result) {
            return Type::result(std::move(element),
                                bound_signature_type(*want.error, self, owner, span, bound));
        }
        if (want.form == Type::Array) {
            s.fail("E0901", "arrays of Self in interfaces are not implemented", span);
        }
        return Type::compose(want.form, std::move(element));
    }
    static bool mentions_self(const Type& t) {
        if (t.form == Type::Named) {
            return t.name == "Self" || t.name.starts_with("Self.");
        }
        return (t.element && mentions_self(*t.element)) || (t.error && mentions_self(*t.error));
    }
    // A call through a requirement (generic bound or `&I`) returns a borrow from the inputs the
    // requirement's `from a[, b]` names (else the borrowed receiver, else the first borrowed
    // input), found on the synthesized parameters. Requirements carry only the written names,
    // never resolved indices, so the call site must resolve them or its loans fall on `self`.
    // D770: the result's only borrows are `ref` projections of `param` (`P.X` or `P.X?`).
    static bool carried_projection(const Type& result, const std::string& param) {
        if (result.form == Type::Optional && result.element) {
            return carried_projection(*result.element, param);
        }
        const auto parts = projection_parts(result);
        return parts && parts->first == param && result.borrow_parameter();
    }
    static void requirement_borrow_sources(Function& f, const Function& requirement) {
        if (!f.result.contains_borrow()) {
            return;
        }
        const auto index_of = [&](const std::string& name) -> std::optional<size_t> {
            for (size_t i = 0; i < f.parameters.size(); ++i) {
                if (f.parameters[i].name == name) {
                    return i;
                }
            }
            return std::nullopt;
        };
        if (!requirement.borrow_from.empty()) {
            f.borrow_source = index_of(requirement.borrow_from);
            std::vector<size_t> more;
            for (const auto& name : requirement.borrow_from_more) {
                if (const auto i = index_of(name)) {
                    more.push_back(*i);
                }
            }
            if (!more.empty()) {
                f.borrow_sources_more =
                    std::make_shared<const std::vector<size_t>>(std::move(more));
            }
        }
        if (f.borrow_source) {
            return;
        }
        // No borrowed input (`fn mk(): &Item;`): leave the source unset so the call site reports
        // the result's missing source instead of tying it to a parameter that holds no loan.
        if (f.receiver && !f.parameters.empty() && f.parameters[0].type.contains_borrow()) {
            f.borrow_source = 0;
            return;
        }
        for (size_t i = 0; i < f.parameters.size(); ++i) {
            if (f.parameters[i].type.contains_borrow()) {
                f.borrow_source = i;
                return;
            }
        }
    }
    // `qualified` = "I.name" for a static `T.I.name(..)` call (R4-1): only bound I counts,
    // and two bounds giving an unqualified `T.name` / `x.name` are E0416.
    Function* bound_method(const Type& type, const std::string& name, Span span,
                           const std::string* qualified = nullptr) {
        const GenericParam* param = nullptr;
        if (current_function) {
            for (const auto& p : current_function->generics) {
                if (p.name == type.name) {
                    param = &p;
                }
            }
        }
        if (!param) {
            s.fail("E0102", "type parameter '" + type.name + "' has no methods here", span);
        }
        auto& slot = bound_methods[{param, qualified ? *qualified : name}];
        if (slot) {
            return slot.get();
        }
        const Function* requirement = nullptr;
        const Interface* bound = nullptr;
        Unit* owner = nullptr;
        const std::vector<Type>* written = nullptr; // D737: the bound's interface args
        const std::string interface_name =
            qualified ? qualified->substr(0, qualified->size() - name.size() - 1) : std::string();
        bool named = false;
        for (size_t j = 0; j < param->interfaces.size(); ++j) {
            const auto& [unit_of, interface] = param->interfaces[j];
            if (qualified && interface->name != interface_name) {
                continue;
            }
            named = true;
            for (const auto& r : interface->requirements) {
                if (r.name != name) {
                    continue;
                }
                if (requirement) {
                    // R4-1 slice 2: one rule for `T.name(..)` and `x.name(..)` (old value form:
                    // E0101 "rename one"); the qualified calls take the receiver as an argument.
                    std::string message = "bounds of '";
                    message.append(param->name).append("' declare '").append(name);
                    message.append("' more than once; call '").append(param->name).append(".");
                    message.append(bound->name).append(".").append(name).append("(..)' or '");
                    message.append(param->name).append(".").append(interface->name);
                    message.append(".").append(name).append("(..)'");
                    s.fail("E0416", message, span);
                }
                requirement = &r;
                bound = interface;
                owner = unit_of;
                written = j < param->interface_args.size() ? &param->interface_args[j] : nullptr;
            }
        }
        if (qualified && !named) {
            s.fail("E0102",
                   "type parameter '" + param->name + "' has no bound '" + interface_name + "'",
                   span);
        }
        if (!requirement) {
            s.fail("E0102",
                   "type parameter '" + param->name + "' has no method '" + name +
                       "': add a bound whose interface declares it",
                   span);
        }
        auto f = std::make_unique<Function>();
        f->name = param->name + '.' + (qualified ? *qualified : name);
        f->link_name = "crux_bound$" + module.name + '$' + param->name + '$' + name;
        f->bound_interface = bound;
        if (written && !written->empty()) {
            f->bound_arguments = std::make_shared<const std::vector<Type>>(*written);
        }
        f->span = requirement->span;
        f->receiver = !requirement->parameters.empty() && requirement->parameters[0].name == "self";
        f->unsafe_function = requirement->unsafe_function;
        f->public_symbol = true;
        {
            // Requirement types are the interface module's: no type parameter of ours there.
            const auto* scope = program.type_parameters;
            program.type_parameters = nullptr;
            struct Restore {
                Program& program;
                const std::vector<GenericParam>* scope;
                ~Restore() {
                    program.type_parameters = scope;
                }
            } restore{program, scope};
            // c7 slice 3: a bound's omitted interface args are its defaults (`Rhs = Self`);
            // c7 slice 5 (D737): a written one (`Mul<f32>`) is already resolved here.
            std::function<Type(const Type&)> defaults = [&](const Type& t) -> Type {
                if (t.form == Type::Named) {
                    for (size_t i = 0; i < bound->generics.size(); ++i) {
                        const auto& g = bound->generics[i];
                        if (t.name != g.name) {
                            continue;
                        }
                        if (written && i < written->size()) {
                            return (*written)[i];
                        }
                        if (g.default_type) {
                            return bound_signature_type(*g.default_type, param->type, *owner, span,
                                                        bound);
                        }
                    }
                    return bound_signature_type(t, param->type, *owner, span, bound);
                }
                if (!t.element) {
                    return bound_signature_type(t, param->type, *owner, span, bound);
                }
                auto element = defaults(*t.element);
                if (t.form == Type::Result) {
                    return Type::result(std::move(element), defaults(*t.error));
                }
                if (t.form == Type::Array) {
                    return Type::array(std::move(element), t.length, t.length_text);
                }
                return Type::compose(t.form, std::move(element));
            };
            for (const auto& p : requirement->parameters) {
                auto copy = p;
                copy.type = defaults(p.type);
                f->parameters.push_back(std::move(copy));
            }
            f->result = bound_signature_type(requirement->result, param->type, *owner, span, bound);
        }
        // c7 slice 4: a returned borrow (`index(self: &Self, ..): &Self.Output`) comes from
        // the requirement's `from` or its borrowed receiver, like a module fn's (E0204 rule).
        requirement_borrow_sources(*f, *requirement);
        // DF.3b slice 8 (D770): a `Self.X` (X `ref`) result of a `&Self` / `&mut Self` receiver
        // lies in the loans the receiver's referent holds: D761 makes every impl `from
        // self.field` (never the receiver borrow), so two live items need no receiver loan.
        if (f->borrow_source == 0 && f->receiver && !f->borrow_sources_more &&
            f->parameters[0].type.reference() &&
            f->parameters[0].type.element->form == Type::Parameter &&
            carried_projection(f->result, f->parameters[0].type.element->name.str())) {
            f->borrow_carried = true;
        }
        f->replaces_parameters.assign(f->parameters.size(), false);
        bound_requirements[f.get()] = {owner, requirement};
        slot = std::move(f);
        return slot.get();
    }
    // R4d d1 (spec 11 Object safety, D946): why requirement `r` is not callable through an
    // interface reference, or "" when it is. Callable = a `self: &Self` / `&mut Self`
    // receiver, no generics of its own, no other `Self` in the signature.
    static std::string dyn_refusal(const Function& r) {
        if (r.parameters.empty() || r.parameters[0].name != "self") {
            return "has no `self` receiver (call it on a type: `T.Iface." + r.name + "(..)`)";
        }
        const auto& receiver = r.parameters[0].type;
        if (!receiver.reference() || !receiver.element || receiver.element->form != Type::Named ||
            receiver.element->name != "Self") {
            return "takes `self` by value (an interface reference only borrows)";
        }
        if (!r.generics.empty()) {
            return "is generic";
        }
        for (size_t i = 1; i < r.parameters.size(); ++i) {
            if (mentions_self(r.parameters[i].type)) {
                return "mentions `Self` in a parameter";
            }
        }
        if (mentions_self(r.result)) {
            return "returns `Self`";
        }
        return {};
    }
    Unit& interface_unit(const Interface& interface) {
        for (auto& u : program.units) {
            if (u->module.name == interface.module_name) {
                return *u;
            }
        }
        throw std::logic_error("internal error: interface without a module");
    }
    // R4d d1: the synthetic callee of `r.m(..)` with `r: &I` / `&mut I` (a dynamic call through
    // the vtable slot of requirement `m`); its receiver parameter is the receiver's own type.
    Function* dyn_method(const Type& receiver, const std::string& name, Span span) {
        if (receiver.element->fn_interface()) {
            s.fail("E0102",
                   display(receiver) + " has no method '" + name + "'; call the closure as `f(..)`",
                   span);
        }
        const Interface* interface = interface_of(program, *receiver.element);
        if (!interface) {
            throw std::logic_error("internal error: interface reference without an interface");
        }
        const Function* requirement = nullptr;
        int slot = -1;
        for (size_t i = 0; i < interface->requirements.size(); ++i) {
            if (interface->requirements[i].name == name) {
                requirement = &interface->requirements[i];
                slot = static_cast<int>(i);
            }
        }
        const std::string shown = display(*receiver.element);
        if (!requirement) {
            s.fail("E0102", "interface '" + shown + "' has no method '" + name + "'", span);
        }
        if (const auto why = dyn_refusal(*requirement); !why.empty()) {
            s.fail("E0421",
                   "method '" + name + "' of interface '" + shown + "' " + why +
                       ", so it is not callable through `&" + shown + "` (spec 11 Object safety)",
                   span);
        }
        if (requirement->parameters[0].type.form == Type::MutableReference &&
            receiver.form != Type::MutableReference) {
            s.fail("E0102",
                   "method '" + name + "' takes `self: &mut Self`; call it through `&mut " + shown +
                       "`",
                   span);
        }
        for (const auto& made : dyn_methods) {
            if (made->dyn_interface == interface && made->dyn_slot == slot &&
                made->parameters[0].type == receiver) {
                return made.get(); // hints and the checked call share one callee
            }
        }
        auto f = std::make_unique<Function>();
        f->name = shown + '.' + name;
        f->dyn_interface = interface;
        f->dyn_slot = slot;
        f->span = requirement->span;
        f->receiver = true;
        f->unsafe_function = requirement->unsafe_function;
        f->public_symbol = true;
        {
            const auto* scope = program.type_parameters;
            program.type_parameters = nullptr;
            struct Restore {
                Program& program;
                const std::vector<GenericParam>* scope;
                ~Restore() {
                    program.type_parameters = scope;
                }
            } restore{program, scope};
            Unit& owner = interface_unit(*interface);
            for (size_t i = 0; i < requirement->parameters.size(); ++i) {
                auto copy = requirement->parameters[i];
                copy.type = i == 0 ? receiver : resolve_type(program, owner, copy.type, span);
                f->parameters.push_back(std::move(copy));
            }
            f->result = resolve_type(program, owner, requirement->result, span);
        }
        requirement_borrow_sources(*f, *requirement);
        f->replaces_parameters.assign(f->parameters.size(), false);
        // Hover / go-to-definition link the dynamic call to the requirement, like a bound call.
        bound_requirements[f.get()] = {&interface_unit(*interface), requirement};
        dyn_methods.push_back(std::move(f));
        return dyn_methods.back().get();
    }
    // A method call's callee: the vtable slot for an `&I` receiver, else find_method's.
    Function* any_method(const Type& receiver, const std::string& name, Span span) {
        return receiver.interface_reference() ? dyn_method(receiver, name, span)
                                              : find_method(receiver, name, span);
    }
    // R4d d3 slice 3 (D748): `&c` / `&mut c` of a capturing closure -> `&Fn(A): R` /
    // `&mut FnMut(A): R`: a d1 Cast whose one-slot vtable holds the closure's fn (it takes the
    // env pointer first, so the data pointer is its `$env`). Loans: the Cast passes its source's
    // through like any `&I` (borrowing.cpp), so the env stays borrowed while the ref lives.
    void fn_interface_coercion(E& e, const Type& target) {
        const Type& sig = *target.element;
        const Type concrete = *e->type.element;
        const std::string mismatch = "expected " + display(target) + ", found " + display(e->type);
        const auto found = program.structures->find(concrete.name.str());
        const auto same_signature = [&](const std::vector<Type>& params, const Type& returns) {
            bool same = params.size() == sig.params->size() && returns == *sig.element;
            for (size_t i = 0; same && i < params.size(); ++i) {
                same = params[i] == (*sig.params)[i];
            }
            if (!same) {
                s.fail("E0423", mismatch + ": the signature differs", e->span);
            }
        };
        const auto erased_cast = [&](std::string link) {
            auto cast = std::make_unique<Expr>();
            cast->kind = Expr::Cast;
            cast->type = target;
            cast->cast_type = target;
            cast->span = e->span;
            cast->link_name = std::move(link);
            // A `&mut` place (`f: &mut F` passed on) is not copyable: reborrow it as `&mut *f`
            // like any `&mut` argument, so the source stays usable after the call.
            if (e->type.form == Type::MutableReference &&
                (e->kind == Expr::Name || (e->kind == Expr::Member && e->is_place))) {
                auto dereference = std::make_unique<Expr>();
                dereference->kind = Expr::Dereference;
                dereference->span = e->span;
                dereference->type = *e->type.element;
                dereference->is_place = true;
                dereference->mutable_place = true;
                const Type reference = e->type;
                dereference->args.push_back(std::move(e));
                auto borrow = std::make_unique<Expr>();
                borrow->kind = Expr::Borrow;
                borrow->text = "&mut";
                borrow->span = dereference->span;
                borrow->type = reference;
                borrow->args.push_back(std::move(dereference));
                e = std::move(borrow);
            }
            cast->args.push_back(std::move(e));
            e = std::move(cast);
        };
        const auto exclusive = [&] {
            if (target.form == Type::MutableReference && e->type.form != Type::MutableReference) {
                s.fail("E0423", mismatch + ": a shared reference cannot give exclusive access",
                       e->span);
            }
        };
        // d3 slice 6 (D754): a bounded `&F` / `&mut F` -> `&Fn` / `&mut FnMut`. The vtable
        // depends on F, so the Cast stays open (empty link_name) and each instance fills it
        // (Instantiator::fn_vtable).
        if (concrete.form == Type::Parameter && fn_bounded(concrete)) {
            const auto& bound = *fn_bounded(concrete);
            if (target.form == Type::Owner || bound.fn_bound_once ||
                (bound.fn_bound_mutable && !sig.fn_interface_mutable())) {
                s.fail("E0423",
                       mismatch + ": a `" + concrete.name.str() + ": " +
                           (bound.fn_bound_once ? "FnOnce" : "FnMut") +
                           "` parameter may need exclusive or consuming access; take it as `" +
                           (bound.fn_bound_once ? "f: F` and call it" : "&mut FnMut(..)`"),
                       e->span);
            }
            exclusive();
            same_signature(*bound.fn_signature->params, *bound.fn_signature->element);
            erased_cast({});
            return;
        }
        // SA.9: a native `fn(A): R` pointer conforms to `Fn(A): R` (fn_conformance), so `&p` is
        // an `&Fn(A): R` like any `&I` of a conforming type. Its vtable (D754): the data
        // pointer is the pointer's slot; lowering emits a thunk (Backend::fn_pointer_thunk)
        // that loads it and calls through it.
        if (concrete.fn_pointer() && target.form != Type::Owner) {
            if (concrete.c_fn_pointer()) {
                s.fail("E0423",
                       mismatch +
                           ": an `extern C fn(..)` pointer does not conform to `Fn`; call it in "
                           "`unsafe`",
                       e->span);
            }
            exclusive();
            same_signature(*concrete.params, *concrete.element);
            erased_cast(std::string(fn_pointer_vtable));
            return;
        }
        if (concrete.form != Type::Named || found == program.structures->end() ||
            !found->second->closure) {
            s.fail("E0423",
                   mismatch + ": only a closure or a `fn(..)` pointer conforms to " +
                       display(target),
                   e->span);
        }
        exclusive();
        const Function& closure = *found->second->closure;
        // d4 slice 4 (D756): a body-FnOnce env meets `own FnOnce(..)` (lowering's once_thunk
        // loads the env from the box as slot 0); every other target needs repeat calls.
        if (found->second->closure_once && !sig.fn_interface_once()) {
            s.fail("E0423",
                   mismatch + ": the closure moves a capture out (FnOnce); call it directly",
                   e->span);
        }
        if (found->second->closure_mutable && !sig.fn_interface_mutable() &&
            !sig.fn_interface_once()) {
            s.fail("E0423",
                   mismatch + ": the closure mutates its captures (FnMut); take it as `" +
                       (target.form == Type::Owner ? "own" : "&mut") + " FnMut(..)`",
                   e->span);
        }
        bool same =
            closure.parameters.size() == sig.params->size() + 1 && closure.result == *sig.element;
        for (size_t i = 1; same && i < closure.parameters.size(); ++i) {
            same = closure.parameters[i].type == (*sig.params)[i - 1];
        }
        if (!same) {
            s.fail("E0423", mismatch + ": the closure's signature differs", e->span);
        }
        auto cast = std::make_unique<Expr>();
        cast->kind = Expr::Cast;
        cast->type = target;
        cast->cast_type = target;
        cast->span = e->span;
        if (!closure.generics.empty()) {
            // d3 slice 7 (D755): a generic closure's vtable names its instance: the Cast stays
            // open and each instance fills it (Instantiator::fn_vtable); d4 slice 4 (D756):
            // `own Fn(..)` too.
            cast->args.push_back(std::move(e));
            e = std::move(cast);
            return;
        }
        cast->link_name = "crux_vt$" + concrete.name.str() + '$' +
                          sig.name.str().substr(0, sig.name.str().find('('));
        cast->field_names = {closure.link_name};
        cast->args.push_back(std::move(e));
        e = std::move(cast);
    }
    // R4d d4 slice 3 (D753): `new fn [move x](..) { .. }` -> `own Env`, coerced to `own Fn(..)`
    // where one is expected. All-owned rule: an env holding a borrow cannot leave its frame, so
    // every capture must be a `[move x]` (or a copied value without loans).
    void boxed_closure(E& e) {
        expression(e->args[0]);
        const Type env = e->args[0]->type;
        const auto found = program.structures->find(env.name.str());
        if (env.form != Type::Named || found == program.structures->end() ||
            !found->second->closure) {
            s.fail("E0423",
                   "`new fn ..` boxes a capturing closure's env; a closure that captures "
                   "nothing is a `fn(..)` pointer and needs no box",
                   e->span);
        }
        std::string borrowed;
        for (const auto& field : found->second->fields) {
            if (field.type.contains_borrow()) {
                borrowed += (borrowed.empty() ? "'" : ", '") + field.name + "'";
            }
        }
        if (!borrowed.empty()) {
            s.fail("E0207",
                   "a boxed closure must own its captures (all-owned rule), but it borrows " +
                       borrowed + "; move them in with `fn [move x, ..]`",
                   e->span);
        }
        e->type = Type::compose(Type::Owner, env);
    }
    // `own Env` -> `own Fn(..)`: the d1 vtable Cast of fn_interface_coercion over an owner (the
    // data pointer is the box); the source moves into the fat owner.
    void owned_closure_coercion(E& e, const Type& target) {
        if (e->is_place && e->kind == Expr::Name) {
            auto name = std::make_unique<Expr>();
            name->kind = Expr::Name;
            name->text = e->text;
            name->span = e->span;
            auto moved = std::make_unique<Expr>();
            moved->kind = Expr::Move;
            moved->text = "move";
            moved->span = e->span;
            moved->args.push_back(std::move(name));
            e = std::move(moved);
            expression(e);
        }
        fn_interface_coercion(e, target);
    }
    // R4d d1: `&T` / `&mut T` -> `&I` / `&mut I` for a T implementing I: a Cast carrying the
    // (T, I) vtable (link_name) and its slots in requirement order (field_names; "" = a
    // requirement not callable through `&I`, D946). Layout: notes r4-foundations.md d1.
    void interface_coercion(E& e, const Type& target) {
        const Interface* interface = interface_of(program, *target.element);
        const Type concrete = *e->type.element;
        const std::string shown = display(*target.element);
        if (!interface) {
            throw std::logic_error("internal error: interface reference without an interface");
        }
        if (target.form == Type::MutableReference && e->type.form != Type::MutableReference) {
            s.fail("E0102",
                   "expected " + display(target) + ", found " + display(e->type) +
                       ": a shared reference cannot give exclusive access",
                   e->span);
        }
        if ((concrete.form != Type::Named && concrete.form != Type::Parameter) ||
            !satisfies(concrete, interface)) {
            s.fail("E0102",
                   "expected " + display(target) + ", found " + display(e->type) + ": " +
                       display(concrete) + " does not implement " + shown,
                   e->span);
        }
        auto cast = std::make_unique<Expr>();
        cast->kind = Expr::Cast;
        cast->type = target;
        cast->cast_type = target;
        cast->span = e->span;
        cast->dyn_interface = interface;
        // d1b: `&T` with T a type parameter (or an instance naming one) inside a generic body:
        // the instance clone picks the vtable of the substituted type (empty link_name here).
        // field_names marks each slot: "" = not callable through `&I`, "?" = to resolve.
        if (mentions_parameter(concrete)) {
            for (const auto& r : interface->requirements) {
                cast->field_names.emplace_back(dyn_refusal(r).empty() ? "?" : "");
            }
            cast->args.push_back(std::move(e));
            e = std::move(cast);
            return;
        }
        // d1b: a generic instance's slots are its template's methods instantiated with the
        // instance's args (dyn_slot_calls); the vtable symbol names the instance type.
        const std::vector<Type>* instance_args = nullptr;
        if (const auto structure = program.structures->find(concrete.name);
            structure != program.structures->end() && structure->second->instance_of) {
            instance_args = &structure->second->instance_args;
        } else if (const auto enumeration = program.enumerations->find(concrete.name);
                   enumeration != program.enumerations->end() && enumeration->second->instance_of) {
            instance_args = &enumeration->second->instance_args;
        }
        std::vector<std::shared_ptr<const InstanceCall>> slot_calls;
        const std::string key = conformance_key(program, concrete);
        std::vector<std::string> slots;
        for (const auto& r : interface->requirements) {
            if (!dyn_refusal(r).empty()) {
                slots.emplace_back();
                slot_calls.emplace_back();
                continue;
            }
            const Function* method = nullptr;
            if (auto met = program.conformance_methods.find({interface, key, "", r.name});
                met != program.conformance_methods.end()) {
                method = met->second.first;
            }
            if (!method) {
                method = find_method(concrete, r.name, e->span);
            }
            const size_t owner_params = instance_args ? instance_args->size() : 0;
            if (!method || method->link_name.empty() || method->generics.size() != owner_params ||
                (instance_args && !method->generics.empty() &&
                 method->owner_generics != owner_params)) {
                s.fail("E0901",
                       "method '" + r.name + "' of " + display(concrete) + " for `&" + shown +
                           "` is not implemented yet (a default body or a built-in operator)",
                       e->span);
            }
            if (method->generics.empty()) {
                slots.push_back(method->link_name);
                slot_calls.emplace_back();
                continue;
            }
            auto call = std::make_shared<InstanceCall>();
            call->generic = method;
            call->args = *instance_args;
            slots.push_back(instance_link_name(method->link_name, call->args));
            slot_calls.push_back(std::move(call));
        }
        cast->link_name = "crux_vt$" + (instance_args ? concrete.name.str() : key) + '$' +
                          interface->module_name + '.' + interface->name;
        cast->field_names = std::move(slots);
        if (std::ranges::any_of(slot_calls, [](const auto& c) { return c != nullptr; })) {
            cast->dyn_slot_calls =
                std::make_shared<const std::vector<std::shared_ptr<const InstanceCall>>>(
                    std::move(slot_calls));
        }
        cast->args.push_back(std::move(e));
        e = std::move(cast);
    }
    // R4c c3 slice 2 (D115, D459-D461): a call to a generic fn. Each type parameter binds from
    // the explicit `f<..>` arguments, else the expected result type, else the arguments (left to
    // right); each binding must satisfy its bounds. Returns the substituted result type.
    static bool mentions_parameter(const Type& t) {
        return t.form == Type::Parameter || (t.traits && t.traits->parametric) ||
               (t.element && mentions_parameter(*t.element)) ||
               (t.error && mentions_parameter(*t.error));
    }
    static std::optional<size_t> parameter_index(const Function& f, const Type& t) {
        // A projection `T.Name` belongs to T (bound once T is; never bound by itself).
        const auto parts = projection_parts(t);
        const std::string name = parts ? parts->first : t.name.str();
        for (size_t i = 0; i < f.generics.size(); ++i) {
            if (f.generics[i].name == name) {
                return i;
            }
        }
        return std::nullopt;
    }
    using Bindings = std::vector<std::optional<Type>>;
    bool mentions_unbound(const Function& f, const Type& t, const Bindings& bound) const {
        if (t.form == Type::Parameter) {
            auto index = parameter_index(f, t);
            return index && !bound[*index];
        }
        if (t.traits && t.traits->parametric) {
            auto [_, args] = instance_parts(t);
            return args && std::any_of(args->begin(), args->end(), [&](const Type& arg) {
                       return mentions_unbound(f, arg, bound);
                   });
        }
        return (t.element && mentions_unbound(f, *t.element, bound)) ||
               (t.error && mentions_unbound(f, *t.error, bound));
    }
    // R4c c5: an instance's template and arguments (null for any other type).
    std::pair<const void*, const std::vector<Type>*> instance_parts(const Type& t) const {
        if (t.form != Type::Named || !t.traits) {
            return {};
        }
        if (auto found = program.structures->find(t.name);
            found != program.structures->end() && found->second->instance_of) {
            return {found->second->instance_of, &found->second->instance_args};
        }
        if (auto e = program.enumerations->find(t.name);
            e != program.enumerations->end() && e->second->instance_of) {
            return {e->second->instance_of, &e->second->instance_args};
        }
        return {};
    }
    // Binds the unbound parameters `pattern` mentions from `actual`; false on a shape clash or
    // a conflicting earlier binding. `&T` also matches `&mut X` (the call reborrows).
    bool unify(const Function& f, const Type& pattern, const Type& actual, Bindings& bound) {
        if (pattern.form == Type::Parameter) {
            auto index = parameter_index(f, pattern);
            if (!index) {
                return pattern == actual;
            }
            if (projection_parts(pattern)) {
                // `T.Name` binds nothing; the substituted parameter type checks the argument.
                return true;
            }
            if (!bound[*index]) {
                bound[*index] = actual;
                return true;
            }
            return *bound[*index] == actual;
        }
        if (!mentions_parameter(pattern)) {
            return true; // checked against the argument by the ordinary rules
        }
        if (pattern.form == Type::Named) {
            // `Pair<T, u8>` against `Pair<i32, u8>`: same template, arguments unify.
            auto [want, want_args] = instance_parts(pattern);
            auto [have, have_args] = instance_parts(actual);
            if (!want || want != have || want_args->size() != have_args->size()) {
                return false;
            }
            for (size_t i = 0; i < want_args->size(); ++i) {
                if (!unify(f, (*want_args)[i], (*have_args)[i], bound)) {
                    return false;
                }
            }
            return true;
        }
        const bool reborrow =
            pattern.form == Type::SharedReference && actual.form == Type::MutableReference;
        if (pattern.form != actual.form && !reborrow) {
            return false;
        }
        // L1444: `&T[N]` / `&mut T[N]` coerce to a `Slice<T>` / `SliceMut<T>` view, so a fixed
        // array behind a reference binds the view's element.
        if (pattern.reference() && pattern.element && pattern.element->form == Type::Array &&
            pattern.element->length == Type::unsized && actual.element &&
            actual.element->form == Type::Array && pattern.element->element &&
            actual.element->element) {
            return unify(f, *pattern.element->element, *actual.element->element, bound);
        }
        if (pattern.form == Type::Array && pattern.length != actual.length) {
            return false;
        }
        if (pattern.element &&
            (!actual.element || !unify(f, *pattern.element, *actual.element, bound))) {
            return false;
        }
        return !pattern.error || (actual.error && unify(f, *pattern.error, *actual.error, bound));
    }
    // A `fn(A): R` bound signature with the call's inferred args substituted.
    Type substitute_signature(const Function& f, const Type& sig, const Bindings& bound) {
        std::vector<Type> params;
        for (const auto& p : *sig.params) {
            params.push_back(substitute(f, p, bound));
        }
        return Type::function_pointer(std::move(params), substitute(f, *sig.element, bound), false);
    }
    // R4d d3 slice 2 (D747): `argument` meets `F: Fn(sig)` / `FnMut(sig)` when it is a closure
    // type of that signature (an FnMut closure only for FnMut), a plain `fn(sig)` pointer, or an
    // enclosing generic fn's own Fn-bounded parameter of the same signature.
    bool meets_fn_bound(const GenericParam& p, const Type& sig, const Type& argument) {
        const auto same = [&](const std::vector<Type>& params, const Type& result) {
            if (params.size() != sig.params->size() || result != *sig.element) {
                return false;
            }
            for (size_t i = 0; i < params.size(); ++i) {
                if (params[i] != (*sig.params)[i]) {
                    return false;
                }
            }
            return true;
        };
        // d4 slice 2 (D752): Fn implies FnMut implies FnOnce: an FnOnce bound takes any closure.
        const auto kind_meets = [&](bool mutable_closure, bool once_closure) {
            return p.fn_bound_once || (!once_closure && (p.fn_bound_mutable || !mutable_closure));
        };
        // SA.9: a closure type or a native `fn(A): R` pointer conforms (fn_conformance).
        if (const auto conforms = fn_conformance(argument)) {
            return kind_meets(conforms->mutable_body, conforms->once_body) &&
                   same(*conforms->signature.params, *conforms->signature.element);
        }
        // d3 slice 5 (D750): a `&Fn(sig)` meets Fn and FnMut, a `&mut FnMut(sig)` FnMut only;
        // instances call through the vtable (Instantiator::closure_call).
        if (argument.interface_reference() && argument.element->fn_interface()) {
            const auto& fn = *argument.element;
            const bool mutable_closure =
                fn.fn_interface_mutable() || argument.form == Type::MutableReference;
            return kind_meets(mutable_closure, false) && same(*fn.params, *fn.element);
        }
        if (argument.form == Type::Parameter) {
            const auto* own = fn_bounded(argument);
            return own && kind_meets(own->fn_bound_mutable, own->fn_bound_once) &&
                   same(*own->fn_signature->params, *own->fn_signature->element);
        }
        return false;
    }
    // SA.9 (spec 11): the call-interface conformance of a concrete type. A closure type conforms
    // to `Fn` / `FnMut` / `FnOnce` by its body (D752); a native `fn(A): R` pointer conforms to
    // `Fn(A): R` (so to FnMut and FnOnce too): no conversion rule, the pointer is one more
    // conforming type. An `extern C fn(..)` pointer does not conform.
    struct FnConformance {
        Type signature; // as a native `fn(A): R` pointer type
        bool mutable_body = false;
        bool once_body = false;
    };
    std::optional<FnConformance> fn_conformance(const Type& argument) const {
        if (argument.fn_pointer()) {
            if (argument.c_fn_pointer()) {
                return std::nullopt;
            }
            return FnConformance{argument};
        }
        const auto found = program.structures->find(argument.name.str());
        if (argument.form != Type::Named || found == program.structures->end() ||
            !found->second->closure) {
            return std::nullopt;
        }
        const Function& closure = *found->second->closure;
        std::vector<Type> params;
        for (size_t i = 1; i < closure.parameters.size(); ++i) {
            params.push_back(closure.parameters[i].type);
        }
        return FnConformance{Type::function_pointer(std::move(params), closure.result, false),
                             found->second->closure_mutable, found->second->closure_once};
    }
    // The native `fn(..)` signature a conforming closure type or fn pointer carries (D861).
    std::optional<Type> fn_argument_signature(const Type& argument) const {
        if (auto conforms = fn_conformance(argument)) {
            return std::move(conforms->signature);
        }
        return std::nullopt;
    }
    // The enclosing generic fn's Fn-bounded parameter `t` names, else nullptr.
    const GenericParam* fn_bounded(const Type& t) const {
        if (t.form != Type::Parameter || !current_function) {
            return nullptr;
        }
        for (const auto& p : current_function->generics) {
            if (p.name == t.name && p.fn_signature) {
                return &p;
            }
        }
        return nullptr;
    }
    Type substitute(const Function& f, const Type& t, const Bindings& bound) {
        if (t.form == Type::Parameter) {
            auto index = parameter_index(f, t);
            if (!index || !bound[*index]) {
                return t;
            }
            return projection_parts(t)
                       ? project_associated(program, f.generics[*index], *bound[*index], t)
                       : *bound[*index];
        }
        if (!mentions_parameter(t)) {
            return t;
        }
        if (t.form == Type::Named) {
            return substitute_instance_type(
                program, t, [&](const Type& arg) { return substitute(f, arg, bound); });
        }
        auto element = substitute(f, *t.element, bound);
        if (t.form == Type::Result) {
            return Type::result(std::move(element), substitute(f, *t.error, bound));
        }
        if (t.form == Type::Array) {
            return Type::array(std::move(element), t.length, t.length_text);
        }
        return Type::compose(t.form, std::move(element));
    }
    bool satisfies(const Type& type, const Interface* interface) {
        return satisfies_interface(program, type, interface);
    }
    Type generic_call(E& e, const Function& f, const std::optional<Type>& expected, bool instance) {
        const bool operands = std::exchange(generic_operator, false); // nested calls: plain
        Bindings bound(f.generics.size());
        if (e->type_args) {
            const auto& written = *e->type_args;
            // D476: args written on the type (`Pair<u8>.make()`) bind the template's params;
            // args on the method (`p.m<T>()` / `Pair.m<T>()`) bind the method's own.
            const size_t first = e->type_args_on_type ? 0 : f.owner_generics;
            const size_t want =
                e->type_args_on_type ? f.owner_generics : f.generics.size() - f.owner_generics;
            if (written.size() != want) {
                // D459: D115 names an E04xx code, not indexed yet; E0102 until it lands.
                s.fail("E0102",
                       "'" + e->text + "' takes " + std::to_string(want) + " type argument" +
                           (want == 1 ? "" : "s") + (e->type_args_on_type ? " on its type" : "") +
                           ", got " + std::to_string(written.size()),
                       e->span);
            }
            for (size_t i = 0; i < written.size(); ++i) {
                if (written[i].value) {
                    s.fail("E0901", "const generic arguments are not checked yet", written[i].span);
                }
                bound[first + i] = resolve_local(written[i].type, written[i].span);
            }
        }
        if (instance && f.owner_generics && !e->args.empty()) {
            // D476: the receiver's instance binds the template's params (`p.m()` on a
            // `Pair<u8, u64>`), seen through references / owners on both sides.
            Type pattern = f.parameters[0].type, told = e->args[0]->type;
            while (pattern.reference() || pattern.form == Type::Owner) {
                pattern = *pattern.element;
            }
            while (told.reference() || told.form == Type::Owner) {
                told = *told.element;
            }
            if (f.sealed_builtin && told.form == Type::Array) {
                told = Type::array(*told.element, Type::unsized); // R5c.1: arrays auto-view
            }
            if (!unify(f, pattern, told, bound)) {
                s.fail("E0102",
                       "receiver of '" + e->text + "' is " + display_type(e->args[0]->type) +
                           ", which does not fit " + display_type(f.parameters[0].type),
                       e->args[0]->span);
            }
        }
        if (expected && mentions_unbound(f, f.result, bound)) {
            // A clash is not an error here: the ordinary result check reports it.
            Bindings trial = bound;
            if (unify(f, f.result, *expected, trial)) {
                bound = std::move(trial);
            }
        }
        std::vector<bool> checked(e->args.size(), false);
        // A bare generic call argument (`make()`) cannot tell its own parameters alone; it waits
        // for the other arguments, then takes the substituted parameter type as its expected one.
        const auto bare_generic_call = [&](const E& arg) {
            if (arg->kind != Expr::Call || arg->type_args ||
                arg->text.find_last_of('.') != std::string::npos) {
                return false;
            }
            const auto* g = find_function(arg->text, arg->span);
            return g && !g->generics.empty() && mentions_parameter(g->result);
        };
        const auto infer_from = [&](size_t i, bool deferrable) {
            const Type& pattern = f.parameters[i].type;
            // A method's receiver never mentions the method's own parameters (D468); it is
            // checked as a receiver below.
            if ((instance && i == 0) || !mentions_unbound(f, pattern, bound)) {
                return false;
            }
            // A name, borrow or typed literal tells its type without being checked; anything
            // else (an integer literal, an expression) is checked on its own first.
            Bindings trial = bound;
            struct HintScope {
                bool& flag;
                bool outer;
                explicit HintScope(bool& f) : flag(f), outer(f) {
                    flag = true;
                }
                ~HintScope() {
                    flag = outer;
                }
            };
            std::optional<Type> told;
            {
                HintScope scope(infer_hint);
                told = hint(e->args[i]);
            }
            if (told && unify(f, pattern, *told, trial)) {
                bound = std::move(trial);
            }
            if (!mentions_unbound(f, pattern, bound)) {
                return false;
            }
            if (deferrable && bare_generic_call(e->args[i])) {
                return true;
            }
            expression(e->args[i]);
            checked[i] = true;
            if (!unify(f, pattern, e->args[i]->type, bound)) {
                s.fail("E0102",
                       "argument " + std::to_string(i + 1) + " of '" + e->text + "' is " +
                           display_type(e->args[i]->type) + ", which does not fit " +
                           display_type(pattern),
                       e->args[i]->span);
            }
            return false;
        };
        std::vector<size_t> deferred;
        for (size_t i = 0; i < e->args.size(); ++i) {
            if (infer_from(i, true)) {
                deferred.push_back(i);
            }
        }
        for (size_t i : deferred) {
            infer_from(i, false);
        }
        // R8.1 (D861): `F: FnOnce(): R` bound to a closure or fn pointer tells the parameters
        // its signature mentions (`spawn(fn (): i32 { .. })` binds R = i32).
        for (size_t i = 0; i < f.generics.size(); ++i) {
            const auto& p = f.generics[i];
            if (p.fn_signature && bound[i] && mentions_unbound(f, *p.fn_signature, bound)) {
                if (const auto told = fn_argument_signature(*bound[i])) {
                    Bindings trial = bound;
                    if (unify(f, *p.fn_signature, *told, trial)) {
                        bound = std::move(trial);
                    }
                }
            }
        }
        for (size_t i = 0; i < f.generics.size(); ++i) {
            if (!bound[i]) {
                // D459: D115 names an E04xx code, not indexed yet.
                s.fail("E0102",
                       "cannot infer type parameter '" + f.generics[i].name + "' of '" + e->text +
                           "'; write it explicitly: " + e->text + "<..>(..)",
                       e->span);
            }
            const auto& p = f.generics[i];
            const Type& argument = *bound[i];
            const auto unmet = [&](const std::string& bound_name, const char* code,
                                   const std::string& hint = {}) {
                // E0414 = no declared conformance (D568); `Copy` is no impl, so E0102 (D593).
                std::string message = "type " + display_type(argument) + " does not implement " +
                                      bound_name + ", required by the bound of '" + p.name +
                                      "' in '" + e->text + "'";
                message += bound_failure_tail(program, bound_name, argument);
                message += hint;
                message += declared_bound_help(program, f);
                s.fail(code, message, e->span);
            };
            // R6a.7 slice 3 (spec 14): a c opaque type has no size or value, so `rd<T>(p: T*)`
            // inferred from a `Tally*` must not bind T to it (the body reads and binds a T).
            if (argument.form == Type::Named && !argument.args) {
                if (const auto opaque = program.structures->find(argument.name);
                    opaque != program.structures->end() && opaque->second->c_opaque) {
                    s.fail("E0607",
                           "c opaque type '" + opaque->second->name +
                               "' has no size or value; it cannot bind type parameter '" + p.name +
                               "' of '" + e->text + "' (use it behind a pointer)",
                           e->span);
                }
            }
            // SA.6: a type parameter argument is Copy when its own declaration says so (Copy or
            // Plain), the rule check_instance_bounds uses (`dup<T: Copy>` calling `c.get()`).
            const GenericParam* declared = argument.form == Type::Parameter
                                               ? scope_type_parameter(program, argument)
                                               : nullptr;
            if (p.copy_bound &&
                !(declared ? declared->copy_bound || declared->plain_bound : argument.copyable())) {
                unmet("Copy", "E0102");
            }
            if (p.fn_signature &&
                !meets_fn_bound(p, substitute_signature(f, *p.fn_signature, bound), argument)) {
                unmet(std::string(p.fn_bound_once      ? "FnOnce"
                                  : p.fn_bound_mutable ? "FnMut"
                                                       : "Fn") +
                          display_type(*p.fn_signature).substr(2),
                      "E0414");
            }
            if (p.plain_bound && !plain_type(program, argument)) {
                unmet("Plain", "E0832");
            }
            if (p.share_bound && !marker_type(program, argument, true)) {
                unmet("Share", "E0863");
            }
            if (p.transfer_bound && !marker_type(program, argument, false)) {
                unmet("Transfer", "E0863");
            }
            // R5.6b (D959): the arena runs no destructors, so the sealed `Arena.create` /
            // `try_create` take only a T without one (a non-Copy parameter may have one).
            if (f.fresh_loan && (argument.needs_cleanup() ||
                                 (!argument.copyable() && type_mentions_parameter(argument)))) {
                s.fail("E0102",
                       "type " + display_type(argument) + " may have a destructor, but '" +
                           e->text + "' runs none (D959): an arena holds only types without one",
                       e->span);
            }
            // D-C216 / D824: a Linear argument needs a `<linear P>` parameter; a plain one may
            // drop or leak it (`Shared.new(move v)` with a `<linear T>` v).
            if (std::unordered_set<std::string> seen; !p.linear && holds_linear(argument, seen)) {
                s.fail("E0102",
                       "type " + display_type(argument) + " is linear, but '" + p.name + "' in '" +
                           e->text + "' does not admit linear types (declare `<linear " + p.name +
                           ">`)",
                       e->span);
            }
            for (size_t j = 0; j < p.interfaces.size(); ++j) {
                const auto* interface = p.interfaces[j].second;
                const auto& written =
                    j < p.interface_args.size() ? p.interface_args[j] : std::vector<Type>{};
                if (!satisfies_bound(program, argument, interface, written)) {
                    unmet(bound_display(interface, written), "E0414",
                          missing_bound_hint(program, argument, interface));
                }
                check_output_is_self(program, p, j, argument, "'" + e->text + "'", s, e->span);
            }
            // DF.3a (D122): a borrowed argument needs a `<ref P>` parameter (a plain one may
            // store it anywhere). A closure bound implies `ref` (D122, d3). After the bound
            // checks (D762): an argument that meets no bound reports that first (E0414).
            if (!p.ref && !p.fn_signature && stores_borrow(argument)) {
                s.fail("E0204", borrowed_argument_message(p, argument, e->text), e->span);
            } else if (!p.ref && p.fn_signature && p.transfer_bound && stores_borrow(argument)) {
                // D861: a Transfer closure bound takes owned closures only.
                std::string message = "closure for '";
                message += p.name;
                message += "' in '";
                message += e->text;
                message += "' borrows its captures, but a Transfer closure may outlive this frame "
                           "(another thread runs it); move them in with `fn [move x, ..]`";
                s.fail("E0204", message, e->span);
            }
        }
        for (size_t i = 0; i < e->args.size(); ++i) {
            auto want = substitute(f, f.parameters[i].type, bound);
            if (checked[i]) {
                coerce(e->args[i], want);
            } else if (instance && i == 0) {
                receiver(e->args[i], want);
            } else if (operands && want.reference()) {
                // R5c.1 slice 3: `a == b` on a generic instance (`ArrayList<i32>`) passes `b`
                // as `&b`, as the non-generic operator path does.
                if (const auto given = hint(e->args[i]); given && given->reference()) {
                    expression(e->args[i]);
                } else {
                    expression(e->args[i], *want.element);
                }
                receiver(e->args[i], want);
            } else {
                expression(e->args[i], want);
            }
        }
        // R4c c4 (D116): record the instance; a concrete one links by its mangled name now, one
        // inside a generic body (args mention our own parameters) when its clone substitutes.
        auto call = std::make_shared<InstanceCall>();
        call->generic = &f;
        bool concrete = true;
        for (const auto& argument : bound) {
            call->args.push_back(argument.value_or(Type{}));
            concrete = concrete && !mentions_parameter(call->args.back());
        }
        if (concrete) {
            e->link_name = instance_link_name(f.link_name, call->args);
        }
        e->instance_call = std::move(call);
        Type made = substitute(f, f.result, bound);
        // R8.1: `R fails E` with R bound here names a result shape nothing spelled yet
        // (`Result<i32, i32>`); register it so a match on the call finds its enum. Also when it
        // names the caller's own parameters (`JoinHandle<T> fails io::Error` in a generic body:
        // E9000 "invalid map<K, T> key" at the match before r8-3).
        if (made.form == Type::Result && !program.enumerations->contains(made.name)) {
            made = result_shape(program, unit, made, e->span);
        }
        // H4.2: `Atomic<f32>.new(..)` makes its instance here, with no written `Atomic<f32>`
        // type for make_instance to check (the only way to a value, so E0860 stays complete).
        if (const Structure* atomic = atomic_structure(made)) {
            if (const auto why = atomic_lock_free(program, atomic->instance_args[0]);
                !why.empty()) {
                s.fail("E0860", why, e->span);
            }
        }
        return made;
    }
    // R4c c2 slice 4 (D570): every method of an enum or a primitive comes from an impl. Lookup
    // searches this module, the enum's module and this module's imports (coherence keeps each
    // impl in the interface's or the type's module), never other modules; two matches = E0101.
    Function* impl_method(const Type& type, const std::string& name, Span span) {
        std::vector<Module*> homes{&module};
        if (auto e = program.enumerations->find(type.name); e != program.enumerations->end()) {
            if (e->second->module_name != module.name && !e->second->public_symbol) {
                s.fail("E0111", "containing type is private to module " + e->second->module_name,
                       span);
            }
            for (const auto& u : program.units) {
                if (u->module.name == e->second->module_name) {
                    homes.push_back(&u->module);
                }
            }
        }
        for (const auto& [alias, index] : unit.imports) {
            homes.push_back(&program.units[index]->module);
        }
        Function* match = nullptr;
        const Module* match_home = nullptr;
        // IS1 A6 slice 3: a statement's qualified members answer `v.m()` like find_method's
        // (D719): only with no plain match, one key -> it, several -> E0416.
        std::vector<Function*> qualified;
        const Module* qualified_home = nullptr;
        for (auto* home : homes) {
            for (auto& g : home->functions) {
                if (!g.conformance_statement || !g.method_type || *g.method_type != type ||
                    g.name.substr(g.name.rfind('.') + 1) != name || &g == match) {
                    continue;
                }
                if (g.conformance_qualifier) {
                    if (std::ranges::find(qualified, &g) == qualified.end()) {
                        qualified.push_back(&g);
                        qualified_home = qualified_home ? qualified_home : home;
                    }
                    continue;
                }
                if (match) {
                    s.fail("E0101",
                           "method '" + name + "' of " + display_type(type) +
                               " is ambiguous: impls in modules " + match_home->name + " and " +
                               home->name,
                           span);
                }
                match = &g;
                match_home = home;
            }
        }
        if (!match && !qualified.empty() && qualified_home) {
            if (auto* f = qualified_candidate(qualified, *qualified_home, display_type(type), name,
                                              span)) {
                return usable(f);
            }
        }
        if (!match) {
            s.fail("E0102", "type '" + display_type(type) + "' has no method '" + name + "'", span);
        }
        if (match_home != &module && !match->public_symbol) {
            s.fail("E0111", "method '" + display_type(type) + '.' + name + "' is private", span);
        }
        return usable(match);
    }
    // c5 slice 4: an inherent `fn Opt.m` of an enum (an instance's = its template's), in the
    // enum's module; nullptr when there is none (impl methods are impl_method's).
    Function* enum_method(const Type& type, const std::string& name, Span span) {
        auto e = program.enumerations->find(type.name);
        if (e == program.enumerations->end()) {
            return nullptr;
        }
        const auto* named = e->second->instance_of ? e->second->instance_of : e->second;
        const auto qualified_name = named->name + '.' + name;
        for (const auto& target : program.units) {
            if (target->module.name != named->module_name) {
                continue;
            }
            std::vector<Function*> qualified;
            for (auto& f : target->module.functions) {
                // An instance also takes its template's impl methods (local only, D479).
                if ((f.conformance_statement && !e->second->instance_of) ||
                    f.name != qualified_name) {
                    continue;
                }
                if (e->second->module_name != module.name && !e->second->public_symbol) {
                    s.fail("E0111", "containing type is private to module " + named->module_name,
                           span);
                }
                // A qualified member (IS1 A6) answers `v.m()` like find_method's (D719).
                if (f.conformance_qualifier) {
                    qualified.push_back(&f);
                    continue;
                }
                if (&target->module != &module && !f.public_symbol) {
                    s.fail("E0111", "method '" + qualified_name + "' is private", span);
                }
                return usable(&f);
            }
            if (auto* f = qualified_candidate(qualified, target->module, named->name, name, span)) {
                return f;
            }
        }
        return nullptr;
    }
    // IS1 A6 (D719): the qualified members `fn T.I<A>.m` named `T.m` answer `v.m()` when one
    // distinct key is left (poisoned / duplicate-key members skipped); several -> E0416 naming
    // each qualified call. nullptr when there is none.
    Function* qualified_candidate(const std::vector<Function*>& qualified, const Module& owner,
                                  const std::string& type_name, const std::string& name,
                                  Span span) {
        std::vector<Function*> distinct;
        std::set<std::string> keys;
        bool poisoned = false;
        for (auto* f : qualified) {
            if (f->poisoned) {
                poisoned = true;
                continue;
            }
            if (keys.insert(qualified_member_name(*f)).second) {
                distinct.push_back(f);
            }
        }
        if (distinct.size() > 1) {
            std::string options;
            for (const auto* f : distinct) {
                options +=
                    (options.empty() ? "call " : " or ") + qualified_member_name(*f) + "(..)";
            }
            std::string message = "method '" + name + "' of " + type_name;
            message += " is ambiguous between conformances; ";
            message += options;
            s.fail("E0416", message, span);
        }
        if (distinct.empty()) {
            if (poisoned) {
                throw Poisoned{};
            }
            return nullptr;
        }
        if (&owner != &module && !distinct[0]->public_symbol) {
            s.fail("E0111", "method '" + type_name + '.' + name + "' is private", span);
        }
        return distinct[0];
    }
    // R5c.1 (D-R5c.10): a sealed std method of a built-in receiver (`type` with references
    // stripped): a view (`Slice` / `SliceMut` methods both answer, the receiver's mutability
    // is checked as an argument), an int / float or StringView. Any loaded std unit counts
    // (D-C292); lookup goes through the signature pass's name index (`program.sealed_methods`).
    Function* sealed_method(const Type& type, const std::string& name) {
        // A sized array receiver (`xs.is_empty()` on `u32[2]`) answers too: it auto-views.
        const bool view = type.form == Type::Array;
        if (!view && !(type.form == Type::Named && (type.numeric() || type.string_view()))) {
            return nullptr;
        }
        const auto found = program.sealed_methods.find(name);
        if (found == program.sealed_methods.end()) {
            return nullptr;
        }
        for (auto* f : found->second) {
            if (view ? f->method_type->form == Type::Array : *f->method_type == type) {
                return f;
            }
        }
        return nullptr;
    }
    // D779 / sv-std3: whether the shipped std `module` (one of sealed_method_modules) declares
    // `fn <owner>.<name>` (a bounded owner `fn Slice<T: ops::Eq>.name` too), read from its source
    // on this error path only (the module is not loaded): the editor's open text first (the
    // loader's SourceProvider overlay), else the disk file.
    bool std_module_defines(std::string_view std_module, std::string_view owner,
                            std::string_view name) const {
        std::string text;
        if (const auto open = program.std_overlays.find(std_module);
            open != program.std_overlays.end()) {
            text = open->second;
        } else {
            std::string relative(std_module);
            std::replace(relative.begin(), relative.end(), '.', '/');
            text = shipped_std_text(relative + ".cx");
        }
        std::string head = "fn ";
        head += owner;
        for (auto at = text.find(head); at != std::string::npos; at = text.find(head, at + 1)) {
            auto rest = std::string_view(text).substr(at + head.size());
            if (rest.starts_with('<')) {
                // Skip the owner's generics, nested bounds included (`<T: Foo<U>>`); the '>'
                // of a `->` inside a bound (`<F: Fn(T) -> U>`) closes nothing.
                size_t depth = 0;
                size_t at_close = 0;
                for (; at_close < rest.size(); ++at_close) {
                    if (rest[at_close] == '<') {
                        ++depth;
                    } else if (rest[at_close] == '>' && at_close > 0 && rest[at_close - 1] == '-') {
                        continue;
                    } else if (rest[at_close] == '>' && --depth == 0) {
                        break;
                    }
                }
                rest = at_close < rest.size() ? rest.substr(at_close + 1) : std::string_view{};
            }
            if (rest.starts_with('.') && rest.substr(1).starts_with(name) &&
                (rest.substr(1 + name.size()).starts_with('(') ||
                 rest.substr(1 + name.size()).starts_with('<'))) {
                return true;
            }
        }
        return false;
    }
    // D779: an unknown method on a sealed owner (the StringView lang item, a Slice / SliceMut
    // view). Its std methods are sealed (D778, R5c.1) and answer only once their module is
    // loaded (D-C292): a name the module declares gets the import hint, any other the plain
    // unknown method (a typo).
    [[noreturn]] void sealed_missing_method(const std::string& shown, std::string_view std_module,
                                            std::initializer_list<std::string_view> owners,
                                            const std::string& name, Span span) {
        std::string message = "type '";
        message += shown;
        message += "' has no method '";
        message += name;
        message += '\'';
        const bool loaded = std::ranges::any_of(
            program.units, [&](const auto& unit) { return unit->module.name == std_module; });
        if (!loaded && std::ranges::any_of(owners, [&](std::string_view owner) {
                return std_module_defines(std_module, owner, name);
            })) {
            std::string spelled(std_module);
            for (auto dot = spelled.find('.'); dot != std::string::npos; dot = spelled.find('.')) {
                spelled.replace(dot, 1, "::");
            }
            message += " here; its std methods live in ";
            message += spelled;
            message += ": add `import ";
            message += spelled;
            message += ";`";
        }
        s.fail("E0102", message, span);
    }
    Function* find_method(Type type, const std::string& name, Span span) {
        bool mutable_view = false; // the innermost reference was `&mut` (a SliceMut receiver)
        while (type.reference() || type.form == Type::Owner) {
            mutable_view = type.form == Type::MutableReference;
            type = *type.element;
        }
        if (type.form == Type::Parameter) {
            return bound_method(type, name, span);
        }
        if (auto* f = sealed_method(type, name)) {
            // Precedence (R5c.1): a sealed method answers before a conformance / enum method;
            // std keeps their names apart, so a scalar clash (`u32.eq` sealed + `ops::Eq`) is a
            // std bug reported here instead of a silent shadow.
            if (f->method_type->form == Type::Named) {
                for (const auto& [key, value] : program.conformance_methods) {
                    if (std::get<1>(key) == type.name && std::get<3>(key) == name) {
                        std::string message = "method '";
                        message += name;
                        message += "' of ";
                        message += type.name;
                        message += " is both a sealed std method and a conformance method";
                        s.fail("E0416", message, span);
                    }
                }
            }
            return usable(f);
        }
        auto structure = program.structures->find(type.name);
        if (structure == program.structures->end()) {
            if (auto* f = enum_method(type, name, span)) {
                return f;
            }
            if (impl_target(program, type)) {
                return impl_method(type, name, span);
            }
            if (type.form == Type::Array && type.element) {
                // sv-std3 (sv-std2b debt): a view / array receiver's std methods live in
                // std::slice (sealed, R5c.1): the same import hint as StringView's (D779).
                std::string shown = display_type(type);
                if (type.length == Type::unsized) {
                    shown = mutable_view ? "SliceMut<" : "Slice<";
                    shown += display_type(*type.element);
                    shown += '>';
                }
                sealed_missing_method(shown, "std.slice", {"Slice", "SliceMut"}, name, span);
            }
            s.fail("E0102", "type '" + type.name + "' has no methods", span);
        }
        if (structure->second->poisoned) {
            throw Poisoned{};
        }
        if (structure->second->module_name != module.name && !structure->second->public_symbol) {
            s.fail("E0111",
                   "containing type is private to module " + structure->second->module_name, span);
        }
        for (const auto& target : program.units) {
            if (target->module.name != structure->second->module_name) {
                continue;
            }
            // D476: an instance's methods are its template's (generic over the template params).
            const auto* named =
                structure->second->instance_of ? structure->second->instance_of : structure->second;
            auto qualified_name = named->name + '.' + name;
            // IS1 A6 (D701): qualified members `fn T.I<A>.m` answer `v.m()` only when one
            // is the sole candidate; two -> E0416 naming the qualified call.
            std::vector<Function*> qualified;
            for (auto& f : target->module.functions) {
                if (f.name != qualified_name) {
                    continue;
                }
                if (f.conformance_qualifier) {
                    qualified.push_back(&f);
                    continue;
                }
                if (&target->module != &module && !f.public_symbol) {
                    s.fail("E0111", "method '" + qualified_name + "' is private", span);
                }
                return usable(&f);
            }
            if (auto* f = qualified_candidate(qualified, target->module, named->name, name, span)) {
                return f;
            }
            for (const auto& f : structure->second->fields) {
                if (f.name == name) {
                    s.fail("E0102", "field '" + name + "' is not callable", span);
                }
            }
        }
        // An impl of an interface for this type in the interface's module (R4c c2 slice 2).
        const auto* methods = structure->second->interface_methods.get();
        if (type.string_view() && (!methods || !methods->contains(name))) {
            sealed_missing_method("StringView", "std.string", {"StringView"}, name, span);
        }
        if (type.c_string() && (!methods || !methods->contains(name))) {
            // SA.5: CStr / WStr methods all live in their (always loaded) leaf: no hint.
            std::string message = "type '";
            message += display_type(type);
            message += "' has no method '";
            message += name;
            message += '\'';
            s.fail("E0102", message, span);
        }
        if (!methods) {
            return nullptr;
        }
        auto found = methods->find(name);
        if (found == methods->end()) {
            // is1-a7 (debt :893): two qualified statement members (`Mul<f32>.mul`,
            // `Mul<u8>.mul`) drop the plain alias -> E0416 naming each qualified call.
            std::vector<Function*> qualified;
            for (auto it = methods->begin(); it != methods->end(); ++it) {
                if (it->second.first && it->second.first->conformance_qualifier &&
                    it->first.ends_with('.' + name)) {
                    qualified.push_back(it->second.first);
                    found = it;
                }
            }
            if (qualified.size() > 1) {
                // Fails E0416 for two distinct keys; else the one left. Entries may come from
                // different modules: the privacy + import checks below use the chosen entry's
                // own home (is1-a7 review), so the inner check is skipped (owner = module).
                auto* only =
                    qualified_candidate(qualified, module, structure->second->name, name, span);
                found = std::ranges::find_if(
                    *methods, [&](const auto& m) { return m.second.first == only && only; });
            }
            if (qualified.empty() || found == methods->end()) {
                return nullptr;
            }
        }
        {
            auto [f, home] = found->second;
            if (home != &module && !f->public_symbol) {
                s.fail("E0111", "method '" + structure->second->name + '.' + name + "' is private",
                       span);
            }
            // The caller imports the impl's module, so its deep interface hash (cache key)
            // covers the impl (D569).
            bool imported = home == &module;
            for (const auto& [alias, index] : unit.imports) {
                imported = imported || &program.units[index]->module == home;
            }
            if (!imported) {
                s.fail("E0102",
                       "method '" + structure->second->name + '.' + name +
                           "' comes from an impl in module " + home->name + "; import " +
                           home->name + " to call it",
                       span);
            }
            return usable(f);
        }
        return nullptr;
    }
    // H3.2a (layout-control.md "Packed", spec section 15 rule 2): a reference promises its
    // type's alignment, which a packed field place may not have.
    uint64_t natural_alignment(const Type& type) {
        std::set<std::string> open;
        const auto laid = layout_type(type, open);
        return laid ? layout_types.alignment(*laid) : 1;
    }
    // H3.3a (layout-control.md "Bitfields", L18): a constant written to a `@layout::bits(W)`
    // field must fit W bits (run-time values: P0004 in lowering).
    void bit_constant(uint64_t width, const Type& field, const Expr& value) {
        if (width == 0 || !value.constant || !field.integer() ||
            width >= static_cast<uint64_t>(field.bits())) {
            return;
        }
        const bool is_signed = field.signed_int();
        const Wide low = is_signed ? -(Wide{1} << (width - 1)) : Wide{0};
        const Wide high = is_signed ? (Wide{1} << (width - 1)) - 1 : (Wide{1} << width) - 1;
        if (*value.constant < low || *value.constant > high) {
            s.fail("E0842",
                   "constant " + wide_decimal(*value.constant) + " does not fit bitfield " +
                       field.name + " bits(" + std::to_string(width) + ") (range " +
                       wide_decimal(low) + " to " + wide_decimal(high) + ")",
                   value.span);
        }
    }
    // H3.3a (L19): a bitfield shares its storage unit's bytes, so it has no address.
    void refuse_bitfield_borrow(const Expr& place, const std::string& what) {
        if (place.bit_width != 0) {
            s.fail("E0833",
                   "cannot take " + what + " of bitfield '" + place.text +
                       "': it has no address of its own; copy the field out (`let v = s." +
                       place.text + ";`)",
                   place.span);
        }
    }
    void refuse_packed_borrow(const Expr& place, const std::string& what) {
        refuse_bitfield_borrow(place, what);
        if (place.packed_align == 0) {
            return;
        }
        const std::string name =
            place.kind == Expr::Member ? "field '" + place.text + "'" : "place";
        s.fail("E0833",
               "cannot borrow packed " + name + " for " + what + ": its type needs alignment " +
                   std::to_string(natural_alignment(place.type)) + ", the packed place has " +
                   std::to_string(place.packed_align) +
                   "; copy the field out (`let v = s.f;`) or use `&raw`",
               place.span);
    }
    void receiver(E& e, const Type& expected) {
        if (expected.form == Type::Owner) {
            coerce(e, expected);
            return;
        }
        if (e->type.form == Type::Owner) {
            dereference(e);
        }
        if (!expected.reference()) {
            dereference(e);
            coerce(e, expected);
            return;
        }
        if (e->type == expected) {
            return;
        }
        if (e->type.reference()) {
            if (expected.form == Type::MutableReference && e->type.form != Type::MutableReference) {
                s.fail("E0102", "a shared receiver cannot provide exclusive access", e->span);
            }
            dereference(e);
        }
        // R5c.1: a sized array receiver of a sealed view method auto-views (`xs.reverse()` is
        // `(&mut xs).reverse()`): borrow the array, then coerce the borrow to the view.
        const auto& want = *expected.element;
        const bool auto_view = want.form == Type::Array && want.length == Type::unsized &&
                               e->type.form == Type::Array && e->type.length != Type::unsized &&
                               *e->type.element == *want.element;
        if (e->type != want && !auto_view) {
            s.fail("E0102", "receiver type does not match its method", e->span);
        }
        if (!e->is_place) {
            auto temporary = std::make_unique<Expr>();
            temporary->kind = Expr::Temporary;
            temporary->span = e->span;
            temporary->type = e->type;
            temporary->symbol = fresh_id(temporary->span);
            temporary->is_place = temporary->mutable_place = true;
            temporary->args.push_back(std::move(e));
            e = std::move(temporary);
        }
        if (expected.form == Type::MutableReference && !e->mutable_place && !mutable_index(*e)) {
            s.fail("E0104", "exclusive receiver borrow requires a mutable place", e->span);
        }
        refuse_packed_borrow(*e, "the method receiver");
        auto borrow = std::make_unique<Expr>();
        borrow->kind = Expr::Borrow;
        borrow->type = auto_view ? Type::compose(expected.form, e->type) : expected;
        borrow->span = e->span;
        borrow->text = expected.form == Type::MutableReference ? "&mut" : "&";
        borrow->args.push_back(std::move(e));
        e = std::move(borrow);
        if (auto_view) {
            expression(e, expected);
        }
    }
    // SA.6 slice 3 (D-C296): an `@runtime::builtin` fn has no body and no symbol; the compiler
    // binds only a direct call (memory_intrinsic). A fn value or any other reference is refused.
    void refuse_builtin_reference(const Function& f, Span span) {
        if (f.builtin) {
            s.fail("E0102",
                   "'" + f.name +
                       "' is a compiler-provided operation (@runtime::builtin): call it "
                       "directly, it cannot be used as a function value",
                   span);
        }
    }
    // R4d d2 (spec 11 Function pointers): a non-local name that names a function (not a
    // constant) in a value position, else nullptr. Leaves every other name to lookup().
    Function* named_function_value(const std::string& name, Span span) {
        if (local_root(name)) {
            return nullptr;
        }
        if (name.find('.') == std::string::npos) {
            if (!functions.contains(name)) {
                const auto* symbol = imported_symbol(unit, name);
                if (!symbol || symbol->kind != Unit::ImportedSymbol::Function) {
                    return nullptr;
                }
            }
            return find_function(name, span);
        }
        if (functions.contains(name)) {
            return find_function(name, span); // `Type.method` of this module
        }
        auto [target, member] = qualified(name, span);
        if (find_constant(*target, member) || member.find('.') != std::string::npos) {
            return nullptr;
        }
        for (const auto& f : target->functions) {
            if (f.name == member) {
                return find_function(name, span);
            }
        }
        return nullptr;
    }
    // The `fn(..)` pointer type of `f` (E0901 for the forms a pointer cannot carry yet).
    Type function_pointer_of(const Function& f, Span span) {
        if (!f.generics.empty()) {
            s.fail("E0901",
                   "a generic function cannot become a function pointer yet; wrap one instance "
                   "in a non-generic fn",
                   span);
        }
        // R6a.7: an `extern C fn` is unsafe to call, but its address is a plain value (calls
        // through any `extern C fn(..)` pointer need `unsafe`, D-C239).
        if ((f.unsafe_function && f.c_abi != Function::CAbi::Extern) || f.dyn_interface ||
            f.bound_interface || !f.destructor_target.empty() || f.test) {
            s.fail("E0901", "function '" + f.name + "' cannot become a function pointer", span);
        }
        if (std::ranges::find(f.replaces_parameters, true) != f.replaces_parameters.end()) {
            s.fail("E0901",
                   "a function with replaced parameters cannot become a function pointer yet",
                   span);
        }
        if (f.result.contains_borrow() || f.borrow_source) {
            s.fail("E0901",
                   "a function pointer returning a borrow is not implemented (R4d d3 closures)",
                   span);
        }
        std::vector<Type> params;
        params.reserve(f.parameters.size());
        for (const auto& p : f.parameters) {
            params.push_back(p.type);
        }
        // R6a.7: a C-convention fn is an `extern C fn(A): R` (a native `fn(A): R` call would
        // use the Crux signature lowering: sret / aggregates differ).
        return Type::function_pointer(std::move(params), f.result, f.c_abi != Function::CAbi::None,
                                      f.c_variadic);
    }
    // R4d d2: `f(x)` through a local fn pointer, `(e)(x)` / `a[i](x)` (parser: text "", args[0]
    // = the callee). False for every other call.
    bool fn_pointer_call(E& e) {
        if (e->kind != Expr::Call) {
            return false;
        }
        if (!e->text.empty()) {
            if (e->text.find('.') != std::string::npos || !local_root(e->text)) {
                return false;
            }
            auto callee = std::make_unique<Expr>();
            callee->kind = Expr::Name;
            callee->text = e->text;
            callee->span = {e->span.start, e->span.start + e->text.size()};
            e->args.insert(e->args.begin(), std::move(callee));
            e->text.clear();
        }
        expression(e->args[0]);
        // L1442: `h(x)` on `h: &own Fn(..)` / `&mut own FnMut(..)` calls `(*h)(x)`.
        if (const Type& held = e->args[0]->type;
            held.reference() && held.element && held.element->owned_closure()) {
            auto dereference = std::make_unique<Expr>();
            dereference->kind = Expr::Dereference;
            dereference->span = e->args[0]->span;
            dereference->type = *held.element;
            dereference->is_place = true;
            dereference->mutable_place = held.form == Type::MutableReference;
            dereference->args.push_back(std::move(e->args[0]));
            e->args[0] = std::move(dereference);
        }
        const Type pointer = e->args[0]->type;
        // R4d d3 slice 2 (D747): `f(a)` on `f: F` with `F: Fn(A): R` passes `&f` (`&mut f`
        // for FnMut) as the callee; each instance turns it into a direct call of the closure
        // type's fn (or a call through a `fn(A): R` argument), see Instantiator::clone.
        if (const auto* bound = fn_bounded(pointer)) {
            if (e->args[0]->kind != Expr::Name && !e->args[0]->is_place) {
                s.fail("E0901",
                       "calling a closure parameter needs its name (`f(x)`); bind it first",
                       e->args[0]->span);
            }
            const auto& sig = *bound->fn_signature;
            if (e->args[0]->kind != Expr::Name) {
                // d4 slice 4 (D756): a captured `f` (`$env.f` / `*$env.f` inside a closure):
                // wrap the checked place as the Name path's Borrow / Move comes out.
                auto view = std::make_unique<Expr>();
                view->span = e->args[0]->span;
                if (bound->fn_bound_once) {
                    view->kind = Expr::Move;
                    view->text = "move";
                    view->type = pointer;
                    record_partial_move(*e->args[0]);
                } else {
                    view->kind = Expr::Borrow;
                    view->text = bound->fn_bound_mutable ? "&mut" : "&";
                    if (bound->fn_bound_mutable && !e->args[0]->mutable_place) {
                        s.fail("E0104", "an exclusive borrow requires a mutable place", view->span);
                    }
                    view->type = Type::compose(bound->fn_bound_mutable ? Type::MutableReference
                                                                       : Type::SharedReference,
                                               pointer);
                }
                view->args.push_back(std::move(e->args[0]));
                e->args[0] = std::move(view);
            }
            if (e->args.size() - 1 != sig.params->size()) {
                s.fail("E0102",
                       "wrong argument count for closure '" + e->args[0]->text + "': expected " +
                           std::to_string(sig.params->size()) + ", found " +
                           std::to_string(e->args.size() - 1),
                       e->span);
            }
            if (e->args[0]->kind == Expr::Name) {
                auto name = std::make_unique<Expr>();
                name->kind = Expr::Name;
                name->text = e->args[0]->text;
                name->span = e->args[0]->span;
                auto borrow = std::make_unique<Expr>();
                // d4 slice 2 (D752): an FnOnce-bounded `f` is passed by value (`move f`).
                borrow->kind = bound->fn_bound_once ? Expr::Move : Expr::Borrow;
                borrow->text = bound->fn_bound_once      ? "move"
                               : bound->fn_bound_mutable ? "&mut"
                                                         : "&";
                borrow->span = e->args[0]->span;
                borrow->args.push_back(std::move(name));
                e->args[0] = std::move(borrow);
                expression(e->args[0]);
            }
            for (size_t i = 0; i < sig.params->size(); ++i) {
                expression(e->args[i + 1], (*sig.params)[i]);
            }
            e->type = *sig.element;
            e->link_name = std::string(closure_bound_call);
            e->dyn_slot = Expr::fn_pointer_slot;
            return true;
        }
        // R4d d3: calling a closure value calls its fn with `&v` (Fn) / `&mut v` (FnMut).
        if (auto found = program.structures->find(pointer.name.str());
            !pointer.fn_pointer() && pointer.form == Type::Named &&
            found != program.structures->end() && found->second->closure) {
            auto borrow = std::make_unique<Expr>();
            // d4 (D751): an FnOnce closure is passed by value: the call consumes it.
            borrow->kind = found->second->closure_once ? Expr::Move : Expr::Borrow;
            borrow->text = found->second->closure_once      ? "move"
                           : found->second->closure_mutable ? "&mut"
                                                            : "&";
            borrow->span = e->args[0]->span;
            borrow->args.push_back(std::move(e->args[0]));
            e->args[0] = std::move(borrow);
            e->text = found->second->closure->name;
            // d3 slice 7 (D755): a generic closure fn takes the env instance's args explicitly
            // (a parameter used by no capture or param could not be inferred).
            if (found->second->instance_of && !found->second->closure->generics.empty()) {
                auto args = std::make_shared<TypeArguments>();
                for (const auto& a : found->second->instance_args) {
                    args->push_back(
                        {a.form == Type::Parameter ? Type{a.name.str()} : a, nullptr, e->span});
                }
                e->type_args = std::move(args);
                e->type_args_on_type = false;
            }
            return false;
        }
        // R4d d3 slice 3 (D748): `f(a)` on `f: &F` / `&mut F` (F Fn-bounded) passes `f` itself
        // as the env reference (FnMut needs `&mut F`); instances lower it like the by-value
        // bound call (Instantiator::closure_call).
        if (const auto* bound =
                pointer.reference() && pointer.element ? fn_bounded(*pointer.element) : nullptr) {
            if (bound->fn_bound_once) {
                s.fail("E0423",
                       "closure '" + display(*pointer.element) +
                           "' is FnOnce: a call consumes it, so call it by value (`f: " +
                           display(*pointer.element) + "`), not through a reference",
                       e->args[0]->span);
            }
            if (bound->fn_bound_mutable && pointer.form != Type::MutableReference) {
                s.fail("E0423",
                       "closure '" + display(*pointer.element) +
                           "' is FnMut: call it through `&mut " + display(*pointer.element) + "`",
                       e->args[0]->span);
            }
            if (pointer.form == Type::MutableReference && e->args[0]->kind != Expr::Name &&
                e->args[0]->is_place) {
                // d4 slice 4 (D756): a captured `f: &mut F` (`$env.f`) reborrows as
                // `&mut *$env.f`, so the env keeps it for the next call.
                auto dereference = std::make_unique<Expr>();
                dereference->kind = Expr::Dereference;
                dereference->span = e->args[0]->span;
                dereference->type = *pointer.element;
                dereference->is_place = true;
                dereference->mutable_place = true;
                dereference->args.push_back(std::move(e->args[0]));
                auto borrow = std::make_unique<Expr>();
                borrow->kind = Expr::Borrow;
                borrow->text = "&mut";
                borrow->span = dereference->span;
                borrow->type = pointer;
                borrow->args.push_back(std::move(dereference));
                e->args[0] = std::move(borrow);
            }
            const auto& sig = *bound->fn_signature;
            if (e->args.size() - 1 != sig.params->size()) {
                s.fail("E0102",
                       "wrong argument count for closure call: expected " +
                           std::to_string(sig.params->size()) + ", found " +
                           std::to_string(e->args.size() - 1),
                       e->span);
            }
            for (size_t i = 0; i < sig.params->size(); ++i) {
                expression(e->args[i + 1], (*sig.params)[i]);
            }
            e->type = *sig.element;
            e->link_name = std::string(closure_bound_call);
            e->dyn_slot = Expr::fn_pointer_slot;
            return true;
        }
        // R4d d4 slice 3 (D753): `f(a)` on `f: own Fn(..)` / `own FnMut(..)` calls through a
        // borrowed view of the fat owner (`&f` / `&mut f` cast to `&Fn` / `&mut FnMut`, same
        // {env, vtable}); `own FnOnce(..)` passes `move f` and the call frees the env after.
        if (pointer.owned_closure()) {
            const Type& sig = *pointer.element;
            if (!e->args[0]->is_place) {
                s.fail("E0901",
                       "calling an `own " + display(sig) +
                           "` needs a place (`f(x)`); bind it "
                           "first",
                       e->args[0]->span);
            }
            // The callee place is checked already: wrap it as the checker's own Borrow / Move
            // nodes would come out (a closure's `$env.f` capture included).
            auto view = std::make_unique<Expr>();
            view->span = e->args[0]->span;
            if (sig.fn_interface_once()) {
                view->kind = Expr::Move;
                view->text = "move";
                view->type = pointer;
                record_partial_move(*e->args[0]);
            } else {
                view->kind = Expr::Borrow;
                view->text = sig.fn_interface_mutable() ? "&mut" : "&";
                if (sig.fn_interface_mutable() && !e->args[0]->mutable_place) {
                    s.fail("E0104", "an exclusive borrow requires a mutable place", view->span);
                }
                view->type = Type::compose(sig.fn_interface_mutable() ? Type::MutableReference
                                                                      : Type::SharedReference,
                                           pointer);
            }
            view->args.push_back(std::move(e->args[0]));
            if (!sig.fn_interface_once()) {
                auto cast = std::make_unique<Expr>();
                cast->kind = Expr::Cast;
                cast->type = Type::compose(sig.fn_interface_mutable() ? Type::MutableReference
                                                                      : Type::SharedReference,
                                           sig);
                cast->cast_type = cast->type;
                cast->span = view->span;
                cast->args.push_back(std::move(view));
                view = std::move(cast);
            }
            e->args[0] = std::move(view);
            if (e->args.size() - 1 != sig.params->size()) {
                s.fail("E0102",
                       "wrong argument count for a call through " + display(pointer) +
                           ": expected " + std::to_string(sig.params->size()) + ", found " +
                           std::to_string(e->args.size() - 1),
                       e->span);
            }
            for (size_t i = 0; i < sig.params->size(); ++i) {
                expression(e->args[i + 1], (*sig.params)[i]);
            }
            e->type = *sig.element;
            e->link_name.clear();
            e->dyn_interface = nullptr;
            e->dyn_slot = 0;
            return true;
        }
        // R4d d3 slice 3 (D748): `f(a)` on `f: &Fn(A): R` / `&mut FnMut(A): R` calls vtable
        // slot 0 with the env pointer (Backend::dynamic_call, like a d1 `&I` method).
        if (pointer.interface_reference() && pointer.element->fn_interface()) {
            const Type& sig = *pointer.element;
            if (sig.fn_interface_mutable() && pointer.form != Type::MutableReference) {
                s.fail("E0423",
                       "a " + display(sig) +
                           " closure mutates its captures: call it through `&mut " + display(sig) +
                           "`",
                       e->args[0]->span);
            }
            if (e->args.size() - 1 != sig.params->size()) {
                s.fail("E0102",
                       "wrong argument count for a call through " + display(pointer) +
                           ": expected " + std::to_string(sig.params->size()) + ", found " +
                           std::to_string(e->args.size() - 1),
                       e->span);
            }
            for (size_t i = 0; i < sig.params->size(); ++i) {
                expression(e->args[i + 1], (*sig.params)[i]);
            }
            e->type = *sig.element;
            e->link_name.clear();
            e->dyn_interface = nullptr;
            e->dyn_slot = 0;
            return true;
        }
        if (!pointer.fn_pointer()) {
            s.fail("E0102",
                   e->args[0]->kind == Expr::Name
                       ? "binding '" + e->args[0]->text + "' is not callable"
                       : "a value of type " + display(pointer) +
                             " is not callable (only fn pointers are)",
                   e->args[0]->span);
        }
        if (e->type_args) {
            s.fail("E0102", "a call through a function pointer takes no type arguments", e->span);
        }
        if (pointer.c_fn_pointer() && unsafe_depth == 0) {
            s.fail("E0830",
                   "a call through C function pointer " + display(pointer) +
                       " requires an `unsafe { }` block (the caller upholds its contract)",
                   e->span);
        }
        const auto& params = *pointer.params;
        const bool variadic = pointer.c_variadic();
        if (variadic ? e->args.size() - 1 < params.size() : e->args.size() - 1 != params.size()) {
            s.fail("E0102",
                   "wrong argument count for a call through " + display(pointer) + ": expected " +
                       (variadic ? "at least " : "") + std::to_string(params.size()) + ", found " +
                       std::to_string(e->args.size() - 1),
                   e->span);
        }
        for (size_t i = 0; i < params.size(); ++i) {
            expression(e->args[i + 1], params[i]);
        }
        for (size_t i = params.size() + 1; i < e->args.size(); ++i) {
            variadic_argument(e->args[i]); // H9.1a (D-C78)
        }
        e->type = *pointer.element;
        e->link_name.clear();
        e->dyn_slot = Expr::fn_pointer_slot;
        return true;
    }
    // H9.1a (spec 14 C variadic imports, D-C66): an argument in a `...` slot must already have a
    // C default-promoted type; Crux never promotes implicitly (E0870 names the explicit fix).
    void variadic_argument(E& arg) {
        if (arg->kind == Expr::Null) {
            s.fail("E0870",
                   "untyped `null` cannot be a C variadic argument (its type is unknown); pass a "
                   "typed null such as `let none: void*? = null;`",
                   arg->span);
        }
        const bool literal = arg->kind == Expr::Integer && arg->literal == Expr::Literal::Number;
        if (literal) {
            // An integer literal types to `c_int` there; a larger one needs its C type.
            expression(arg, Type{"u64"});
            if (arg->constant && *arg->constant > maximum(Type{"i32"})) {
                s.fail("E0870",
                       "integer literal does not fit `c_int` in a C variadic slot; give it a C "
                       "type first: `let v: c_longlong = " +
                           arg->text + ";` (or the C type the format expects)",
                       arg->span);
            }
            arg->type = Type{"i32"};
            return;
        }
        expression(arg);
        const Type& t = arg->type;
        std::string fix;
        if (t.form == Type::Named && t.name == "f32") {
            fix = "`as f64` (C promotes float to double)";
        } else if (t.form == Type::Named && (t.name == "bool" || t.character())) {
            fix = "`as c_int`";
        } else if (t.form == Type::Named && t.integer() && t.bits() < 32) {
            fix = "`as c_int` (C promotes 8 / 16-bit integers to int)";
        } else if ((t.form == Type::Named &&
                    ((t.integer() && t.bits() <= 64) || t.name == "f64")) ||
                   t.pointer() || t.c_fn_pointer() || t.null_niche()) {
            // c_int / c_uint and every wider C integer, double, raw / nullable pointers,
            // `extern C fn` pointers: these cross `...` as written.
            return;
        } else if (const auto* d = distinct_structure(program, t)) {
            fix = d->c_enum ? "`.repr() as c_int` (a c enum crosses as its representation)"
                            : "`.repr()` (a distinct crosses as its representation)";
        } else if (t.string_view() || t.c_string() || t.slice() || t.reference()) {
            fix = "a raw pointer (`.c_str()` / `.ptr()` / `&raw x`; no automatic pointer)";
        } else {
            fix = "a C scalar or raw pointer (aggregates and Crux-only types do not cross `...`)";
        }
        s.fail("E0870",
               "argument of type '" + display(t) + "' cannot be passed to a C variadic; use " + fix,
               arg->span);
    }
    Binding lookup(const std::string& name, Span span) {
        refuse_capture(name, span);
        if (name.find('.') != std::string::npos) {
            auto dot = name.find('.');
            auto root = name.substr(0, dot);
            for (auto scope = scopes.rbegin(); scope != scopes.rend(); ++scope) {
                auto found = scope->find(root);
                if (found == scope->end()) {
                    continue;
                }
                auto b = found->second;
                while (dot != std::string::npos) {
                    auto begin = dot + 1;
                    dot = name.find('.', begin);
                    while (b.type.reference() || b.type.form == Type::Owner) {
                        b.type = *b.type.element;
                    }
                    auto f = field(b.type, name.substr(begin, dot - begin), span).first;
                    b.type = f->type;
                    b.constant.reset();
                    b.floating_constant.reset();
                }
                return b;
            }
            auto [target, member] = qualified(name, span);
            if (const Constant* found = find_constant(*target, member)) {
                const Constant& c = *found;
                if (target != &module && !c.public_symbol) {
                    s.fail("E0111", "constant '" + name + "' is private to module " + target->name,
                           span);
                }
                if (c.poisoned) {
                    throw Poisoned{};
                }
                return {c.type,     c.symbol, false, c.expr->constant, c.expr->floating_constant,
                        c.link_name};
            }
            for (const auto& g : target->globals) {
                if (!g.is_static || g.name != member) {
                    continue;
                }
                // H4.3: another module's static (`m::TICKS`).
                if (target != &module && !g.public_symbol) {
                    s.fail("E0111", "static '" + name + "' is private to module " + target->name,
                           span);
                }
                if (g.poisoned) {
                    throw Poisoned{};
                }
                return {g.type, -1, false, {}, {}, g.link_name};
            }
            probe_name(name);
            s.fail("E0100", "unknown constant '" + name + "'", span);
        }
        for (auto i = scopes.rbegin(); i != scopes.rend(); ++i) {
            if (i->contains(name)) {
                if (i->at(name).poisoned) {
                    throw Poisoned{};
                }
                return i->at(name);
            }
        }
        if (const auto* symbol = imported_symbol(unit, name);
            symbol && symbol->kind == Unit::ImportedSymbol::Constant) {
            const auto& constants = program.units[symbol->unit]->module.constants;
            for (const auto& constant : constants) {
                if (constant.name == symbol->name) {
                    if (constant.poisoned) {
                        throw Poisoned{};
                    }
                    return {constant.type,
                            constant.symbol,
                            false,
                            constant.expr->constant,
                            constant.expr->floating_constant,
                            constant.link_name};
                }
            }
        }
        probe_name(name);
        s.fail("E0100", "unknown binding '" + name + "'", span);
    }
    // R4d d2: a name (or the root of `a.b`) inside a closure literal that names an enclosing
    // param / local and is not bound in the closure's own scopes. Checked before any module
    // constant / fn / import lookup, so a same-named module item cannot silently stand in for
    // the capture.
    void refuse_capture(const std::string& name, Span span) {
        if (current_function && current_function->closure) {
            const auto root = name.substr(0, name.find('.'));
            if (std::ranges::find(current_function->closure_outer, root) ==
                current_function->closure_outer.end()) {
                return;
            }
            for (size_t i = scope_floor; i < scopes.size(); ++i) {
                if (scopes[i].contains(root)) {
                    return;
                }
            }
            s.fail("E0901",
                   "closure captures '" + root +
                       "' where captures are not supported yet (a capturing closure inside a "
                       "closure or a generic fn); pass it as a parameter",
                   span);
        }
    }
    // R4d d3 (D746): the outer names a closure body uses, scanned once before any rewrite.
    // `assigned` = an assignment / `&mut` place root; `receiver` = a method call receiver
    // (`x.m(..)`); `called` = `x(..)`. Names the body binds itself are recorded in `rebound`.
    // d3 slice 5 (D750): `nested` scans a closure literal inside the body (by its `$closure<N>`
    // name); its captures that are this closure's outer names become this closure's captures
    // too (same flags), so the inner env chains through this one's `$env`.
    static void scan_closure(Function& f, std::vector<std::string>& rebound,
                             const std::function<Function*(const std::string&)>& nested) {
        if (!f.closure || !f.body) {
            return;
        }
        // Captures that come only from a nested literal's merge: when this body rebinds the name,
        // the inner use may be this closure's own local, so the capture is dropped after the scan
        // (closure_value::source_of then finds the local, or refuses a real outer use).
        std::vector<std::string> merged_only;
        const auto capture = [&](const std::string& text,
                                 bool via_merge = false) -> Function::Capture* {
            const auto root = text.substr(0, text.find('.'));
            if (std::ranges::find(f.closure_outer, root) == f.closure_outer.end()) {
                return nullptr;
            }
            for (const auto& p : f.parameters) {
                if (p.name == root) {
                    return nullptr;
                }
            }
            for (auto& c : f.closure_captures) {
                if (c.name == root) {
                    if (!via_merge) {
                        std::erase(merged_only, root);
                    }
                    return &c;
                }
            }
            if (via_merge) {
                merged_only.push_back(root);
            }
            Function::Capture made;
            made.name = root;
            f.closure_captures.push_back(std::move(made));
            return &f.closure_captures.back();
        };
        // d4 (D751): every `[move x]` entry is a capture, used in the body or not (the env owns
        // and drops it).
        for (const auto& name : f.closure_moves) {
            if (auto* c = capture(name)) {
                c->moved = true;
            }
        }
        const auto place_root = [&](const Expr* place) {
            bool deref = false, nested = false;
            while (place &&
                   (place->kind == Expr::Member || place->kind == Expr::Index ||
                    place->kind == Expr::Dereference) &&
                   !place->args.empty()) {
                deref = deref || place->kind == Expr::Dereference;
                nested = true;
                place = place->args[0].get();
            }
            if (place && place->kind == Expr::Name) {
                if (auto* c = capture(place->text)) {
                    // d3 slice 4: `*x = v` / `x.f = v` write through x (a `&mut T` capture
                    // reborrows exclusively); only `x = v` / `x.f` assign the binding itself.
                    nested = nested || place->text.find('.') != std::string::npos;
                    c->written_through = c->written_through || nested;
                    c->assigned = c->assigned || !deref;
                }
            }
        };
        // A match arm's block body is a statement; `expr` reaches it through `walk_stmt`.
        std::function<void(const Stmt*)> walk_stmt;
        const auto expr = [&](const auto& self, const Expr* e) -> void {
            if (!e) {
                return;
            }
            if (e->kind == Expr::Name && e->text.starts_with("$closure")) {
                if (const auto* g = nested(e->text); g && g != &f) {
                    for (const auto& gc : g->closure_captures) {
                        if (auto* c = capture(gc.name, true)) {
                            c->assigned = c->assigned || gc.assigned;
                            c->receiver = c->receiver || gc.receiver;
                            c->called = c->called || gc.called;
                            c->written_through = c->written_through || gc.written_through;
                            // d4 slice 3 (D753): an inner `[move x]` moves x out of this env.
                            c->consumed = c->consumed || gc.moved;
                            c->methods.insert(c->methods.end(), gc.methods.begin(),
                                              gc.methods.end());
                            c->passed.insert(c->passed.end(), gc.passed.begin(), gc.passed.end());
                        }
                    }
                }
            } else if (e->kind == Expr::Name) {
                capture(e->text);
            } else if (e->kind == Expr::Call && !e->text.empty()) {
                if (auto* c = capture(e->text)) {
                    const auto dot = e->text.find('.');
                    if (dot == std::string::npos) {
                        c->called = true;
                    } else if (e->text.find('.', dot + 1) == std::string::npos) {
                        c->methods.push_back(e->text.substr(dot + 1));
                    } else {
                        c->receiver = true;
                    }
                }
                if (e->text.find('.') == std::string::npos) {
                    for (size_t i = 0; i < e->args.size(); ++i) {
                        const Expr* arg = e->args[i].get();
                        if (arg && arg->kind == Expr::Name) {
                            if (auto* c = capture(arg->text)) {
                                c->passed.emplace_back(e->text, i);
                            }
                        }
                    }
                }
            } else if (e->kind == Expr::Borrow && e->text == "&mut" && !e->args.empty()) {
                place_root(e->args[0].get());
            } else if (e->kind == Expr::Move && !e->args.empty() && e->args[0] &&
                       e->args[0]->kind == Expr::Name) {
                // d4 (D751): `move x` / `move x.f` on a capture consumes it (FnOnce when moved).
                if (auto* c = capture(e->args[0]->text)) {
                    c->consumed = true;
                }
            }
            for (const auto& a : e->args) {
                self(self, a.get());
            }
            for (const auto& arm : e->arms) {
                self(self, arm->guard.get());
                self(self, arm->expr.get());
                for (const auto& b : arm->bindings) {
                    rebound.push_back(b);
                }
                walk_stmt(arm->body.get());
            }
        };
        const auto stmt = [&](const auto& self, const Stmt* st) -> void {
            if (!st) {
                return;
            }
            if (st->kind == Stmt::Assign) {
                place_root(st->place.get());
            }
            if (st->kind == Stmt::Binding || st->kind == Stmt::For || st->kind == Stmt::IfLet) {
                rebound.push_back(st->name);
            }
            expr(expr, st->expr.get());
            expr(expr, st->condition.get());
            expr(expr, st->place.get());
            for (const auto& child : st->statements) {
                self(self, child.get());
            }
            self(self, st->body.get());
            self(self, st->otherwise.get());
            self(self, st->init.get());
            self(self, st->increment.get());
        };
        walk_stmt = [&](const Stmt* st) { stmt(stmt, st); };
        stmt(stmt, f.body.get());
        // A callee the closure itself binds (a fn-typed parameter, capture or local spelled like
        // a module fn) is not that module fn: `$param.f` / `$outer.f` resolve by the binding's
        // `fn(..)` type in `passes_mutably`, a body local is unknown (empty).
        for (auto& c : f.closure_captures) {
            for (auto& slot : c.passed) {
                auto& callee = slot.first;
                if (std::ranges::find(rebound, callee) != rebound.end()) {
                    callee.clear();
                } else if (std::ranges::any_of(f.parameters,
                                               [&](const auto& p) { return p.name == callee; })) {
                    callee.insert(0, "$param.");
                } else if (std::ranges::find(f.closure_outer, callee) != f.closure_outer.end()) {
                    callee.insert(0, "$outer.");
                }
            }
        }
        std::erase_if(f.closure_captures, [&](const Function::Capture& c) {
            return std::ranges::find(merged_only, c.name) != merged_only.end() &&
                   std::ranges::find(rebound, c.name) != rebound.end();
        });
    }
    // R4d d3: rewrites each captured `x` in a closure body to `*$env.x` (`x.f` / `x.m(..)` to
    // `$env.x.f` / `$env.x.m(..)`, which read through the field's reference; `x(..)` calls
    // `(*$env.x)(..)`).
    static void rewrite_closure(Function& f) {
        const auto captured = [&](const std::string& text) {
            const auto root = text.substr(0, text.find('.'));
            return std::ranges::any_of(f.closure_captures,
                                       [&](const auto& c) { return c.name == root; });
        };
        // d3 slice 3: a by-copy capture (a shared borrow) is the field itself: `x` -> `$env.x`.
        const auto copied = [&](const std::string& text) {
            const auto root = text.substr(0, text.find('.'));
            return std::ranges::any_of(f.closure_captures,
                                       [&](const auto& c) { return c.name == root && c.by_copy; });
        };
        const auto reborrowed = [&](const std::string& text) {
            const auto root = text.substr(0, text.find('.'));
            return std::ranges::any_of(f.closure_captures, [&](const auto& c) {
                return c.name == root && c.reborrow == 2;
            });
        };
        const auto env_read = [&](const std::string& name, Span span) -> E {
            auto field = std::make_unique<Expr>();
            field->kind = Expr::Name;
            field->text = "$env." + name;
            field->span = span;
            if (copied(name)) {
                return field;
            }
            auto deref = std::make_unique<Expr>();
            deref->kind = Expr::Dereference;
            deref->text = "*";
            deref->span = span;
            deref->args.push_back(std::move(field));
            return deref;
        };
        std::function<void(S&)> walk_stmt;
        const auto expr = [&](const auto& self, E& e) -> void {
            if (!e) {
                return;
            }
            if (e->kind == Expr::Call) {
                // H4.6: `g(x)` with an exclusive `&mut T` capture x -> `g(&mut *$env.x)` (a
                // reborrow; `$env.x` itself would copy the field's `&mut` out = a move).
                for (auto& a : e->args) {
                    if (a && a->kind == Expr::Name && a->text.find('.') == std::string::npos &&
                        reborrowed(a->text)) {
                        auto place = std::make_unique<Expr>();
                        place->kind = Expr::Dereference;
                        place->text = "*";
                        place->span = a->span;
                        place->args.push_back(env_read(a->text, a->span));
                        auto borrow = std::make_unique<Expr>();
                        borrow->kind = Expr::Borrow;
                        borrow->text = "&mut";
                        borrow->span = a->span;
                        borrow->args.push_back(std::move(place));
                        a = std::move(borrow);
                    }
                }
            }
            if (e->kind == Expr::Name && captured(e->text)) {
                if (e->text.find('.') != std::string::npos) {
                    e->text = "$env." + e->text;
                } else {
                    e = env_read(e->text, e->span);
                    return;
                }
            } else if (e->kind == Expr::Call && !e->text.empty() && captured(e->text)) {
                const auto dot = e->text.find('.');
                if (dot != std::string::npos && e->text.find('.', dot + 1) == std::string::npos &&
                    reborrowed(e->text)) {
                    // d3 slice 4: `x.m(..)` on an exclusive `&mut T` capture -> `(*$env.x).m(..)`
                    // (the field's `&mut` reborrows; copying it out would move it).
                    auto field = std::make_unique<Expr>();
                    field->kind = Expr::Name;
                    field->text = "$env." + e->text.substr(0, dot);
                    field->span = e->span;
                    auto deref = std::make_unique<Expr>();
                    deref->kind = Expr::Dereference;
                    deref->text = "*";
                    deref->span = e->span;
                    deref->args.push_back(std::move(field));
                    e->args.insert(e->args.begin(), std::move(deref));
                    e->text = e->text.substr(dot + 1);
                    e->kind = Expr::MethodCall;
                    for (size_t i = 1; i < e->args.size(); ++i) {
                        self(self, e->args[i]);
                    }
                    return;
                }
                if (dot != std::string::npos && e->text.find('.', dot + 1) == std::string::npos &&
                    !copied(e->text)) {
                    // `x.m(..)` -> `(*$env.x).m(..)`: the receiver is the captured place (a
                    // reborrow), not a copy of the field's reference.
                    e->args.insert(e->args.begin(), env_read(e->text.substr(0, dot), e->span));
                    e->text = e->text.substr(dot + 1);
                    e->kind = Expr::MethodCall;
                    for (size_t i = 1; i < e->args.size(); ++i) {
                        self(self, e->args[i]);
                    }
                    return;
                }
                if (dot != std::string::npos) {
                    e->text = "$env." + e->text;
                } else {
                    e->args.insert(e->args.begin(), env_read(e->text, e->span));
                    e->text.clear();
                    for (size_t i = 1; i < e->args.size(); ++i) {
                        self(self, e->args[i]);
                    }
                    return;
                }
            }
            for (auto& a : e->args) {
                self(self, a);
            }
            for (auto& arm : e->arms) {
                self(self, arm->guard);
                self(self, arm->expr);
                walk_stmt(arm->body);
            }
        };
        const auto stmt = [&](const auto& self, S& st) -> void {
            if (!st) {
                return;
            }
            expr(expr, st->expr);
            expr(expr, st->condition);
            expr(expr, st->place);
            for (auto& child : st->statements) {
                self(self, child);
            }
            self(self, st->body);
            self(self, st->otherwise);
            self(self, st->init);
            self(self, st->increment);
        };
        walk_stmt = [&](S& st) { stmt(stmt, st); };
        stmt(stmt, f.body);
    }
    // R4d d3: `$closure<N>` when it names a closure literal of this module that captures.
    Function* capturing_closure(const std::string& name, Span span) {
        if (!name.starts_with("$closure") || !functions.contains(name)) {
            return nullptr;
        }
        auto* f = find_function(name, span);
        if (!f || !f->closure) {
            return nullptr;
        }
        if (!f->closure_scanned) {
            std::vector<std::string> rebound;
            f->closure_scanned = true; // before the scan: a nested literal never loops back
            scan_closure(*f, rebound,
                         [&](const std::string& inner) { return capturing_closure(inner, span); });
            for (const auto& c : f->closure_captures) {
                if (std::ranges::find(rebound, c.name) != rebound.end()) {
                    s.fail("E0901",
                           "closure rebinds captured name '" + c.name +
                               "' in its body; rename the inner binding",
                           f->span);
                }
            }
        }
        return f->closure_captures.empty() ? nullptr : f;
    }
    // R4d d3 (D746): a capturing closure literal = an initializer of its anonymous ref struct
    // `mod.$closure<N>$env` whose fields borrow the captures (`&x`, or `&mut x` when the body
    // mutates x), so the b6 / b7 engine holds the loans to the value's last use. The closure fn
    // gets the hidden first param `$env: &Env` (Fn) / `&mut Env` (FnMut).
    void closure_value(E& e, Function& closure, const std::optional<Type>& expected) {
        // d3 slice 4 (D749): a closure nested in a closure captures the enclosing closure's own
        // params / locals like any local. d3 slice 5 (D750): a name from beyond it is the
        // enclosing closure's own capture (its scan took the inner captures), so the inner env
        // chains through `$env`: the source place is `$env.x` (a by-copy field) or `*$env.x`.
        struct Source {
            Type type;
            bool mut = false;
            bool chained = false, outer_copy = false;
        };
        const auto source_of = [&](const std::string& name) -> Source {
            if (current_function && current_function->closure) {
                bool local = false;
                for (size_t i = scope_floor; i < scopes.size() && !local; ++i) {
                    local = scopes[i].contains(name);
                }
                const auto& outer = *current_function;
                const auto oc = std::ranges::find_if(outer.closure_captures,
                                                     [&](const auto& c) { return c.name == name; });
                if (!local && oc != outer.closure_captures.end() && !outer.parameters.empty() &&
                    outer.parameters[0].name == "$env") {
                    // An FnOnce closure takes `$env` by value (no element); Fn / FnMut by
                    // reference.
                    const auto& env_type = outer.parameters[0].type;
                    const auto& env = *program.structures->at(
                        (env_type.element ? env_type.element->name : env_type.name).str());
                    const auto field = std::ranges::find_if(
                        env.fields, [&](const auto& f) { return f.name == name; });
                    if (field != env.fields.end()) {
                        if (oc->by_copy) {
                            return {field->type, false, true, true};
                        }
                        return {*field->type.element, field->type.form == Type::MutableReference,
                                true, false};
                    }
                }
                if (!local) {
                    s.fail("E0901",
                           "closure nested in a closure captures '" + name +
                               "' that the enclosing closure does not capture; copy or borrow "
                               "it into a local of the enclosing closure first",
                           e->span);
                }
            }
            const auto& b = lookup(name, e->span);
            return {b.type, b.mut, false, false};
        };
        const auto source_place = [&](const Source& src, const std::string& name) -> E {
            auto field = std::make_unique<Expr>();
            field->kind = Expr::Name;
            field->text = src.chained ? "$env." + name : name;
            field->span = e->span;
            if (!src.chained || src.outer_copy) {
                return field;
            }
            auto deref = std::make_unique<Expr>();
            deref->kind = Expr::Dereference;
            deref->text = "*";
            deref->span = e->span;
            deref->args.push_back(std::move(field));
            return deref;
        };
        std::vector<Source> sources;
        sources.reserve(closure.closure_captures.size());
        for (const auto& c : closure.closure_captures) {
            sources.push_back(source_of(c.name));
        }
        // d3 slice 7 (D755): in a generic fn the closure fn and its env are generic over the
        // enclosing fn's parameters: the env is a template whose parametric instance (`Env<T>`)
        // types the literal, and each generic instance substitutes both (Instantiator).
        const bool generic_env = current_function && !current_function->generics.empty();
        if (generic_env && closure.generics.empty()) {
            closure.generics = current_function->generics;
        }
        if (expected && expected->fn_pointer()) {
            s.fail("E0423",
                   "a capturing closure cannot become a function pointer " + display(*expected) +
                       " (it borrows '" + closure.closure_captures.front().name +
                       "'); call it directly, or capture nothing",
                   e->span);
        }
        auto made = std::make_unique<Structure>();
        auto& env = *made;
        env.name = closure.name + "$env";
        env.module_name = module.name;
        env.span = closure.span;
        env.ref_struct = true;
        env.closure = &closure;
        env.type = Type{module.name + "." + env.name};
        env.type.traits = std::make_shared<TypeTraits>();
        env.type.traits->borrows = true;
        bool any_borrow = false;
        // d4 slice 4 (D756): `x(..)` on a captured FnMut value (`own FnMut`, an FnMut closure,
        // an FnMut-bounded F) needs `&mut x`: the env holds it exclusively (FnMut env).
        const auto calls_mutably = [&](const Type& held) {
            const Type& t =
                held.form == Type::MutableReference && held.element && !held.interface_reference()
                    ? *held.element
                    : held;
            if (t.owned_closure()) {
                return t.element->fn_interface_mutable();
            }
            if (const auto* bound = fn_bounded(t)) {
                return bound->fn_bound_mutable;
            }
            const auto found = program.structures->find(t.name.str());
            return t.form == Type::Named && found != program.structures->end() &&
                   found->second->closure && found->second->closure_mutable;
        };
        for (size_t ci = 0; ci < closure.closure_captures.size(); ++ci) {
            auto& c = closure.closure_captures[ci];
            const auto& b = sources[ci];
            const bool mutating_call = c.called && calls_mutably(b.type);
            // An `own FnOnce` capture called in the body is moved out: an owned one makes the
            // closure FnOnce, a borrowed one is E0205 below.
            const auto* once_bound = fn_bounded(b.type);
            if (c.called && ((b.type.owned_closure() && b.type.element->fn_interface_once()) ||
                             (once_bound && once_bound->fn_bound_once))) {
                c.consumed = true;
            }
            if (c.moved) {
                // d4 (D751): `[move x]`: the env owns x (field type = x's type, initializer
                // `move x`), the body reads / writes `$env.x`; moving it out makes FnOnce.
                // d4 slice 3 (D753): moving an enclosing closure's owned capture made that
                // closure FnOnce (its scan saw this list), so its `$env` is by value and the
                // initializer `move $env.x` is a partial move of it.
                if (b.chained && !b.type.copyable() &&
                    current_function->parameters[0].type.element) {
                    s.fail("E0901",
                           "closure nested in a closure moves '" + c.name +
                               "', which the enclosing closure captures by reference; move it "
                               "into the enclosing closure first with `fn [move " +
                               c.name + "](..)`",
                           e->span);
                }
                bool mut = c.assigned || c.written_through || c.receiver || mutating_call;
                for (const auto& m : c.methods) {
                    mut = mut || mutating_method(b.type, m);
                }
                c.by_copy = true;
                if (c.consumed && !b.type.copyable()) {
                    env.closure_once = true;
                }
                env.closure_mutable = env.closure_mutable || mut;
                any_borrow = any_borrow || b.type.contains_borrow();
                Field field;
                field.name = c.name;
                field.type = b.type;
                field.span = e->span;
                env.fields.push_back(std::move(field));
                continue;
            }
            // DF.3b slice 5 (D766): a noncopyable `ref F` value (an `Fn..`-bounded parameter)
            // is captured by reference like an owned value (`&f` / `&mut f` env field); its
            // opaque loans sit one carried level below the env's (borrowing.cpp, D767).
            const bool opaque = b.type.borrow_parameter() && !b.type.copyable();
            if (c.consumed && !b.type.copyable() && (!b.type.contains_borrow() || opaque)) {
                s.fail("E0205",
                       "closure moves captured '" + c.name +
                           "' out of its borrow; capture it by value with `fn [move " + c.name +
                           "](..)`",
                       e->span);
            }
            any_borrow = true;
            if (b.type.form == Type::MutableReference && !b.type.interface_reference()) {
                // d3 slice 4 (D749): a `&mut T` capture (`self: &mut S`) reborrows into the env:
                // `&*x` when the body only reads through it, `&mut *x` (an FnMut env holding the
                // exclusive loan) when it assigns / takes `&mut` / calls a mutating method.
                const auto& pointee = *b.type.element;
                if (c.assigned && !c.written_through) {
                    s.fail("E0901",
                           "closure assigns captured reference '" + c.name +
                               "' itself; rebinding a captured borrow is not supported, "
                               "assign through it ('*" +
                               c.name + " = ..') or pass it as a parameter",
                           e->span);
                }
                bool mut = c.assigned || c.written_through || c.receiver || mutating_call;
                for (const auto& m : c.methods) {
                    mut = mut || mutating_method(pointee, m);
                }
                for (const auto& [callee, index] : c.passed) {
                    mut = mut || passes_mutably(closure, sources, callee, index);
                }
                c.by_copy = true;
                c.reborrow = mut ? 2 : 1;
                env.closure_mutable = env.closure_mutable || mut;
                Field field;
                field.name = c.name;
                field.type = mut ? b.type : Type::compose(Type::SharedReference, pointee);
                field.span = e->span;
                env.fields.push_back(std::move(field));
                continue;
            }
            if (b.type.contains_borrow() && !opaque) {
                // d3 slice 3 (D748): a shared borrow (`&T`, `self: &S`, `Slice<T>`,
                // StringView) is copied into the env as-is; its loans become the env's.
                // d3 slice 4 (D749): any copyable borrow-holding value (a shared-only ref
                // struct too) copies the same way.
                if (!b.type.copyable()) {
                    s.fail("E0901",
                           "closure captures '" + c.name + "' of borrowed type " + display(b.type) +
                               ": borrowing a noncopyable ref struct or `&mut` interface "
                               "reference into a closure is not supported; move it in with "
                               "`fn [move " +
                               c.name + "](..)` or pass it as a parameter",
                           e->span);
                } else if (c.assigned) {
                    s.fail("E0901",
                           "closure assigns captured borrow '" + c.name +
                               "'; rebinding a captured borrow is not supported, pass it as a "
                               "parameter",
                           e->span);
                }
                c.by_copy = true;
                Field field;
                field.name = c.name;
                field.type = b.type;
                field.span = e->span;
                env.fields.push_back(std::move(field));
                continue;
            }
            // `(*o).n = v` / `*o = v` on an `own T` write through the binding (the place walk
            // clears `assigned` at a Dereference), so they need the same `&mut` env slot.
            bool mut = c.assigned || c.written_through || (c.receiver && b.mut) ||
                       (mutating_call && b.mut);
            for (const auto& m : c.methods) {
                mut = mut || (b.mut && mutating_method(b.type, m));
            }
            env.closure_mutable = env.closure_mutable || mut;
            Field field;
            field.name = c.name;
            field.type =
                Type::compose(mut ? Type::MutableReference : Type::SharedReference, b.type);
            field.span = e->span;
            env.fields.push_back(std::move(field));
        }
        // d4 (D751): an env of only owned (moved) captures borrows nothing: an ordinary struct
        // (may outlive the frame, drops its captures once).
        env.ref_struct = any_borrow;
        env.type.traits->borrows = any_borrow;
        settle_traits(*env.type.traits, [&](const auto& visit) {
            for (const auto& f : env.fields) {
                visit(f.type);
            }
        });
        if (env.closure_once) {
            env.type.traits->copyable = false;
        }
        const bool mutable_env = env.closure_mutable;
        const bool once_env = env.closure_once;
        (*program.structures)[env.type.name.str()] = &env;
        program.closure_environments.push_back(std::move(made));
        Type env_type = env.type;
        if (generic_env) {
            env.generics = closure.generics;
            env.generic_unit = &unit;
            std::vector<Type> identity;
            identity.reserve(closure.generics.size());
            for (const auto& g : closure.generics) {
                identity.push_back(g.type);
            }
            env_type = make_instance(program, &env, nullptr, std::move(identity), &unit, e->span);
        } else {
            std::set<std::string> active;
            measure_layout(program, active, env_type, s, e->span);
        }
        const Type param_type =
            once_env ? env_type
                     : Type::compose(mutable_env ? Type::MutableReference : Type::SharedReference,
                                     env_type);
        if (closure.parameters.empty() || closure.parameters[0].name != "$env") {
            Parameter p;
            p.name = "$env";
            p.type = param_type;
            p.span = closure.span;
            p.mutable_binding = false;
            closure.parameters.insert(closure.parameters.begin(), std::move(p));
        } else {
            closure.parameters[0].type = param_type;
        }
        if (!closure.closure_rewritten) {
            closure.closure_rewritten = true;
            rewrite_closure(closure);
        }
        e->kind = Expr::Initializer;
        e->text.clear();
        e->field_names.clear();
        e->args.clear();
        for (size_t i = 0; i < closure.closure_captures.size(); ++i) {
            const auto& c = closure.closure_captures[i];
            auto name = source_place(sources[i], c.name);
            if (c.moved && !sources[i].type.copyable()) {
                auto moved = std::make_unique<Expr>();
                moved->kind = Expr::Move;
                moved->text = "move";
                moved->span = e->span;
                moved->args.push_back(std::move(name));
                e->field_names.push_back(c.name);
                e->args.push_back(std::move(moved));
                continue;
            }
            if (c.by_copy && c.reborrow != 0) {
                auto deref = std::make_unique<Expr>();
                deref->kind = Expr::Dereference;
                deref->text = "*";
                deref->span = e->span;
                deref->args.push_back(std::move(name));
                auto borrow = std::make_unique<Expr>();
                borrow->kind = Expr::Borrow;
                borrow->text = c.reborrow == 2 ? "&mut" : "&";
                borrow->span = e->span;
                borrow->args.push_back(std::move(deref));
                e->field_names.push_back(c.name);
                e->args.push_back(std::move(borrow));
                continue;
            }
            if (c.by_copy) {
                e->field_names.push_back(c.name);
                e->args.push_back(std::move(name));
                continue;
            }
            auto borrow = std::make_unique<Expr>();
            borrow->kind = Expr::Borrow;
            borrow->text = env_type_field_mutable(env_type, i) ? "&mut" : "&";
            borrow->span = e->span;
            borrow->args.push_back(std::move(name));
            e->field_names.push_back(c.name);
            e->args.push_back(std::move(borrow));
        }
        expression(e, env_type);
        // HX1.4: a borrowing closure literal is never an owning `own Fn..` value (an array
        // literal slot took its env as the fat owner's bits); `new fn [..]` makes one.
        if (expected && expected->owned_closure()) {
            s.fail("E0102",
                   "expected " + display(*expected) +
                       ", found a closure that borrows its captures; note: write `new fn [..] "
                       "(..) { .. }`",
                   e->span);
        }
    }
    // D746: does `x.m(..)` on a T take `self: &mut T`? A method found on a struct decides; an
    // unknown one (enum, impl, interface, missing) is conservatively mutating.
    // H4.6: does `callee(..)` take argument `index` as `&mut`? A free function of this module by
    // name; a closure parameter (`$param.f`) or capture (`$outer.f`, scan_closure) by its
    // `fn(..)` pointer type. Anything else (a body local, an Fn-bounded value) is unknown: no.
    template <typename Sources>
    bool passes_mutably(const Function& closure, const Sources& sources, const std::string& callee,
                        size_t index) const {
        const auto mutable_slot = [&](const Type& held) {
            return held.form == Type::FnPointer && held.params && index < held.params->size() &&
                   (*held.params)[index].form == Type::MutableReference;
        };
        if (callee.starts_with("$param.")) {
            const auto name = std::string_view(callee).substr(7);
            const auto at = std::ranges::find_if(closure.parameters,
                                                 [&](const auto& p) { return p.name == name; });
            return at != closure.parameters.end() && mutable_slot(at->type);
        }
        if (callee.starts_with("$outer.")) {
            const auto name = std::string_view(callee).substr(7);
            for (size_t i = 0; i < closure.closure_captures.size() && i < sources.size(); ++i) {
                if (closure.closure_captures[i].name == name) {
                    const Type& held = sources[i].type;
                    return mutable_slot(held.reference() && held.element ? *held.element : held);
                }
            }
            return false;
        }
        const auto found = functions.find(callee);
        if (callee.empty() || found == functions.end() || !found->second ||
            index >= found->second->parameters.size()) {
            return false;
        }
        return found->second->parameters[index].type.form == Type::MutableReference;
    }
    bool mutating_method(const Type& type, const std::string& name) {
        // The built-in array accessors (`len`, `slice`) read.
        if (type.form == Type::Array && array_method(type, name)) {
            return false;
        }
        if (type.form != Type::Named) {
            return true;
        }
        auto found = program.structures->find(type.name.str());
        if (found == program.structures->end()) {
            return true;
        }
        const auto* named = found->second->instance_of ? found->second->instance_of : found->second;
        for (const auto& target : program.units) {
            if (target->module.name != named->module_name) {
                continue;
            }
            for (const auto& f : target->module.functions) {
                if (f.name == named->name + '.' + name && !f.parameters.empty() &&
                    f.parameters[0].name == "self") {
                    return f.parameters[0].type.form == Type::MutableReference;
                }
            }
        }
        return true;
    }
    bool env_type_field_mutable(const Type& env, size_t i) {
        return program.structures->at(env.name.str())->fields.at(i).type.form ==
               Type::MutableReference;
    }
    int bind(const std::string& name, const Type& type, bool mut, Span span,
             WideConstant constant = {}, std::optional<double> floating_constant = {}) {
        if (type.name == "void") {
            s.fail("E0102", "void cannot be used as a value type", span);
        }
        if (scopes.back().contains(name)) {
            s.fail("E0101", "duplicate name in the same block: '" + name + "'", span);
        }
        int id = fresh_id(span);
        scopes.back()[name] = {type, id, mut, constant, floating_constant, {}};
        index_binding(name, type, mut, span, id);
        return id;
    }
    void coerce(E& e, const Type& target) {
        if (e->type == target) {
            return;
        }
        if (e->type.integer() && target.integer() && e->type.signed_int() == target.signed_int() &&
            e->type.bits() < target.bits()) {
            auto cast = std::make_unique<Expr>();
            cast->kind = Expr::Cast;
            cast->type = target;
            cast->cast_type = target;
            cast->span = e->span;
            cast->constant = e->constant;
            cast->args.push_back(std::move(e));
            e = std::move(cast);
            return;
        }
        // `T*` -> `const T*` widens implicitly (raw-memory.md Types, like `&mut` -> `&`); one
        // level only (`T**` stays distinct from `const T**`). Same `ptr` in the IR: a retype.
        if (e->type.form == Type::Pointer && target.form == Type::ConstPointer &&
            *e->type.element == *target.element) {
            e->type = target;
            return;
        }
        if (target.owned_closure() && e->type.form == Type::Owner && !e->type.owned_closure()) {
            owned_closure_coercion(e, target);
            return;
        }
        // R4d d1: `&T` -> `&I` (spec 11 Object safety); `&mut I` -> `&I` stays a mismatch (a
        // receiver call through it is fine).
        if (target.interface_reference() && e->type.reference() && !e->type.interface_reference() &&
            !e->type.slice()) {
            if (target.element->fn_interface()) {
                fn_interface_coercion(e, target);
                return;
            }
            interface_coercion(e, target);
            return;
        }
        // SliceMut<T> -> Slice<T> is a shared reborrow `&*e`: the borrow checker then freezes
        // writes through the mutable view while the shared one lives.
        if (e->type.slice() && target.slice() && e->type.form == Type::MutableReference &&
            target.form == Type::SharedReference && *e->type.element == *target.element) {
            auto dereference = std::make_unique<Expr>();
            dereference->kind = Expr::Dereference;
            dereference->span = e->span;
            dereference->type = *e->type.element;
            dereference->is_place = true;
            dereference->mutable_place = true;
            dereference->args.push_back(std::move(e));
            auto borrow = std::make_unique<Expr>();
            borrow->kind = Expr::Borrow;
            borrow->text = "&";
            borrow->span = dereference->span;
            borrow->type = target;
            borrow->args.push_back(std::move(dereference));
            e = std::move(borrow);
            return;
        }
        std::string advice;
        if (target.numeric() && e->type.numeric()) {
            advice = "; use an explicit checked 'as' conversion";
        } else if (e->type.form == Type::Optional && target.form != Type::Optional) {
            advice = "; access the optional payload with if let or the null-default operator";
        }
        s.fail("E0102", "expected " + display(target) + ", found " + display(e->type) + advice,
               e->span);
    }
    Wide integer(const Expr& e, const Type& t, bool negative = false) {
        std::string digits = e.text;
        unsigned base = 10;
        size_t i = 0;
        if (digits.starts_with("0x")) {
            base = 16;
            i = 2;
        } else if (digits.starts_with("0b")) {
            base = 2;
            i = 2;
        }
        if (i == digits.size()) {
            s.fail("E0003", "integer literal requires digits", e.span);
        }
        Wide limit = negative ? -minimum(t) : maximum(t), value = 0;
        bool previous_digit = false;
        for (; i < digits.size(); ++i) {
            char c = digits[i];
            if (c == '_') {
                if (!previous_digit || i + 1 == digits.size()) {
                    s.fail("E0003", "numeric separators must occur between digits", e.span);
                }
                previous_digit = false;
                continue;
            }
            unsigned d = c >= '0' && c <= '9'   ? static_cast<unsigned>(c - '0')
                         : c >= 'a' && c <= 'f' ? static_cast<unsigned>(c - 'a' + 10)
                         : c >= 'A' && c <= 'F' ? static_cast<unsigned>(c - 'A' + 10)
                                                : 99;
            if (d >= base) {
                s.fail("E0003", "invalid digit in integer literal", e.span);
            }
            if (value > (limit - static_cast<Wide>(d)) / base || static_cast<Wide>(d) > limit) {
                s.fail("E0501", "integer literal is outside the range of " + t.name, e.span);
            }
            value = value * base + d;
            previous_digit = true;
        }
        return negative ? -value : value;
    }
    // An untyped number literal anywhere under `e` (a cast is not looked into: it types its
    // operand; a match is treated as holding one).
    bool has_untyped_number(const E& e) {
        if (e->kind == Expr::Float ||
            (e->kind == Expr::Integer && e->literal == Expr::Literal::Number) ||
            e->kind == Expr::Match) {
            return true;
        }
        if (e->kind == Expr::Cast) {
            return false;
        }
        return std::ranges::any_of(e->args, [&](const E& a) { return has_untyped_number(a); });
    }
    // c7 slice 5 (D738): may `e` be checked before its sibling literal, with no expected type?
    // Yes when it holds no untyped number literal, or when it is (a member of) a call to a
    // generic fn whose result is a projection `T.Output` (its type comes from a conformance,
    // never from literal defaulting; `scale(v, 3.0).x != 6.0`).
    bool checkable_first(const E& e) {
        if (!has_untyped_number(e)) {
            return true;
        }
        const Expr* base = e.get();
        while ((base->kind == Expr::Member || base->kind == Expr::Dereference ||
                base->kind == Expr::Borrow || base->kind == Expr::Move) &&
               !base->args.empty()) {
            base = base->args[0].get();
        }
        if (base->kind != Expr::Call || local_root(base->text)) {
            return false;
        }
        const auto* f = find_function(base->text, base->span);
        if (!f || f->generics.empty()) {
            return false;
        }
        if (projection_parts(f->result)) {
            return true;
        }
        // D740: `T.Output` of an operator bound resolves to T; keep its D738 behavior.
        return f->result.form == Type::Parameter &&
               std::ranges::any_of(f->generics, [&](const GenericParam& p) {
                   return p.name == f->result.name &&
                          std::ranges::any_of(
                              p.interfaces, [](const auto& i) { return output_is_self(i.second); });
               });
    }
    bool floating_literal(const E& e) {
        return e->kind == Expr::Float || (e->kind == Expr::Unary && floating_literal(e->args[0]));
    }
    // D-H7.5: the sign of (decimal literal `digits` - v), v >= 0 finite, compared exactly: both
    // become significant digits + a decimal exponent (a double's decimal expansion is finite;
    // 800 digits hold every one).
    static int compare_decimal(std::string_view digits, double v) {
        const auto normal = [](std::string_view text) {
            const auto exponent_at = text.find_first_of("eE");
            int64_t exponent = 0;
            if (exponent_at != std::string_view::npos) {
                const auto tail = text.substr(exponent_at + 1);
                const bool negative = !tail.empty() && tail[0] == '-';
                for (char c : tail) {
                    if (c >= '0' && c <= '9') {
                        exponent = std::min<int64_t>(int64_t{1} << 40, exponent * 10 + (c - '0'));
                    }
                }
                exponent = negative ? -exponent : exponent;
                text = text.substr(0, exponent_at);
            }
            // value = 0.S * 10^(integer digits - leading zeros + exponent), S without the
            // leading / trailing zeros.
            std::string significant;
            int64_t integer_digits = 0, leading = 0;
            bool fraction = false;
            for (char c : text) {
                if (c == '.') {
                    fraction = true;
                    continue;
                }
                integer_digits += fraction ? 0 : 1;
                if (significant.empty() && c == '0') {
                    ++leading;
                } else {
                    significant += c;
                }
            }
            while (!significant.empty() && significant.back() == '0') {
                significant.pop_back();
            }
            return std::pair{significant.empty() ? int64_t{0} : integer_digits - leading + exponent,
                             significant};
        };
        std::array<char, 1100> buffer{};
        const auto written = std::to_chars(buffer.data(), buffer.data() + buffer.size(), v,
                                           std::chars_format::scientific, 800);
        std::string_view exact(buffer.data(), static_cast<size_t>(written.ptr - buffer.data()));
        // "d.ddd..e+XX": the point sits after the first digit.
        const auto [left_exp, left] = normal(digits);
        auto [right_exp, right] = normal(exact);
        if (left.empty() || right.empty()) {
            return left.empty() == right.empty() ? 0 : left.empty() ? -1 : 1;
        }
        if (left_exp != right_exp) {
            return left_exp > right_exp ? 1 : -1;
        }
        const int order = left.compare(right);
        return order == 0 ? 0 : order > 0 ? 1 : -1;
    }
    double floating(const Expr& e, const Type& target) {
        if (e.text.starts_with("0x") || e.text.starts_with("0b")) {
            bool binary = e.text.starts_with("0b");
            std::string digits;
            bool previous = false;
            for (size_t i = 2; i < e.text.size(); ++i) {
                char c = e.text[i];
                if (c == '_') {
                    if (!previous || i + 1 == e.text.size()) {
                        s.fail("E0003", "numeric separators must occur between digits", e.span);
                    }
                    previous = false;
                    continue;
                }
                bool valid = binary ? (c == '0' || c == '1')
                                    : ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                                       (c >= 'A' && c <= 'F'));
                if (!valid) {
                    s.fail("E0003", "invalid integer literal digit", e.span);
                }
                digits += c;
                previous = true;
            }
            if (digits.empty()) {
                s.fail("E0003", "integer literal requires digits", e.span);
            }
            if (binary) {
                std::string hex;
                for (size_t end = digits.size(); end > 0;) {
                    size_t begin = end > 4 ? end - 4 : 0;
                    unsigned value = 0;
                    for (size_t i = begin; i < end; ++i) {
                        value = value * 2 + static_cast<unsigned>(digits[i] - '0');
                    }
                    hex += "0123456789abcdef"[value];
                    end = begin;
                }
                std::reverse(hex.begin(), hex.end());
                digits = std::move(hex);
            }
            double value = 0;
            if (target.name == "f32") {
                float rounded = 0;
                auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), rounded,
                                              std::chars_format::hex);
                if (parsed.ec != std::errc{}) {
                    s.fail("E0501", "integer literal is outside the floating destination range",
                           e.span);
                }
                value = rounded;
            } else if (target.half()) {
                // Exact integer, then one rounding (D900): a double parse first would round
                // twice past 53 significant bits. 2^128 and above is inf in both formats.
                size_t first = digits.find_first_not_of('0');
                if (first != std::string::npos && digits.size() - first > 32) {
                    s.fail("E0501", "integer literal is outside the floating destination range",
                           e.span);
                }
                Wide exact = 0;
                for (size_t i = first == std::string::npos ? digits.size() : first;
                     i < digits.size(); ++i) {
                    const char c = digits[i];
                    const int nibble = c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10;
                    exact = exact * 16 + nibble;
                }
                value = integer_to_floating(exact, target);
                if (std::isinf(value)) {
                    s.fail("E0501", "integer literal is outside the floating destination range",
                           e.span);
                }
            } else {
                auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), value,
                                              std::chars_format::hex);
                if (parsed.ec != std::errc{}) {
                    s.fail("E0501", "integer literal is outside the floating destination range",
                           e.span);
                }
            }
            return value;
        }
        std::string digits;
        for (size_t i = 0; i < e.text.size(); ++i) {
            if (e.text[i] == '_') {
                if (i == 0 || i + 1 == e.text.size() || e.text[i - 1] < '0' ||
                    e.text[i - 1] > '9' || e.text[i + 1] < '0' || e.text[i + 1] > '9') {
                    s.fail("E0003", "numeric separators must occur between digits", e.span);
                }
            } else {
                digits += e.text[i];
            }
        }
        double value = 0;
        auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), value,
                                      std::chars_format::general);
        if (parsed.ptr != digits.data() + digits.size() ||
            parsed.ec == std::errc::invalid_argument) {
            s.fail("E0003", "invalid floating literal", e.span);
        }
        if (parsed.ec == std::errc::result_out_of_range) {
            // from_chars reports both underflow and overflow. IEEE underflow rounds to zero.
            auto exponent_at = digits.find_first_of("eE");
            auto mantissa = digits.substr(0, exponent_at);
            auto dot = mantissa.find('.');
            int64_t before = static_cast<int64_t>(dot == std::string::npos ? mantissa.size() : dot),
                    leading = 0, exponent = 0;
            for (char c : mantissa) {
                if (c == '.') {
                    continue;
                }
                if (c != '0') {
                    break;
                }
                ++leading;
            }
            if (exponent_at != std::string::npos) {
                size_t i = exponent_at + 1;
                bool negative = digits[i] == '-';
                if (digits[i] == '-' || digits[i] == '+') {
                    ++i;
                }
                for (; i < digits.size(); ++i) {
                    exponent = std::min<int64_t>(int64_t{16} * 1024 * 1024,
                                                 exponent * 10 + digits[i] - '0');
                }
                if (negative) {
                    exponent = -exponent;
                }
            }
            if (before - leading - 1 + exponent >= 0) {
                s.fail("E0501", "floating literal is out of range", e.span);
            }
            value = 0.0;
        }
        if (target.name == "f32") {
            float rounded = 0;
            auto conversion = std::from_chars(digits.data(), digits.data() + digits.size(), rounded,
                                              std::chars_format::general);
            if (conversion.ec == std::errc::result_out_of_range) {
                if (std::abs(value) > std::numeric_limits<float>::max()) {
                    s.fail("E0501", "floating literal is out of range for f32", e.span);
                }
                value = round_floating(value, target);
            } else {
                value = rounded;
            }
        }
        if (target.half()) {
            // D-H7.5: one rounding of the decimal. The double only misleads when it lands on a
            // midpoint of the format the decimal is not exactly on: step past it toward it.
            double nearest = value;
            if (half_midpoint(nearest, target)) {
                const int side = compare_decimal(digits, std::abs(nearest));
                if (side != 0) {
                    nearest =
                        std::nextafter(nearest, (side > 0) == (nearest > 0)
                                                    ? std::numeric_limits<double>::infinity()
                                                    : -std::numeric_limits<double>::infinity());
                }
            }
            const double rounded = round_floating(nearest, target);
            if (std::isinf(rounded) && std::isfinite(value)) {
                s.fail("E0501", "floating literal is out of range for " + display_type(target),
                       e.span);
            }
            value = rounded;
        }
        return value;
    }
    // H4.2 (memory-model.md B, D-H4.3): `Atomic<T>` from std::atomic (an instance), or null.
    const Structure* atomic_structure(const Type& type) const {
        const Type* viewed = &type;
        while (viewed->reference() || viewed->form == Type::Owner) {
            viewed = viewed->element.get();
        }
        if (viewed->form != Type::Named) {
            return nullptr;
        }
        const auto found = program.structures->find(viewed->name.str());
        if (found == program.structures->end()) {
            return nullptr;
        }
        const Structure* atomic = found->second;
        if (!atomic->instance_of || !is_atomic_module(atomic->module_name) ||
            atomic->name != "Atomic" || atomic->instance_args.size() != 1) {
            return nullptr;
        }
        return atomic;
    }
    // The result type of an Atomic<T> method (hints), or nothing.
    std::optional<Type> atomic_method_type(const Type& receiver, const std::string& name,
                                           Span span) {
        const Structure* atomic = atomic_structure(receiver);
        bool is_explicit = false;
        const auto* op = atomic ? find_atomic_method(name, is_explicit) : nullptr;
        if (!op) {
            return std::nullopt;
        }
        const Type& value = atomic->instance_args[0];
        if (op->name == "store") {
            return Type{"void"};
        }
        return op->orders == 2 ? resolve_local(Type::result(value, value), span) : value;
    }
    // The type `MemoryOrder` (std::atomic), loaded whenever Atomic<T> / a fence is in use.
    Type memory_order_type() const {
        for (const auto& [name, enumeration] : *program.enumerations) {
            if (is_atomic_module(enumeration->module_name) && enumeration->name == "MemoryOrder") {
                return enumeration->type;
            }
        }
        throw std::logic_error("internal error: std::atomic::MemoryOrder not loaded");
    }
    // E0861: an ordering argument must be a `MemoryOrder` case written at the call
    // (`.acquire`, `MemoryOrder.acquire`) and valid for the operation (`role`).
    std::string atomic_order(E& arg, std::string_view role) {
        expression(arg, memory_order_type());
        std::string name;
        if (arg->kind == Expr::Variant && arg->args.empty()) {
            const auto dot = arg->text.find_last_of('.');
            name = dot == std::string::npos ? arg->text : arg->text.substr(dot + 1);
        }
        if (name.empty()) {
            s.fail("E0861",
                   "a memory order must be a constant `MemoryOrder` case written at the call "
                   "(`.acquire`), not a computed value",
                   arg->span);
        }
        const bool release_like = name == "release" || name == "acq_rel";
        const bool acquire_like = name == "acquire" || name == "acq_rel";
        std::string_view why;
        if (role == "load" && release_like) {
            why = "a load cannot release; use .acquire, .relaxed or .seq_cst";
        } else if (role == "store" && acquire_like) {
            why = "a store cannot acquire; use .release, .relaxed or .seq_cst";
        } else if (role == "failure" && release_like) {
            why = "a failed compare_exchange only loads, so its failure order cannot release; "
                  "use .acquire, .relaxed or .seq_cst";
        } else if (role == "fence" && name == "relaxed") {
            why = "a relaxed fence orders nothing; use .acquire, .release, .acq_rel or .seq_cst";
        }
        if (!why.empty()) {
            s.fail("E0861",
                   std::string("invalid memory order .").append(name).append(": ").append(why),
                   arg->span);
        }
        return name;
    }
    // E0860: only lock-free atomics exist (spec 12 Atomics rule 2, memory-model.md B table).
    // The type check runs where an `Atomic<T>` instance is made (`atomic_lock_free`), so the
    // operation check only has the operation / T match left.
    void atomic_width(const Type& value, const AtomicOperation& op, Span span) {
        if (value.form == Type::Parameter) {
            return; // a generic body: each instance is checked at its own calls
        }
        const bool pointer = value.pointer() || value.null_niche(); // H4.2c: `T*?` too
        const bool flag = value.form == Type::Named && value.name.str() == "bool";
        if (!atomic_method_allowed(op, pointer, flag)) {
            s.fail("E0102",
                   std::string(op.name)
                       .append(" needs an integer Atomic<T>; `")
                       .append(display_type(value))
                       .append(pointer ? "` atomics have load / store / swap / compare_exchange "
                                         "only (D-H4.5)"
                                       : "` atomics have no arithmetic or nand; use fetch_and / "
                                         "fetch_or / fetch_xor"),
                   span);
        }
    }
    // `a.load()`, `a.store_explicit(v, .release)`, ..: rewritten to Expr::PointerMethod
    // `atomic.<op>` (args = `&Atomic<T>` + the values, link_name = the orderings `a[,b]`,
    // cast_type = T); false when `e` is no Atomic<T> method.
    bool atomic_method(E& e) {
        bool is_explicit = false;
        const AtomicOperation* op = find_atomic_method(e->text, is_explicit);
        if (!op) {
            return false;
        }
        const auto receiver_hint = hint(e->args[0]);
        const Structure* atomic = receiver_hint ? atomic_structure(*receiver_hint) : nullptr;
        if (!atomic) {
            return false;
        }
        const Type value = atomic->instance_args[0];
        const size_t want = 1 + op->values + (is_explicit ? op->orders : 0);
        if (e->type_args) {
            s.fail("E0102", std::string(e->text).append(" is not generic; drop the type arguments"),
                   e->span);
        }
        if (e->args.size() != want) {
            s.fail("E0102",
                   std::string(e->text)
                       .append(" takes ")
                       .append(std::to_string(want - 1))
                       .append(want == 2 ? " argument" : " arguments"),
                   e->span);
        }
        atomic_width(value, *op, e->span);
        expression(e->args[0]);
        receiver(e->args[0], Type::compose(Type::SharedReference, atomic->type));
        for (size_t i = 1; i <= op->values; ++i) {
            expression(e->args[i], value);
        }
        std::string orders = "seq_cst";
        if (is_explicit) {
            const std::string_view role = op->name == "load"    ? "load"
                                          : op->name == "store" ? "store"
                                                                : "rmw";
            orders = atomic_order(e->args[1 + op->values], role);
            if (op->orders == 2) {
                orders.append(",").append(atomic_order(e->args[2 + op->values], "failure"));
            }
            e->args.resize(1 + op->values); // constant cases: nothing to evaluate
        } else if (op->orders == 2) {
            orders = "seq_cst,seq_cst";
        }
        e->kind = Expr::PointerMethod;
        e->link_name = std::move(orders);
        e->cast_type = value;
        e->is_place = false;
        if (op->name == "store") {
            e->type = Type{"void"};
        } else if (op->orders == 2) {
            e->type = resolve_local(Type::result(value, value), e->span);
        } else {
            e->type = value;
        }
        e->text = std::string("atomic.").append(op->name);
        return true;
    }
    // `atomic::fence(.acquire)` / `atomic::compiler_fence(.seq_cst)`; false for any other call.
    // H4.2b (D867): also the bare `fence(..)` after `import std::atomic::fence;`.
    bool atomic_fence(E& e) {
        if (local_root(e->text)) {
            return false;
        }
        std::optional<std::pair<Module*, std::string>> selected;
        if (e->text.find('.') == std::string::npos) {
            if (functions.contains(e->text)) {
                return false; // this module's own `fn fence`
            }
            const auto* symbol = imported_symbol(unit, e->text);
            if (!symbol || symbol->kind != Unit::ImportedSymbol::Function) {
                return false;
            }
            selected.emplace(&program.units[symbol->unit]->module, symbol->name);
        } else {
            selected = module_member(program, unit, e->text);
        }
        if (!selected || !is_atomic_module(selected->first->name) ||
            !is_atomic_fence(selected->second)) {
            return false;
        }
        if (e->type_args || e->args.size() != 1) {
            s.fail("E0102",
                   std::string(selected->second).append(" takes one argument: the MemoryOrder"),
                   e->span);
        }
        e->link_name = atomic_order(e->args[0], "fence");
        e->args.clear();
        e->kind = Expr::PointerMethod;
        e->text = std::string("atomic.").append(selected->second);
        e->type = Type{"void"};
        e->is_place = false;
        return true;
    }
    // Built-in array/view methods: `len()` gives usize; `slice(start, end)` gives a view that is
    // mutable when the receiver is a mutable reference (the checker refines this by expectation).
    static std::optional<Type> array_method(const Type& receiver, const std::string& name) {
        auto viewed = receiver;
        while (viewed.reference() || viewed.form == Type::Owner) {
            viewed = *viewed.element;
        }
        auto type = receiver;
        while (type.reference() || type.form == Type::Owner) {
            type = *type.element;
        }
        if (type.form != Type::Array) {
            return {};
        }
        if (name == "len") {
            return Type{"usize"};
        }
        if (name == "slice") {
            return Type::compose(receiver.form == Type::MutableReference ? Type::MutableReference
                                                                         : Type::SharedReference,
                                 Type::array(*type.element, Type::unsized));
        }
        // H2.2c (D573): a view's data pointer (checked where the call is, raw_view callers).
        if (receiver.slice() && (name == "as_ptr" || name == "as_mut_ptr")) {
            return Type::compose(name == "as_ptr" ? Type::ConstPointer : Type::Pointer,
                                 *type.element);
        }
        return {};
    }
    // H2.2a built-in methods on `T*` / `const T*` (raw-memory.md Provenance lowering, Unsafe
    // operations row 3; D588 for the `T*?` results).
    enum class PointerOperand : uint8_t { None, Count, Offset, Origin, Address, Value };
    struct PointerMethodInfo {
        bool unsafe;
        bool arithmetic; // needs a sized pointee (GEP element / size_of divisor)
        PointerOperand operand;
    };
    static std::optional<PointerMethodInfo> pointer_method_info(const std::string& name) {
        using O = PointerOperand;
        static const std::map<std::string, PointerMethodInfo, std::less<>> table{
            {"add", {true, true, O::Count}},
            {"sub", {true, true, O::Count}},
            {"offset", {true, true, O::Offset}},
            {"wrapping_add", {false, true, O::Count}},
            {"wrapping_sub", {false, true, O::Count}},
            {"wrapping_offset", {false, true, O::Offset}},
            {"diff", {true, true, O::Origin}},
            {"addr", {false, false, O::None}},
            {"with_addr", {false, false, O::Address}},
            {"expose_provenance", {false, false, O::None}},
            {"cast", {false, false, O::None}},
            {"cast_mut", {false, false, O::None}},
            {"cast_const", {false, false, O::None}},
            // H2.2b access (spec 15 Raw memory rule 3): all unsafe, all need a sized pointee.
            {"read", {true, true, O::None}},
            {"read_unaligned", {true, true, O::None}},
            {"read_volatile", {true, true, O::None}},
            {"write", {true, true, O::Value}},
            {"write_unaligned", {true, true, O::Value}},
            {"write_volatile", {true, true, O::Value}},
            {"drop_in_place", {true, true, O::None}},
        };
        const auto found = table.find(name);
        return found == table.end() ? std::nullopt : std::optional{found->second};
    }
    // The result type of `receiver.name(..)` (receiver a pointer, name in the table); nothing
    // when it depends on a missing or wrong `cast<U>` argument or a wrong cast direction.
    std::optional<Type> pointer_method_type(const Type& receiver, const std::string& name,
                                            const TypeArguments* type_args) {
        if (name == "add" || name == "sub" || name == "offset") {
            return receiver;
        }
        if (name.starts_with("wrapping_") || name == "with_addr") {
            return Type::compose(Type::Optional, receiver);
        }
        if (name == "diff") {
            return Type{"isize"};
        }
        if (name.starts_with("read")) {
            return *receiver.element;
        }
        if (name.starts_with("write") || name == "drop_in_place") {
            return Type{"void"};
        }
        if (name == "addr" || name == "expose_provenance") {
            return Type{"usize"};
        }
        if (name == "cast") {
            if (!type_args || type_args->size() != 1 || (*type_args)[0].value) {
                return {};
            }
            return Type::compose(receiver.form,
                                 resolve_local((*type_args)[0].type, (*type_args)[0].span));
        }
        if (name == "cast_mut" && receiver.form == Type::ConstPointer) {
            return Type::compose(Type::Pointer, *receiver.element);
        }
        if (name == "cast_const" && receiver.form == Type::Pointer) {
            return Type::compose(Type::ConstPointer, *receiver.element);
        }
        return {};
    }
    void pointer_method(E& e) {
        const auto info = *pointer_method_info(e->text);
        expression(e->args[0]);
        const Type receiver_type = e->args[0]->type;
        if (!receiver_type.pointer()) {
            s.fail("E0102", "'" + e->text + "' is a pointer method", e->span);
        }
        const bool access = e->text.starts_with("read") || e->text.starts_with("write") ||
                            e->text == "drop_in_place";
        if (info.unsafe && unsafe_depth == 0) {
            s.fail("E0830",
                   "'p." + e->text + "' requires an `unsafe { }` block (" +
                       (access ? std::string("p must point to a live, initialized value")
                        : e->text == "diff"
                            ? std::string("both pointers must be in one allocation")
                            : "the result must stay inside one allocation; wrapping_" + e->text +
                                  " is the safe form") +
                       ")",
                   e->span);
        }
        if (access && !e->text.starts_with("read") && receiver_type.form != Type::Pointer) {
            s.fail("E0102",
                   "'" + e->text +
                       "' writes through the pointer; it needs a `T*`, not `const T*` "
                       "(cast_mut() if the memory is mutable)",
                   e->span);
        }
        // H2.2b slice 2 (D663): every sized pointee reads / writes, aggregates and owners too
        // (read = bitwise move out, write = no drop of the old value, A15 / A16); an unsized
        // array pointee never forms (E0102 "unsized arrays exist only behind views").
        if (e->type_args && e->text != "cast") {
            s.fail("E0102", "'" + e->text + "' is not generic; drop the type arguments", e->span);
        }
        const size_t want = info.operand == PointerOperand::None ? 1 : 2;
        if (e->args.size() != want) {
            s.fail("E0102",
                   e->text + (want == 1 ? "() takes no arguments" : "() takes one argument"),
                   e->span);
        }
        const Type& pointee = *receiver_type.element;
        if (const auto opaque = program.structures->find(pointee.name);
            pointee.form == Type::Named && opaque != program.structures->end() &&
            opaque->second->c_opaque && (access || info.arithmetic)) {
            // R6a.7 slice 3: a `c opaque` pointee has no size: no read / write / arithmetic.
            s.fail("E0607",
                   "'" + e->text + "' needs a sized pointee; c opaque type '" +
                       opaque->second->name + "' has no size or value",
                   e->span);
        }
        if (pointer_read_method(e->text) && stores_borrow(pointee)) {
            s.fail("E0102",
                   "'" + e->text + "' copies `" + display_type(pointee) +
                       "` out of raw memory with no lifetime; a pointee holding a borrow cannot "
                       "be read (D665); reborrow the pointee with `&*p` instead",
                   e->span);
        }
        if (info.arithmetic && pointee == Type{"void"}) {
            s.fail("E0102",
                   std::string(access ? "'" + e->text + "' needs a sized pointee to access"
                                      : "pointer arithmetic needs a sized pointee") +
                       "; cast `void*` with cast<u8>() first",
                   e->span);
        }
        switch (info.operand) {
        case PointerOperand::Count:
        case PointerOperand::Address:
            expression(e->args[1], Type{"usize"});
            break;
        case PointerOperand::Offset:
            expression(e->args[1], Type{"isize"});
            break;
        case PointerOperand::Origin:
            expression(e->args[1], Type::compose(Type::ConstPointer, pointee));
            break;
        case PointerOperand::Value:
            expression(e->args[1], pointee);
            break;
        case PointerOperand::None:
            break;
        }
        auto method_type = pointer_method_type(receiver_type, e->text, e->type_args.get());
        if (!method_type) {
            if (e->text == "cast") {
                s.fail("E0102", "cast takes one type argument: p.cast<U>()", e->span);
            }
            s.fail("E0102",
                   e->text == "cast_mut"
                       ? "cast_mut() turns a `const T*` into `T*`; this pointer is already `T*`"
                       : "cast_const() turns a `T*` into `const T*`; this pointer is already const",
                   e->span);
        }
        e->kind = Expr::PointerMethod;
        e->type = *method_type;
        e->type_args.reset();
        e->is_place = false;
    }
    // R6a.7 slice 3: the `c enum` a path prefix names (`Status`, `m::Status`), else null. No
    // failure on a non-type prefix (`local.field`), so Name checking may ask first.
    const Structure* c_enum_named(const std::string& name) {
        if (name.empty() || local_root(name)) {
            return nullptr;
        }
        const Module* target = &module;
        auto member = name;
        if (auto selected = module_member(program, unit, name)) {
            target = selected->first;
            member = selected->second;
        } else if (name.find('.') != std::string::npos) {
            return nullptr;
        }
        auto found = program.structures->find(target->name + '.' + member);
        if (found == program.structures->end() || !found->second->c_enum) {
            return nullptr;
        }
        return found->second;
    }
    // The constant `E.member` (or `.member` against an expected E) of a c enum, else null.
    std::pair<const Structure*, const Structure::CEnumMember*>
    c_enum_member(const std::string& text, const std::optional<Type>& expected) {
        const auto dot = text.find_last_of('.');
        if (dot == std::string::npos) {
            return {};
        }
        const Structure* d = nullptr;
        if (dot == 0) {
            if (expected) {
                if (auto found = program.structures->find(expected->name);
                    found != program.structures->end() && found->second->c_enum) {
                    d = found->second;
                }
            }
        } else {
            d = c_enum_named(text.substr(0, dot));
        }
        if (!d) {
            return {};
        }
        for (const auto& member : d->c_enum_members) {
            if (member.name == text.substr(dot + 1)) {
                return {d, &member};
            }
        }
        return {d, nullptr};
    }
    // The member's value as a checked literal of the representation (sign kept as a unary).
    E c_enum_literal(const Structure::CEnumMember& member, Span span) {
        auto value = std::make_unique<Expr>();
        value->kind = Expr::Integer;
        value->span = span;
        const bool negative = member.value.starts_with('-');
        value->text = negative ? member.value.substr(1) : member.value;
        if (!negative) {
            return value;
        }
        auto unary = std::make_unique<Expr>();
        unary->kind = Expr::Unary;
        unary->text = "-";
        unary->span = span;
        unary->args.push_back(std::move(value));
        return unary;
    }
    // `E.member` -> the identity "distinct_repr" over its literal (type E), like E.from_raw(v).
    bool c_enum_constant(E& e, const std::optional<Type>& expected) {
        const auto [d, member] = c_enum_member(e->text, expected);
        if (!d) {
            return false;
        }
        if (!member) {
            s.fail("E0100",
                   "c enum '" + d->name + "' has no constant '" +
                       e->text.substr(e->text.find_last_of('.') + 1) + "'",
                   e->span);
        }
        if (d->module_name != module.name && !d->public_symbol) {
            s.fail("E0111", "c enum '" + d->name + "' is private", e->span);
        }
        auto literal = c_enum_literal(*member, e->span);
        expression(literal, d->fields[0].type);
        const auto dot = e->text.find_last_of('.');
        e->type = dot == 0 ? *expected
                           : resolve_type(program, unit, Type{e->text.substr(0, dot)}, e->span);
        e->kind = Expr::PointerMethod;
        e->text = "distinct_repr";
        e->args.clear();
        e->args.push_back(std::move(literal));
        e->is_place = false;
        e->mutable_place = false;
        return true;
    }
    // H3.1c (D-C63): `D.from_repr(t)` -> D and `d.repr()` -> T, the only conversions of a
    // `distinct D: T`. Both become the identity Expr::PointerMethod "distinct_repr" (args =
    // {operand}): D lowers to T, so lowering passes the value through.
    // The type a `D.from_repr(..)` / `d.repr()` call has (hint), else nullopt.
    // R6a.7 slice 3: a `c enum` also spells them `E.from_raw(t)` / `e.raw()` (spec 14); the
    // suffix length of a builder call `D.from_repr` / `D.from_raw`, else 0 (raw = c enum only).
    static size_t from_suffix(std::string_view text, bool& raw) {
        static constexpr std::string_view repr = ".from_repr", from_raw = ".from_raw";
        raw = text.ends_with(from_raw);
        return text.ends_with(repr) ? repr.size() : raw ? from_raw.size() : 0;
    }
    static size_t read_suffix(std::string_view text, bool& raw) {
        static constexpr std::string_view repr = ".repr", read_raw = ".raw";
        raw = text.ends_with(read_raw);
        return text.ends_with(repr) ? repr.size() : raw ? read_raw.size() : 0;
    }
    static bool conversion_fits(const Structure* d, bool raw) {
        return d && (!raw || d->c_enum);
    }
    // `S.b.raw()` / `S.b.repr()`: the call path is a c enum constant plus the read suffix, so
    // the receiver is the constant, not a module alias (a local root is the usual receiver).
    bool constant_receiver(const std::string& text) {
        bool raw = false;
        const auto suffix = read_suffix(text, raw);
        return suffix && text.size() > suffix && !local_root(text) &&
               c_enum_member(text.substr(0, text.size() - suffix), {}).first;
    }
    std::optional<Type> distinct_conversion_type(const Expr& e) {
        bool raw = false;
        if (const auto from = from_suffix(e.text, raw); e.kind == Expr::Call && !e.type_args &&
                                                        from && !local_root(e.text) &&
                                                        !functions.contains(e.text)) {
            const Type d =
                resolve_type(program, unit, Type{e.text.substr(0, e.text.size() - from)}, e.span);
            return conversion_fits(distinct_structure(program, d), raw) ? std::optional<Type>{d}
                                                                        : std::nullopt;
        }
        std::optional<Type> receiver;
        if (const auto repr = read_suffix(e.text, raw);
            e.kind == Expr::Call && e.args.empty() && repr &&
            (local_root(e.text) || constant_receiver(e.text))) {
            auto object = std::make_unique<Expr>();
            object->kind = Expr::Name;
            object->text = e.text.substr(0, e.text.size() - repr);
            object->span = e.span;
            receiver = hint(object);
        } else if (e.kind == Expr::MethodCall && (e.text == "repr" || e.text == "raw") &&
                   e.args.size() == 1) {
            raw = e.text == "raw";
            receiver = hint(e.args[0]);
        }
        if (!receiver) {
            return std::nullopt;
        }
        const auto* d =
            distinct_structure(program, receiver->reference() ? *receiver->element : *receiver);
        return conversion_fits(d, raw) ? std::optional<Type>{d->fields[0].type} : std::nullopt;
    }
    bool distinct_conversion(E& e) {
        bool raw = false;
        if (const auto from = from_suffix(e->text, raw); e->kind == Expr::Call && !e->type_args &&
                                                         from && !local_root(e->text) &&
                                                         !functions.contains(e->text)) {
            const Type d = resolve_type(program, unit,
                                        Type{e->text.substr(0, e->text.size() - from)}, e->span);
            const auto* target = distinct_structure(program, d);
            if (!conversion_fits(target, raw)) {
                return false;
            }
            if (target->module_name != module.name && !target->public_symbol) {
                s.fail("E0111", "distinct type '" + target->name + "' is private", e->span);
            }
            if (e->args.size() != 1) {
                s.fail("E0102",
                       e->text + " takes one " + display_type(target->fields[0].type) + " value",
                       e->span);
            }
            expression(e->args[0], target->fields[0].type);
            e->type = d;
        } else if (e->kind == Expr::MethodCall && (e->text == "repr" || e->text == "raw") &&
                   e->args.size() == 1) {
            const auto receiver = hint(e->args[0]);
            if (!receiver) {
                return false;
            }
            const auto* target =
                distinct_structure(program, receiver->reference() ? *receiver->element : *receiver);
            if (!conversion_fits(target, e->text == "raw")) {
                return false;
            }
            expression(e->args[0]); // a Copy value (the declaration requires a Copy T)
            dereference(e->args[0]);
            e->type = target->fields[0].type;
        } else {
            return false;
        }
        e->kind = Expr::PointerMethod;
        e->text = "distinct_repr";
        e->is_place = false;
        return true;
    }
    // H7.1 (spec 5 SIMD and numeric hardware rule 6, simd.md D904): compiler-known bit / byte
    // methods on every integer type. `x.op(..)` and `T.from_*(v)` become Expr::PointerMethod
    // "int.<op>" (args = the integer or byte array [+ the u32 rotate count], cast_type = the
    // integer type T); a constant operand folds here, so constants and run time agree.
    enum class IntResult : uint8_t { Self, U32, Bool, Bytes };
    struct IntMethodInfo {
        IntResult result;
        bool count;         // takes the `n: u32` rotate count
        bool unsigned_only; // is_power_of_two / next_power_of_two (D904)
    };
    static const IntMethodInfo* int_method_info(std::string_view name) {
        using R = IntResult;
        static const std::map<std::string, IntMethodInfo, std::less<>> table{
            {"count_ones", {R::U32, false, false}},
            {"count_zeros", {R::U32, false, false}},
            {"leading_zeros", {R::U32, false, false}},
            {"trailing_zeros", {R::U32, false, false}},
            {"rotate_left", {R::Self, true, false}},
            {"rotate_right", {R::Self, true, false}},
            {"swap_bytes", {R::Self, false, false}},
            {"reverse_bits", {R::Self, false, false}},
            {"to_be", {R::Self, false, false}},
            {"to_le", {R::Self, false, false}},
            {"to_le_bytes", {R::Bytes, false, false}},
            {"to_be_bytes", {R::Bytes, false, false}},
            {"to_ne_bytes", {R::Bytes, false, false}},
            {"is_power_of_two", {R::Bool, false, true}},
            {"next_power_of_two", {R::Self, false, true}},
        };
        const auto found = table.find(name);
        return found == table.end() ? nullptr : &found->second;
    }
    // `T.from_be(v)` / `T.from_le(v)` / `T.from_{le,be,ne}_bytes(b)` with T an integer type
    // name: {T, the member}, else nothing.
    std::optional<std::pair<Type, std::string>> int_static(const Expr& e) const {
        if (e.kind != Expr::Call || e.type_args || local_root(e.text)) {
            return std::nullopt;
        }
        const auto dot = e.text.find('.');
        if (dot == std::string::npos || e.text.find('.', dot + 1) != std::string::npos) {
            return std::nullopt;
        }
        const Type t{e.text.substr(0, dot)};
        std::string member = e.text.substr(dot + 1);
        if (!t.integer() ||
            (member != "from_be" && member != "from_le" && member != "from_le_bytes" &&
             member != "from_be_bytes" && member != "from_ne_bytes")) {
            return std::nullopt;
        }
        return std::pair{t, std::move(member)};
    }
    static Type int_bytes_type(const Type& t) {
        return Type::array(Type{"u8"}, static_cast<uint64_t>(t.bits() / 8));
    }
    static std::optional<Type> int_method_type(Type receiver, std::string_view name) {
        while (receiver.reference()) {
            receiver = *receiver.element;
        }
        const auto* info =
            receiver.form == Type::Named && receiver.integer() ? int_method_info(name) : nullptr;
        if (!info) {
            return std::nullopt;
        }
        switch (info->result) {
        case IntResult::U32:
            return Type{"u32"};
        case IntResult::Bool:
            return Type{"bool"};
        case IntResult::Bytes:
            return int_bytes_type(receiver);
        case IntResult::Self:
            break;
        }
        return receiver;
    }
    // The folded value of `int.<op>` on constant bits `v` (rotate count `n`); nothing for a
    // byte array result. E0501 when next_power_of_two overflows (P0001 at run time).
    std::optional<Wide> fold_int_method(std::string_view op, Wide v, Wide n, const Type& t,
                                        Span span) {
        using Bits = unsigned _BitInt(256);
        const int w = t.bits();
        if (w <= 0) {
            return std::nullopt; // int_method only admits integer types (bits > 0)
        }
        const Bits mask = (Bits{1} << w) - 1;
        const Bits x = static_cast<Bits>(v) & mask;
        const auto bit = [&](int i) { return ((x >> i) & 1) != 0; };
        const auto signed_back = [&](Bits r) -> Wide {
            r &= mask;
            return t.signed_int() && ((r >> (w - 1)) & 1) ? static_cast<Wide>(r) - (Wide{1} << w)
                                                          : static_cast<Wide>(r);
        };
        const auto swapped = [&] {
            Bits r = 0;
            for (int i = 0; i < w / 8; ++i) {
                r |= ((x >> (8 * i)) & 0xff) << (w - 8 - 8 * i);
            }
            return r;
        };
        int ones = 0;
        for (int i = 0; i < w; ++i) {
            ones += bit(i) ? 1 : 0;
        }
        if (op == "count_ones" || op == "count_zeros") {
            return Wide{op == "count_ones" ? ones : w - ones};
        }
        if (op == "leading_zeros" || op == "trailing_zeros") {
            int zeros = 0;
            while (zeros < w && !bit(op == "leading_zeros" ? w - 1 - zeros : zeros)) {
                ++zeros;
            }
            return Wide{zeros};
        }
        if (op == "rotate_left" || op == "rotate_right") {
            const int k = static_cast<int>(static_cast<Bits>(n) % static_cast<Bits>(w));
            const int left = op == "rotate_left" ? k : (w - k) % w;
            return signed_back(left == 0 ? x : (x << left) | (x >> (w - left)));
        }
        if (op == "swap_bytes" || op == "to_be" || op == "from_be") {
            return signed_back(swapped());
        }
        if (op == "to_le" || op == "from_le") {
            return v; // little-endian targets only (simd.md Lane semantics)
        }
        if (op == "reverse_bits") {
            Bits r = 0;
            for (int i = 0; i < w; ++i) {
                r |= static_cast<Bits>(bit(i) ? 1 : 0) << (w - 1 - i);
            }
            return signed_back(r);
        }
        if (op == "is_power_of_two") {
            return Wide{ones == 1 ? 1 : 0};
        }
        if (op == "next_power_of_two") {
            Bits p = 1;
            while (p < x) {
                p <<= 1;
            }
            if (p > mask) {
                s.fail("E0501",
                       "invalid constant arithmetic: next_power_of_two overflows " +
                           display_type(t),
                       span);
            }
            return static_cast<Wide>(p);
        }
        return std::nullopt;
    }
    // A const initializer's `K.op(..)` / `(e).op(..)` with op an integer method: checked as
    // the method (its constant receiver folds); false leaves `e` untouched.
    bool int_constant_call(E& e) {
        const auto dot = e->text.find_last_of('.');
        if (e->kind == Expr::Call && dot != std::string::npos && !e->type_args &&
            int_method_info(std::string_view(e->text).substr(dot + 1))) {
            auto object = std::make_unique<Expr>();
            object->kind = Expr::Name;
            object->text = e->text.substr(0, dot);
            object->span = e->span;
            const auto self_hint = hint(object);
            if (!self_hint || !int_method_type(*self_hint, e->text.substr(dot + 1))) {
                return false;
            }
            e->text = e->text.substr(dot + 1);
            e->kind = Expr::MethodCall;
            e->args.insert(e->args.begin(), std::move(object));
        }
        return e->kind == Expr::MethodCall && int_method(e);
    }
    // `x.count_ones()` .. on an integer receiver (MethodCall) or `T.from_be(v)` .. (Call);
    // false when `e` is neither.
    bool int_method(E& e) {
        Type t;
        std::string op;
        if (auto found = int_static(*e)) {
            t = found->first;
            op = std::move(found->second);
            if (e->args.size() != 1) {
                s.fail("E0102",
                       e->text + " takes one " +
                           display_type(op.ends_with("_bytes") ? int_bytes_type(t) : t) + " value",
                       e->span);
            }
            expression(e->args[0], op.ends_with("_bytes") ? int_bytes_type(t) : t);
            if (op == "from_be" || op == "from_le") {
                dereference(e->args[0]);
            }
        } else if (e->kind == Expr::MethodCall && !e->args.empty()) {
            const auto self_hint = hint(e->args[0]);
            if (!self_hint || !int_method_type(*self_hint, e->text)) {
                return false;
            }
            op = e->text;
            const auto* info = int_method_info(op);
            if (e->type_args) {
                s.fail("E0102", "'" + op + "' is not generic; drop the type arguments", e->span);
            }
            if (e->args.size() != (info->count ? 2u : 1u)) {
                s.fail("E0102",
                       op + (info->count ? " takes one u32 argument" : " takes no arguments"),
                       e->span);
            }
            expression(e->args[0]);
            dereference(e->args[0]);
            t = e->args[0]->type;
            if (info->unsigned_only && t.signed_int()) {
                s.fail("E0102",
                       op + " needs an unsigned integer; `" + display_type(t) +
                           "` is signed (cast to the unsigned type of the same width)",
                       e->span);
            }
            if (info->count) {
                expression(e->args[1], Type{"u32"});
                dereference(e->args[1]);
            }
        } else {
            return false;
        }
        const auto typed = e->kind == Expr::MethodCall ? int_method_type(t, op) : t;
        e->kind = Expr::PointerMethod;
        e->type = *typed;
        e->cast_type = t;
        e->is_place = false;
        e->text = "int." + op;
        if (e->type.integer() || e->type.name == "bool") {
            const auto& arg = e->args[0];
            const bool counted = e->args.size() == 2;
            if (arg->constant && (!counted || e->args[1]->constant)) {
                if (const auto folded =
                        fold_int_method(op, *arg->constant,
                                        counted ? *e->args[1]->constant : Wide{0}, t, e->span)) {
                    e->constant = *folded;
                }
            } else if (op.ends_with("_bytes") && op.starts_with("from_") &&
                       arg->kind == Expr::ArrayLiteral) {
                if (const auto folded = fold_int_bytes(op, *arg, t)) {
                    e->constant = *folded;
                }
            }
        }
        return true;
    }
    // H7.3 (spec SIMD rule 3): a lane-wise binary operator on two values of one Simd type. No
    // `==` / `<` (vectors implement neither Eq nor Order): compares are `lanes_*` methods.
    void simd_binary(E& e, bool logical, bool compare, bool shift) {
        const auto& op = e->text;
        const Type t = e->args[0]->type;
        if (logical || compare) {
            s.fail("E0102",
                   "Simd values have no '" + op +
                       "'; compare lanes with lanes_eq / lanes_ne / lanes_lt / lanes_le / "
                       "lanes_gt / lanes_ge (a lane mask)",
                   e->span);
        }
        if (!t.simd() || !(e->args[1]->type == t)) {
            s.fail("E0102",
                   "operator '" + op + "' needs two values of one Simd type; found `" +
                       display_type(t) + "` and `" + display_type(e->args[1]->type) +
                       "` (use T.splat(x) for a scalar)",
                   e->span);
        }
        const Type& lane = *t.element;
        const bool wrapping = op == "+%" || op == "-%" || op == "*%";
        if (lane.floating() ? op != "+" && op != "-" && op != "*" && op != "/"
                            : !(wrapping || shift || op == "+" || op == "-" || op == "*" ||
                                op == "/" || op == "%" || op == "&" || op == "|" || op == "^")) {
            s.fail("E0102",
                   "operator '" + op + "' does not apply to `" + display_type(t) + "` lanes",
                   e->span);
        }
        e->type = t;
    }
    // H7.3 (spec 5 SIMD and numeric hardware rules 2-4, simd.md Lane semantics): compiler-known
    // methods of `Simd<T, N>`. `v.op(..)` and `X.splat(x)` / `X.from_array(a)` (X a `TxN`
    // alias) become Expr::PointerMethod "simd.<op>" (args = the receiver first, then the
    // arguments; cast_type = the receiver's Simd type). No constant folding: a Simd value is
    // never a constant (lowering builds it per lane, also at O0).
    static Type simd_receiver(Type receiver) {
        while (receiver.reference()) {
            receiver = *receiver.element;
        }
        return receiver;
    }
    // The D898 mask of `Simd<T, N>`: `Simd<iK, N>`, K = bits of T.
    static Type simd_mask(const Type& t) {
        return Type::simd_of(Type{TypeName("i" + std::to_string(t.element->bits()))}, t.length);
    }
    // The result of `v.name(..)` on a Simd receiver, nothing for an unknown name (the shuffle
    // result needs its index array, so it is the receiver here and set when checked).
    static std::optional<Type> simd_method_type(Type receiver, std::string_view name) {
        receiver = simd_receiver(receiver);
        if (!receiver.simd()) {
            return std::nullopt;
        }
        static const std::set<std::string, std::less<>> same{
            "min", "max", "abs", "sqrt", "floor", "ceil", "round", "trunc", "mul_add", "shuffle"};
        static const std::set<std::string, std::less<>> lane{
            "reduce_add", "reduce_min", "reduce_max", "reduce_and", "reduce_or", "reduce_xor"};
        if (same.contains(name)) {
            return receiver;
        }
        if (lane.contains(name)) {
            return *receiver.element;
        }
        if (name.starts_with("lanes_") &&
            (name == "lanes_eq" || name == "lanes_ne" || name == "lanes_lt" || name == "lanes_le" ||
             name == "lanes_gt" || name == "lanes_ge")) {
            return simd_mask(receiver);
        }
        if (name == "any" || name == "all") {
            return Type{"bool"};
        }
        if (name == "to_array") {
            return Type::array(*receiver.element, receiver.length);
        }
        if (name == "select") {
            return receiver; // refined from the operands when checked
        }
        if (name == "store") {
            return Type{"void"};
        }
        return std::nullopt;
    }
    // `Slice<T>` / `SliceMut<T>` of the lanes of `t` (spec SIMD rule 2 load / store).
    static Type simd_view(const Type& t, bool exclusive) {
        return Type::compose(exclusive ? Type::MutableReference : Type::SharedReference,
                             Type::array(*t.element, Type::unsized));
    }
    // `f32x4.splat(x)` / `f32x4.from_array(a)` / `f32x4.load(xs, i)`: {the Simd type, the
    // member}, else nothing.
    std::optional<std::pair<Type, std::string>> simd_static(const Expr& e) const {
        if (e.kind != Expr::Call || e.type_args || local_root(e.text)) {
            return std::nullopt;
        }
        const auto dot = e.text.find('.');
        if (dot == std::string::npos || e.text.find('.', dot + 1) != std::string::npos) {
            return std::nullopt;
        }
        const auto root = e.text.substr(0, dot);
        std::string member = e.text.substr(dot + 1);
        if (member != "splat" && member != "from_array" && member != "load") {
            return std::nullopt;
        }
        if (const auto alias = simd_alias(root)) {
            return std::pair{Type::simd_of(canonical_type(alias->first), alias->second),
                             std::move(member)};
        }
        // `type V3 = Simd<f32, 3>;` names a Simd of any lane count (spec SIMD rule 1): the only
        // spelling with static members when N is not a `TxN` name.
        if (const auto named = visible_alias(program, unit, root);
            named && named->alias.generics.empty() && named->alias.resolved &&
            named->alias.resolved->simd()) {
            return std::pair{*named->alias.resolved, std::move(member)};
        }
        return std::nullopt;
    }
    void simd_arity(const E& e, size_t count, const std::string& what) {
        if (e->args.size() != count + 1) {
            s.fail("E0102", e->text + " takes " + what, e->span);
        }
    }
    void simd_lanes_need(const E& e, const Type& t, bool ok, const std::string& what) {
        if (!ok) {
            s.fail("E0102",
                   e->text + " needs " + what + " lanes; `" + display_type(t) + "` has " +
                       display_type(*t.element) + " lanes",
                   e->span);
        }
    }
    // `v.op(..)` on a Simd receiver (MethodCall) or `X.splat(x)` / `X.from_array(a)` (Call);
    // false when `e` is neither.
    bool simd_method(E& e) {
        Type t;
        std::string op;
        if (auto found = simd_static(*e)) {
            t = found->first;
            op = std::move(found->second);
            if (op == "load") {
                // Bounds-checked unaligned load of lanes xs[i .. i + N] (P0006).
                if (e->args.size() != 2) {
                    s.fail("E0102",
                           e->text + " takes a " + display_type(simd_view(t, false)) +
                               " and a usize index",
                           e->span);
                }
                expression(e->args[0], simd_view(t, false));
                expression(e->args[1], Type{"usize"});
                dereference(e->args[1]);
            } else if (e->args.size() != 1) {
                s.fail("E0102",
                       e->text + " takes one " +
                           display_type(op == "splat" ? *t.element
                                                      : Type::array(*t.element, t.length)) +
                           " value",
                       e->span);
            }
            if (op != "load") {
                expression(e->args[0],
                           op == "splat" ? *t.element : Type::array(*t.element, t.length));
            }
            e->kind = Expr::PointerMethod;
            e->type = t;
            e->cast_type = t;
            e->is_place = false;
            e->text = "simd." + op;
            return true;
        }
        if (e->kind != Expr::MethodCall || e->args.empty()) {
            return false;
        }
        const auto self_hint = hint(e->args[0]);
        if (!self_hint || !simd_method_type(*self_hint, e->text)) {
            return false;
        }
        op = e->text;
        if (e->type_args) {
            s.fail("E0102", "'" + op + "' is not generic; drop the type arguments", e->span);
        }
        expression(e->args[0]);
        dereference(e->args[0]);
        t = e->args[0]->type;
        const Type& lane = *t.element;
        Type produced = *simd_method_type(t, op);
        const auto same_operands = [&](size_t count) {
            simd_arity(e, count,
                       count == 1 ? "one " + display_type(t) + " argument"
                                  : std::to_string(count) + " " + display_type(t) + " arguments");
            for (size_t i = 1; i <= count; ++i) {
                expression(e->args[i], t);
                dereference(e->args[i]);
            }
        };
        if (op.starts_with("lanes_") || op == "min" || op == "max") {
            same_operands(1);
        } else if (op == "mul_add") {
            simd_lanes_need(e, t, lane.floating(), "float");
            same_operands(2);
        } else if (op == "sqrt" || op == "floor" || op == "ceil" || op == "round" ||
                   op == "trunc") {
            simd_lanes_need(e, t, lane.floating(), "float");
            simd_arity(e, 0, "no arguments");
        } else if (op == "abs") {
            simd_lanes_need(e, t, lane.floating() || lane.signed_int(), "signed integer or float");
            simd_arity(e, 0, "no arguments");
        } else if (op == "reduce_and" || op == "reduce_or" || op == "reduce_xor") {
            simd_lanes_need(e, t, lane.integer(), "integer");
            simd_arity(e, 0, "no arguments");
        } else if (op == "store") {
            // Bounds-checked unaligned store of the lanes to ys[i .. i + N] (P0006).
            simd_arity(e, 2, "a " + display_type(simd_view(t, true)) + " and a usize index");
            expression(e->args[1], simd_view(t, true));
            expression(e->args[2], Type{"usize"});
            dereference(e->args[2]);
        } else if (op.starts_with("reduce_") || op == "to_array") {
            simd_arity(e, 0, "no arguments");
        } else if (op == "any" || op == "all") {
            simd_lanes_need(e, t, lane.integer(), "integer (mask)");
            simd_arity(e, 0, "no arguments");
        } else if (op == "select") {
            // D897 / D908: `mask.select(a, b)` picks a's lane where the mask lane's sign bit is
            // set, else b's; a and b are one Simd type with N lanes of the mask's width.
            simd_lanes_need(e, t, lane.integer(), "integer (mask)");
            simd_arity(e, 2, "two Simd arguments of one type");
            expression(e->args[1]);
            dereference(e->args[1]);
            produced = e->args[1]->type;
            if (!produced.simd() || produced.length != t.length ||
                produced.element->bits() != lane.bits()) {
                s.fail("E0102",
                       "select on a `" + display_type(t) + "` mask needs Simd operands of " +
                           std::to_string(t.length) + " lanes of " + std::to_string(lane.bits()) +
                           " bits, found `" + display_type(produced) + "`",
                       e->args[1]->span);
            }
            expression(e->args[2], produced);
            dereference(e->args[2]);
        } else if (op == "shuffle") {
            simd_shuffle(e, t, produced);
        }
        e->kind = Expr::PointerMethod;
        e->type = produced;
        e->cast_type = t;
        e->is_place = false;
        e->text = "simd." + op;
        return true;
    }
    // `a.shuffle([i0, ..])` / `a.shuffle(b, [i0, ..])` (spec SIMD rule 4): a constant index
    // array of M = 1..64 entries, each < N (one input) or < 2N (lanes of a, then b), else
    // E0852. The two-input form keeps b; the one-input form passes a twice (lowering). The
    // indices land in the array literal's constants; `shuffled` becomes `Simd<T, M>`.
    void simd_shuffle(E& e, const Type& t, Type& shuffled) {
        if (e->args.size() != 2 && e->args.size() != 3) {
            s.fail("E0102", "shuffle takes `[indices]` or `other, [indices]`", e->span);
        }
        const bool pair = e->args.size() == 3;
        if (pair) {
            expression(e->args[1], t);
            dereference(e->args[1]);
        }
        auto& indices = e->args.back();
        if (indices->kind != Expr::ArrayLiteral || indices->args.empty() ||
            indices->args.size() > 64) {
            s.fail("E0852",
                   "shuffle indices must be an array literal of 1 to 64 constant lane numbers",
                   indices->span);
        }
        const uint64_t limit = pair ? 2 * t.length : t.length;
        for (auto& index : indices->args) {
            expression(index, Type{"usize"});
            if (!index->constant || *index->constant < 0 ||
                *index->constant >= static_cast<Wide>(limit)) {
                s.fail("E0852",
                       index->constant
                           ? "shuffle index " +
                                 std::to_string(static_cast<uint64_t>(*index->constant)) +
                                 " is outside lanes 0.." + std::to_string(limit - 1)
                           : std::string("shuffle index must be a constant lane number"),
                       index->span);
            }
        }
        indices->type = Type::array(Type{"usize"}, indices->args.size());
        shuffled = Type::simd_of(*t.element, indices->args.size());
    }
    // `T.from_le_bytes([1, 2, 3, 4])` with constant bytes: the folded T (little-endian targets
    // only, so `ne` = `le`); nothing when a byte is not constant.
    static std::optional<Wide> fold_int_bytes(std::string_view op, const Expr& bytes,
                                              const Type& t) {
        using Bits = unsigned _BitInt(256);
        const int w = t.bits();
        if (w <= 0 || bytes.args.size() != static_cast<size_t>(w / 8)) {
            return std::nullopt;
        }
        Bits r = 0;
        const bool big = op == "from_be_bytes";
        for (size_t i = 0; i < bytes.args.size(); ++i) {
            const auto& b = bytes.args[big ? bytes.args.size() - 1 - i : i];
            if (!b || !b->constant) {
                return std::nullopt;
            }
            r |= (static_cast<Bits>(*b->constant) & 0xff) << (8 * i);
        }
        return t.signed_int() && ((r >> (w - 1)) & 1) ? static_cast<Wide>(r) - (Wide{1} << w)
                                                      : static_cast<Wide>(r);
    }
    // H3.1c (D-C63): `a == b` / `a != b` on one distinct D compare the representations (both
    // operands wrapped in "distinct_repr", the T compare lowers as usual); any other operator
    // is refused: D inherits no arithmetic or ordering.
    void distinct_compare(E& e, const Structure& d, const Type& type) {
        // A borrowed operand (`a: &D`, `a == b`) compares its pointee, as operator_call does.
        for (auto& arg : e->args) {
            if (const auto given = hint(arg); given && given->reference()) {
                expression(arg);
                dereference(arg);
                coerce(arg, type);
            } else {
                expression(arg, type);
            }
        }
        const auto& op = e->text;
        // Walk a distinct-of-distinct chain (`distinct Key: Id; distinct Id: u64`) down to the base
        // representation: one "distinct_repr" per link, so the T compare lowers as usual.
        std::vector<Type> chain;
        std::set<std::string> seen{d.name};
        chain.push_back(d.fields[0].type);
        while (const auto* link = distinct_structure(program, chain.back())) {
            if (!seen.insert(link->name).second) {
                break; // a cycle is the recursive by-value E0102's to report
            }
            chain.push_back(link->fields[0].type);
        }
        const Type& repr = chain.back();
        // R6a.7 slice 3 (spec 14): a c enum also takes `&` / `|` / `^` within itself (flags);
        // the T operation is wrapped back into E below.
        const bool bitwise = d.c_enum && (op == "&" || op == "|" || op == "^");
        if (op != "==" && op != "!=" && !bitwise) {
            s.fail("E0102",
                   "operator '" + op + "' is not defined on distinct type '" + d.name +
                       "' (only == / != come from its representation; use .repr())",
                   e->span);
        }
        if (!repr.numeric() && !repr.character() && !repr.pointer() && repr.name != "bool") {
            s.fail("E0102",
                   "'" + op + "' on distinct type '" + d.name + "' needs it on " +
                       display_type(repr),
                   e->span);
        }
        for (auto& arg : e->args) {
            for (const Type& link : chain) {
                auto wrapped = std::make_unique<Expr>();
                wrapped->kind = Expr::PointerMethod;
                wrapped->text = "distinct_repr";
                wrapped->span = arg->span;
                wrapped->type = link;
                wrapped->args.push_back(std::move(arg));
                arg = std::move(wrapped);
            }
        }
        e->type = Type{"bool"};
        if (bitwise) {
            e->type = repr;
            auto wrapped = std::make_unique<Expr>();
            wrapped->kind = Expr::PointerMethod;
            wrapped->text = "distinct_repr";
            wrapped->span = e->span;
            wrapped->type = type;
            wrapped->args.push_back(std::move(e));
            e = std::move(wrapped);
        }
    }
    // H2.2c (D573, D574, D660): `Slice.from_raw_parts([anchor,] p, len)` /
    // `SliceMut.from_raw_parts_mut([anchor,] p, len)`, unsafe. Rewritten to Expr::PointerMethod
    // (text = the method name, args as written). The view borrows the anchor reference when
    // given, else the pointer's own place (scoped like `&p`), so it never outlives either.
    // DF.3c (D772): `SliceMut.from_raw_parts_split(anchor, p, len)` is the split anchor: the
    // view holds the anchor's own loans (no new reborrow, anchor not moved), so several views
    // cut from one named `&mut` anchor are siblings that never conflict with each other; the
    // caller promises they are disjoint (the unsafe obligation).
    void raw_view(E& e) {
        const bool split = e->text == "SliceMut.from_raw_parts_split";
        const bool mut = split || e->text == "SliceMut.from_raw_parts_mut";
        const std::string spelled = e->text;
        if (split && e->args.size() != 3) {
            s.fail("E0102", "SliceMut.from_raw_parts_split takes (anchor, pointer, length)",
                   e->span);
        }
        if (split && e->args[0]->kind != Expr::Name) {
            s.fail("E0102",
                   "a split anchor must be a named `&mut` reference or view (a local or "
                   "parameter), not an expression (D772)",
                   e->args[0]->span);
        }
        if (unsafe_depth == 0) {
            s.fail("E0830",
                   "'" + spelled +
                       "' requires an `unsafe { }` block (p must be non-null, aligned and point "
                       "to len initialized values in one allocation" +
                       (mut ? std::string(", not aliased while the view lives") : "") + ")",
                   e->span);
        }
        if (e->args.size() != 2 && e->args.size() != 3) {
            s.fail("E0102", spelled + " takes ([anchor,] pointer, length)", e->span);
        }
        const bool anchored = e->args.size() == 3;
        if (anchored) {
            expression(e->args[0]);
            const auto& anchor = e->args[0]->type;
            if (mut ? anchor.form != Type::MutableReference : !anchor.reference()) {
                s.fail("E0102",
                       spelled + "'s anchor must be " +
                           (mut ? "a `&mut` reference" : "a reference") +
                           " the view borrows from (D574)",
                       e->args[0]->span);
            }
        }
        auto& pointer = e->args[anchored ? 1 : 0];
        expression(pointer);
        if (!pointer->type.pointer()) {
            s.fail("E0102", spelled + " takes a raw pointer to the first element", pointer->span);
        }
        if (mut && pointer->type.form != Type::Pointer) {
            s.fail("E0102", spelled + " needs a `T*`, not `const T*`", pointer->span);
        }
        const Type element = *pointer->type.element;
        if (element == Type{"void"}) {
            s.fail("E0102", spelled + " needs a sized pointee; cast `void*` with cast<u8>() first",
                   pointer->span);
        }
        if (!anchored && !pointer->is_place) {
            s.fail("E0902",
                   "a view without an anchor borrows its pointer; bind the pointer to a local "
                   "first or pass an anchor (D574)",
                   pointer->span);
        }
        expression(e->args[anchored ? 2 : 1], Type{"usize"});
        e->kind = Expr::PointerMethod;
        e->text = split ? "from_raw_parts_split" : mut ? "from_raw_parts_mut" : "from_raw_parts";
        e->type = Type::compose(mut ? Type::MutableReference : Type::SharedReference,
                                Type::array(element, Type::unsized));
        e->is_place = false;
    }
    // D869: an instance of a struct / enum declared `<linear T>` is Linear when T's argument
    // is, whether or not a field holds a T by value: the declaration says the type may own a T
    // (a `T*` field owning a heap T: `thread::JoinHandle<R>`).
    template <typename Declaration>
    bool linear_argument(const Declaration& instance, std::unordered_set<std::string>& seen) const {
        if (!instance.instance_of) {
            return false;
        }
        const auto& declared = instance.instance_of->generics;
        for (size_t i = 0; i < declared.size() && i < instance.instance_args.size(); ++i) {
            if (declared[i].linear && holds_linear(instance.instance_args[i], seen)) {
                return true;
            }
        }
        return false;
    }
    // D584 / D659: whether a value of `t` owns a Linear value: a `<linear T>` parameter, or an
    // aggregate (array, optional, result, `own`, struct field, enum payload) holding one, or
    // an instance whose `<linear T>` argument holds one (D869). Pointers and references never
    // own their referent. `seen` stops recursive instances.
    // DF.4a (spec 9 Linear): E0208 for a linear value that would end without a move.
    void fail_unconsumed(const Type& type, std::string_view what, Span span) {
        std::string message(what);
        message += linear_hint_text(program, type);
        s.fail("E0208", message, span);
    }
    // R4-4 (spec 6 destructuring): the pattern of a destructuring `let` against its value.
    // Field privacy is checked by the `move $dN.f` bindings that follow.
    void check_destructure(Stmt& st) {
        const auto& pattern = *st.destructure;
        const auto found =
            st.type.form == Type::Named && st.type.traits && !st.type.traits->enumeration
                ? program.structures->find(st.type.name)
                : program.structures->end();
        if (found == program.structures->end()) {
            std::string message = "a destructuring `let` needs a struct value, found ";
            message += display_type(st.type);
            s.fail("E0102", message, st.expr->span);
        }
        const Structure& structure = *found->second;
        std::string_view written = pattern.type.name.str();
        if (const auto cut = written.find_last_of(":."); cut != std::string_view::npos) {
            written.remove_prefix(cut + 1);
        }
        bool same = written == structure.name;
        if (same && pattern.type.args) {
            same = resolve_local(pattern.type, st.span).name == st.type.name;
        }
        if (!same) {
            std::string message = "this pattern destructures '";
            message += pattern.type.name.str();
            message += "', but the value is ";
            message += display_type(st.type);
            s.fail("E0102", message, st.span);
        }
        const bool foreign = structure.module_name != module.name;
        // Argument-linear instances (`Tag<Txn>` of a `<linear T>` parameter, D869) count as linear
        // too: `..` in a foreign module would otherwise end them silently.
        if (foreign && (structure.linear || st.type.traits->linear_root)) {
            fail_unconsumed(st.type,
                            "a linear struct can be destructured only in its defining module",
                            st.span);
        }
        if (foreign && structure.has_destructor()) {
            std::string message = "destructuring '";
            message += structure.name;
            message += "' would skip its destructor; only its defining module may (move the "
                       "whole value instead)";
            s.fail("E0206", message, st.span);
        }
        std::vector<bool> listed(structure.fields.size(), false);
        for (size_t i = 0; i < pattern.fields.size(); ++i) {
            const auto field = std::ranges::find_if(
                structure.fields, [&](const Field& f) { return f.name == pattern.fields[i]; });
            if (field == structure.fields.end()) {
                std::string message = "struct '";
                message += structure.name;
                message += "' has no field '";
                message += pattern.fields[i];
                message += '\'';
                s.fail("E0102", message, pattern.spans[i]);
            }
            const auto index = static_cast<size_t>(field - structure.fields.begin());
            if (listed[index]) {
                std::string message = "field '";
                message += pattern.fields[i];
                message += "' is listed twice";
                s.fail("E0102", message, pattern.spans[i]);
            }
            listed[index] = true;
        }
        for (size_t i = 0; i < structure.fields.size(); ++i) {
            if (listed[i]) {
                continue;
            }
            const auto& field = structure.fields[i];
            if (!pattern.rest) {
                std::string message = "the pattern does not list field '";
                message += field.name;
                message += "' of '";
                message += structure.name;
                message += "'; bind it or end the pattern with `..`";
                s.fail("E0102", message, st.span);
            }
            if (field.type.contains_linear()) {
                std::string message = "`..` cannot drop the linear field '";
                message += field.name;
                message += "'; bind it and consume it";
                s.fail("E0208", message, st.span);
            }
            if (field.type.contains_result()) {
                std::string message = "`..` cannot drop the field '";
                message += field.name;
                message += "' holding a result; bind it and handle it";
                s.fail("E0301", message, st.span);
            }
        }
    }
    bool holds_linear(const Type& t, std::unordered_set<std::string>& seen) const {
        if (t.pointer() || t.reference()) {
            return false;
        }
        if (t.contains_linear()) {
            return true; // DF.4a: a `linear struct` value (or one holding it)
        }
        if (t.form == Type::Parameter) {
            if (program.type_parameters) {
                for (const auto& parameter : *program.type_parameters) {
                    if (parameter.linear_bound && parameter.type == t) {
                        return true;
                    }
                }
            }
            return false;
        }
        if ((t.element && holds_linear(*t.element, seen)) ||
            (t.error && holds_linear(*t.error, seen))) {
            return true;
        }
        // D589: Uninit<Linear> is not Linear (the obligation returns at assume_init).
        if (t.form != Type::Named || !t.traits || !t.traits->parametric || t.traits->never_drops ||
            !seen.insert(t.name.str()).second) {
            return false;
        }
        if (auto structure = program.structures->find(t.name);
            structure != program.structures->end()) {
            if (linear_argument(*structure->second, seen)) {
                return true;
            }
            for (const auto& field : structure->second->fields) {
                if (holds_linear(field.type, seen)) {
                    return true;
                }
            }
        }
        if (auto enumeration = program.enumerations->find(t.name);
            enumeration != program.enumerations->end()) {
            if (linear_argument(*enumeration->second, seen)) {
                return true;
            }
            for (const auto& variant : enumeration->second->variants) {
                for (const auto& field : variant.fields) {
                    if (holds_linear(field.type, seen)) {
                        return true;
                    }
                }
            }
        }
        return false;
    }
    // D666 / D668: one layout walker (laid_out), the IrTypes kept for the folded answers.
    lowering::IrTypes layout_types;
    std::optional<lowering::IrType> layout_type(const Type& t, std::set<std::string>& open) {
        return laid_out(layout_types, program, t, open);
    }
    // `memory::size_of<T>()` / `memory::align_of<T>()` (spec section 13 Static assertions and
    // layout queries): a usize constant when `T` is laid out here, else (a generic `T`) the
    // PointerMethod lowering answers per instance (cast_type = T). No unsafe needed.
    void layout_query(E& e, const std::string& name) {
        const std::string spelled = "memory::" + name;
        if (!e->args.empty()) {
            s.fail("E0102", spelled + "<T>() takes no arguments", e->span);
        }
        if (!e->type_args || e->type_args->size() != 1 || (*e->type_args)[0].value) {
            s.fail("E0102", spelled + " takes one type argument: " + spelled + "<T>()", e->span);
        }
        const Type t = resolve_local((*e->type_args)[0].type, (*e->type_args)[0].span);
        if (t == Type{"void"} || (t.form == Type::Array && t.length == Type::unsized)) {
            s.fail("E0102", spelled + " needs a sized type; `" + display_type(t) + "` has no size",
                   e->span);
        }
        e->kind = Expr::PointerMethod;
        e->text = name;
        e->type = Type{"usize"};
        e->cast_type = t;
        e->type_args.reset();
        e->is_place = false;
        e->layout_query = true;
        std::set<std::string> open;
        if (auto laid = layout_type(t, open)) {
            e->constant = Wide(name == "size_of" ? layout_types.alloc_size(*laid)
                                                 : layout_types.alignment(*laid));
        }
    }
    // c-static-assert-ed4: each `.f` of a checked offset_of path links to its field
    // declaration (go-to-def / hover / references), like `x.f` (index_member); offset_path
    // already proved every step a visible struct field.
    void index_offset_path(const Expr& path, Type at) {
        if (!program.resolutions) {
            return;
        }
        std::vector<const Expr*> steps;
        for (const Expr* step = &path; step;
             step = step->kind == Expr::Member ? step->args[0].get() : nullptr) {
            steps.push_back(step);
        }
        std::reverse(steps.begin(), steps.end());
        for (const Expr* step : steps) {
            const auto found = program.structures->find(at.name);
            if (at.form != Type::Named || found == program.structures->end()) {
                return;
            }
            const auto& structure = *found->second;
            const auto name = step->kind == Expr::Member ? step->text : step->text.substr(1);
            const auto field = std::find_if(structure.fields.begin(), structure.fields.end(),
                                            [&](const Field& f) { return f.name == name; });
            if (field == structure.fields.end()) {
                return;
            }
            const auto use = member_after(
                s.text, step->kind == Expr::Member ? step->args[0]->span.end : step->span.start);
            if (const auto* owner = unit_named(structure.module_name)) {
                index_link(use, describe(*owner, structure, *field));
            }
            at = field->type;
        }
    }
    // `memory::offset_of<T>(.field.path)`: a usize constant (offset_path, D669).
    void offset_query(E& e) {
        if (!e->type_args || e->type_args->size() != 1 || (*e->type_args)[0].value) {
            s.fail("E0102", "memory::offset_of takes one type argument: memory::offset_of<T>(.f)",
                   e->span);
        }
        if (e->args.size() != 1) {
            s.fail("E0834", "memory::offset_of<T>(.field.path) takes one field path", e->span);
        }
        const Type root = resolve_local((*e->type_args)[0].type, (*e->type_args)[0].span);
        const uint64_t offset = offset_path(program, unit, root, *e);
        index_offset_path(*e->args[0], root);
        e->kind = Expr::Integer;
        e->literal = Expr::Literal::Number;
        e->text = std::to_string(offset);
        e->type = Type{"usize"};
        e->constant = Wide(offset);
        e->args.clear();
        e->type_args.reset();
        e->is_place = false;
        e->layout_query = true;
    }
    // `static_assert(condition, "message");` (spec section 13): a section 5 constant bool;
    // false or not constant = E0835 with the message. A block statement becomes the constant
    // `true` (no code); a module item is checked after the bodies' signatures resolve.
    // keep_operands: the checked condition stays so the LSP can hover the folded layout queries
    // inside it (c-static-assert-ed3 module items, c-raw-mem-ed4 block statements).
    // L3 (D638): `assert(cond)` / `assert(cond, "message")`, a builtin on in every profile:
    // false panics P0009 at the call with the message and the condition's source text. Becomes
    // Expr::PointerMethod "assert" (args = the condition); link_name carries the whole panic
    // text, fixed at compile time (a lazy `$"..."` message waits, hardening-debt L3).
    void assertion(E& e) {
        if (e->args.empty() || e->args.size() > 2 ||
            (e->args.size() == 2 &&
             (e->args[1]->literal != Expr::Literal::Text || e->args[1]->kind != Expr::Integer))) {
            s.fail("E0102", "assert takes a condition and an optional string literal message",
                   e->span);
        }
        expression(e->args[0], Type{"bool"});
        const auto& span = e->args[0]->span;
        std::string condition = s.text.substr(span.start, span.end - span.start);
        for (auto& c : condition) {
            c = c == '\n' || c == '\r' || c == '\t' ? ' ' : c;
        }
        std::string text = "P0009: assertion failed: ";
        text += e->args.size() == 2 ? e->args[1]->text + " (" + condition + ")" : condition;
        e->args.resize(1);
        e->kind = Expr::PointerMethod;
        e->text = "assert";
        e->link_name = std::move(text);
        e->type = Type{"void"};
        e->is_place = false;
    }
    void static_assertion(E& e, bool keep_operands = false) {
        if (e->args.size() != 2 || e->args[1]->literal != Expr::Literal::Text ||
            e->args[1]->kind != Expr::Integer) {
            s.fail("E0102", "static_assert takes a condition and a string literal message",
                   e->span);
        }
        expression(e->args[0], Type{"bool"});
        const std::string& message = e->args[1]->text;
        if (!e->args[0]->constant) {
            s.fail("E0835", "static_assert condition is not a constant: " + message,
                   e->args[0]->span);
        }
        if (*e->args[0]->constant == 0) {
            s.fail("E0835", "static_assert failed: " + message, e->args[0]->span);
        }
        e->kind = Expr::Boolean;
        e->text = "true";
        if (!keep_operands) {
            e->args.clear();
        }
        e->type = Type{"bool"};
        e->constant = Wide(1);
        e->is_place = false;
    }
    // H2.3b (spec section 15 Raw memory rules 3 / 4 / 7): the byte-level operations, rewritten
    // to Expr::PointerMethod (text = the name, cast_type = the target / element type).
    // `bitcast<U>(v)` / `zeroed<T>()` / `bytes_of[_mut](&v)` / `read_from<T>(bytes, offset)`
    // are safe for Plain types only (E0832); `transmute<U>(v)` is unsafe (E0830) for any type.
    // A size mismatch is E0831; a generic side cannot be sized here, so it is E0831 too (D674).
    static bool byte_operation_name(std::string_view name) {
        static constexpr std::array<std::string_view, 6> names{
            "bitcast", "transmute", "bytes_of", "bytes_of_mut", "zeroed", "read_from"};
        return std::find(names.begin(), names.end(), name) != names.end();
    }
    void byte_operation(E& e, const std::string& name) {
        const std::string spelled = "memory::" + name;
        const bool cast = name == "bitcast" || name == "transmute";
        const bool view = name == "bytes_of" || name == "bytes_of_mut";
        if (name == "transmute" && unsafe_depth == 0) {
            s.fail("E0830",
                   "'memory::transmute' requires an `unsafe { }` block (the bytes must be a "
                   "valid value of the target type); use memory::bitcast for Plain types",
                   e->span);
        }
        const size_t want = name == "zeroed" ? 0 : name == "read_from" ? 2 : 1;
        if (e->args.size() != want) {
            s.fail("E0102",
                   spelled + " takes " +
                       (want == 0   ? std::string("no arguments")
                        : want == 1 ? std::string("one argument")
                                    : std::string("two arguments: (bytes, offset)")),
                   e->span);
        }
        std::optional<Type> target;
        if (e->type_args) {
            if (e->type_args->size() != 1 || (*e->type_args)[0].value) {
                s.fail("E0102", spelled + " takes one type argument", e->span);
            }
            target = resolve_local((*e->type_args)[0].type, (*e->type_args)[0].span);
        } else if (!view) {
            s.fail("E0102", spelled + " needs its type argument: " + spelled + "<T>(..)", e->span);
        }
        const auto not_plain = [&](const Type& t, Span span) {
            s.fail("E0832",
                   spelled +
                       " needs a Plain type (every bit pattern valid: integers, floats, "
                       "arrays and padding-free structs of them); `" +
                       display_type(t) + "` is not Plain" + plain_failure_tail(program, t),
                   span);
        };
        const auto sized = [&](const Type& t) -> std::optional<uint64_t> {
            std::set<std::string> open;
            if (auto laid = layout_type(t, open)) {
                return layout_types.alloc_size(*laid);
            }
            return std::nullopt;
        };
        Type produced{"void"};
        if (cast) {
            if (target && *target == Type{"void"}) {
                s.fail("E0102", spelled + " needs a sized target type", e->span);
            }
            expression(e->args[0]);
            const Type& from = e->args[0]->type;
            if (name == "bitcast") {
                if (!plain_type(program, from)) {
                    not_plain(from, e->args[0]->span);
                }
                if (!plain_type(program, *target)) {
                    not_plain(*target, e->span);
                }
            }
            const auto a = sized(from), b = sized(*target);
            if (!a || !b || *a != *b) {
                s.fail("E0831",
                       spelled + " needs equal sizes: `" + display_type(from) + "` is " +
                           (a ? std::to_string(*a) + " bytes" : std::string("not sized here")) +
                           ", `" + display_type(*target) + "` is " +
                           (b ? std::to_string(*b) + " bytes" : std::string("not sized here")),
                       e->span);
            }
            produced = *target;
        } else if (view) {
            const bool mut = name == "bytes_of_mut";
            expression(e->args[0]);
            const Type& reference = e->args[0]->type;
            if (mut ? reference.form != Type::MutableReference : !reference.reference()) {
                s.fail("E0102",
                       spelled + " takes " + (mut ? "a `&mut` reference" : "a reference") + ": " +
                           spelled + (mut ? "(&mut v)" : "(&v)"),
                       e->args[0]->span);
            }
            const Type& pointee = *reference.element;
            if (target && *target != pointee) {
                s.fail("E0102",
                       spelled + "<" + display_type(*target) + "> takes a reference to `" +
                           display_type(*target) + "`",
                       e->args[0]->span);
            }
            if (!plain_type(program, pointee)) {
                not_plain(pointee, e->args[0]->span);
            }
            target = pointee;
            produced = Type::compose(mut ? Type::MutableReference : Type::SharedReference,
                                     Type::array(Type{"u8"}, Type::unsized));
        } else {
            if (!plain_type(program, *target)) {
                not_plain(*target, e->span);
            }
            if (name == "read_from") {
                expression(e->args[0], Type::compose(Type::SharedReference,
                                                     Type::array(Type{"u8"}, Type::unsized)));
                expression(e->args[1], Type{"usize"});
            }
            produced = *target;
        }
        e->kind = Expr::PointerMethod;
        e->text = name;
        e->type = produced;
        e->cast_type = *target;
        e->type_args.reset();
        e->is_place = false;
    }
    // H2.2a slice 2 + H2.2b: the compiler-provided `std::memory` functions (raw-memory.md
    // Unsafe operations rows 5 / 6, Provenance lowering). Rewritten to Expr::PointerMethod
    // (text = the function name, args as written); false for any other call.
    // SA.6 slice 3 (D-C296): calls bind by the `@runtime::builtin` declaration (std::memory::core
    // declares them bodiless; the facade re-exports them), not by a name list.
    static bool declares_builtin(const Module& owner, const std::string& name) {
        return std::ranges::any_of(owner.functions,
                                   [&](const Function& f) { return f.builtin && f.name == name; });
    }
    std::optional<std::string> memory_intrinsic_name(const std::string& text) {
        // H2.3c: `uninit_value<T>()` = a T with no store (Uninit.new's body); std::memory only.
        // GE.1b: std::memory's own bodies name its operations unqualified (`forget(..)`).
        if (text.find('.') == std::string::npos && declares_builtin(module, text)) {
            return text;
        }
        // An import binds by the declaration it names (`import std::memory::size_of;`), exactly
        // like the qualified spelling; a local of that name shadows it.
        if (local_root(text)) {
            return std::nullopt;
        }
        const auto selected = module_member(program, unit, text);
        if (!selected || !declares_builtin(*selected->first, selected->second)) {
            return std::nullopt;
        }
        return selected->second;
    }
    // R5.1b (r5-alloc-collections.md): the raw allocation trio. `alloc(size, align): u8*?`
    // is safe (None on failure); `free(p, size, align)` / `realloc(p, old, align,
    // new): u8*?` are unsafe (p must come from this trio with the same size + align). A
    // constant align that is not a power of two is E0844; a runtime one panics P0010.
    void raw_allocation(E& e, const std::string& name) {
        const std::string spelled = "memory::" + name;
        if (name != "alloc" && unsafe_depth == 0) {
            s.fail("E0830",
                   "'" + spelled +
                       "' requires an `unsafe { }` block (the pointer must come from "
                       "memory::alloc / realloc with the same size and align)",
                   e->span);
        }
        if (e->type_args) {
            s.fail("E0102", spelled + " takes no type arguments", e->span);
        }
        const size_t want = name == "alloc" ? 2 : name == "free" ? 3 : 4;
        if (e->args.size() != want) {
            s.fail("E0102", spelled + " takes " + std::to_string(want) + " arguments", e->span);
        }
        const auto byte_pointer = Type::compose(Type::Pointer, Type{"u8"});
        size_t align_at = 1;
        if (name != "alloc") {
            expression(e->args[0], byte_pointer);
            align_at = 2;
        }
        for (size_t i = name == "alloc" ? 0 : 1; i < want; ++i) {
            expression(e->args[i], Type{"usize"});
        }
        if (const auto& align = e->args[align_at]->constant) {
            const Wide value = *align;
            if (value <= 0 || (value & (value - 1)) != 0) {
                s.fail("E0844", spelled + " alignment must be a power of two (1, 2, 4, ..)",
                       e->args[align_at]->span);
            }
        }
        e->kind = Expr::PointerMethod;
        e->text = name;
        e->type = name == "free" ? Type{"void"} : Type::compose(Type::Optional, byte_pointer);
        e->is_place = false;
    }
    bool memory_intrinsic(E& e) {
        const auto found = memory_intrinsic_name(e->text);
        if (!found) {
            return false;
        }
        const std::string& name = *found;
        if (name == "size_of" || name == "align_of") {
            layout_query(e, name);
            return true;
        }
        if (name == "offset_of") {
            offset_query(e);
            return true;
        }
        if (byte_operation_name(name)) {
            byte_operation(e, name);
            return true;
        }
        if (name == "uninit_value") {
            if (!e->args.empty() || !e->type_args || e->type_args->size() != 1 ||
                (*e->type_args)[0].value) {
                s.fail("E0102", "uninit_value<T>() takes one type argument", e->span);
            }
            e->kind = Expr::PointerMethod;
            e->type = resolve_local((*e->type_args)[0].type, (*e->type_args)[0].span);
            e->cast_type = e->type;
            e->type_args.reset();
            e->is_place = false;
            return true;
        }
        if (name == "alloc" || name == "free" || name == "realloc") {
            raw_allocation(e, name);
            return true;
        }
        const bool maker = name == "with_exposed_provenance" || name == "without_provenance";
        const std::string spelled = "memory::" + name;
        if (name != "forget" && unsafe_depth == 0) {
            s.fail("E0830",
                   "'" + spelled + "' requires an `unsafe { }` block (" +
                       (maker ? "the address must belong to an exposed allocation or "
                                "non-Crux memory"
                              : "both ranges must be live and aligned for count elements") +
                       ")",
                   e->span);
        }
        const size_t want = maker || name == "forget" ? 1 : 3;
        if (e->args.size() != want) {
            s.fail("E0102",
                   spelled + (want == 1 ? " takes one argument" : " takes three arguments"),
                   e->span);
        }
        std::optional<Type> element;
        if (e->type_args) {
            if (e->type_args->size() != 1 || (*e->type_args)[0].value) {
                s.fail("E0102", spelled + " takes one type argument", e->span);
            }
            element = resolve_local((*e->type_args)[0].type, (*e->type_args)[0].span);
        } else if (maker) {
            s.fail("E0102", spelled + " needs the pointee type: " + spelled + "<T>(address)",
                   e->span);
        }
        Type call_type{"void"};
        if (maker) {
            expression(e->args[0], Type{"usize"});
            call_type = Type::compose(Type::Pointer, *element);
        } else if (name == "forget") {
            if (element) {
                expression(e->args[0], *element);
            } else {
                expression(e->args[0]);
            }
            // D584: a Linear value ends only through its consuming API, never a safe leak.
            // D659: checked on the value's whole type, so wrapping it does not hide it.
            std::unordered_set<std::string> seen;
            if (holds_linear(e->args[0]->type, seen)) {
                s.fail("E0102",
                       "memory::forget cannot end a Linear value (or one holding a Linear "
                       "value); use its consuming API (D584)",
                       e->span);
            }
        } else {
            // copy(src: const T*, dst: T*, count) / set_bytes(dst: T*, value: u8, count).
            const bool fill = name == "set_bytes";
            if (element) {
                expression(e->args[0],
                           Type::compose(fill ? Type::Pointer : Type::ConstPointer, *element));
            } else {
                expression(e->args[0]);
                if (!e->args[0]->type.pointer()) {
                    s.fail("E0102", spelled + " takes a pointer first", e->args[0]->span);
                }
                element = *e->args[0]->type.element;
            }
            if (fill && e->args[0]->type.form != Type::Pointer) {
                s.fail("E0102", "memory::set_bytes writes; it needs a `T*`, not `const T*`",
                       e->args[0]->span);
            }
            if (*element == Type{"void"}) {
                s.fail("E0102",
                       spelled + " needs a sized pointee; cast `void*` with cast<u8>() first",
                       e->span);
            }
            if (fill) {
                expression(e->args[1], Type{"u8"});
            } else {
                expression(e->args[1], Type::compose(Type::Pointer, *element));
            }
            expression(e->args[2], Type{"usize"});
        }
        e->kind = Expr::PointerMethod;
        e->text = name;
        e->type = call_type;
        e->type_args.reset();
        e->is_place = false;
        return true;
    }
    // Set while generic_call infers from an argument's hint: a nested generic call's own
    // parameters then hint nothing (see hint()).
    bool infer_hint = false;
    // Unsized `T[]` places exist only as the base of an index, length, slice or borrow.
    bool allow_unsized = false;
    void array_base(E& e) {
        allow_unsized = true;
        expression(e);
        allow_unsized = false;
        if (e->type.pointer()) {
            pointer_operator(e->span);
        }
        array_place(e);
    }
    // Spec 15 Raw memory rule 10: no pointer operators (`p + n`, `p[i]`); one spelling.
    [[noreturn]] void pointer_operator(Span span) {
        s.fail("E0830",
               "raw pointers have no operators; note: use `p.add(n)` (unsafe) to offset and "
               "`*p` in `unsafe { }` to access",
               span);
    }
    // `base.slice(start, end)`. A view operand keeps its mutability unless a Slice is expected
    // (shared reborrow); an array place gives a Slice unless a SliceMut is expected and the place
    // is mutable. Statically bad ranges on fixed arrays are E0501, others panic at run time.
    // L1 (D632): `xs[a..b]` (args base, start [, end]; no end = the length). `access`: -1 =
    // from the expected type, 0 = `&xs[..]` (shared), 1 = `&mut xs[..]` (exclusive).
    void subslice(E& e, const std::optional<Type>& expected, int access = -1) {
        allow_unsized = true;
        expression(e->args[0]);
        allow_unsized = false;
        if (viewed_text(e->args[0]->type)) {
            text_slice(e, access);
            return;
        }
        const Type operand = e->args[0]->type;
        array_place(e->args[0]);
        if (!operand.reference()) {
            refuse_packed_borrow(*e->args[0], "a view (`slice`)");
            if (foreign_root(*e->args[0]) >= 0) {
                // The view is a safe reference to C storage (spec 14): same rule as `&g`.
                s.fail("E0601",
                       "a safe view of C storage cannot be formed; take `&raw` / `&raw mut` in "
                       "an `unsafe { }` block",
                       e->span);
            }
        }
        const Type base = e->args[0]->type;
        bool mutable_view = false;
        if (operand.reference()) {
            mutable_view =
                operand.form == Type::MutableReference &&
                !(expected && expected->slice() && expected->form == Type::SharedReference);
        } else {
            mutable_view = expected && expected->slice() &&
                           expected->form == Type::MutableReference && e->args[0]->mutable_place;
        }
        if (access >= 0) {
            mutable_view = access == 1;
            const bool writable = operand.reference() ? operand.form == Type::MutableReference
                                                      : e->args[0]->mutable_place;
            if (mutable_view && !writable) {
                s.fail("E0104", "an exclusive view requires a mutable place", e->span);
            }
        }
        expression(e->args[1], Type{"usize"});
        if (e->args.size() > 2) {
            expression(e->args[2], Type{"usize"});
        }
        if (base.length != Type::unsized) {
            const auto length = static_cast<Wide>(base.length);
            const auto& start = e->args[1]->constant;
            const WideConstant end =
                e->args.size() > 2 ? e->args[2]->constant : WideConstant{length};
            if ((start && *start > length) || (end && *end > length) ||
                (start && end && *start > *end)) {
                s.fail("E0501", "constant slice range is out of bounds for " + base.name, e->span);
            }
        }
        e->kind = Expr::Subslice;
        e->type = Type::compose(mutable_view ? Type::MutableReference : Type::SharedReference,
                                Type::array(*base.element, Type::unsized));
    }
    static bool viewed_text(const Type& type) {
        const Type* viewed = &type;
        while (viewed->reference() || viewed->form == Type::Owner) {
            viewed = viewed->element.get();
        }
        return viewed->string_view();
    }
    // L1 slice 4 (D632, D-C267): `s[a..b]` on a `StringView` is a `StringView` of bytes
    // `a..b`. Checked as the byte view `s.bytes()[a..b]` (a Cast, as `bytes()` is) cast back to
    // text; the Subslice's `text` "utf8" makes lowering also check that both ends fall on a
    // scalar boundary (else P0006, like an out-of-range bound). Text views are read-only.
    void text_slice(E& e, int access) {
        if (access == 1) {
            s.fail("E0104", "a `StringView` is read-only; `&mut s[a..b]` has no text form",
                   e->span);
        }
        dereference(e->args[0]);
        const Type text = e->args[0]->type;
        auto bytes = std::make_unique<Expr>();
        bytes->kind = Expr::Cast;
        bytes->span = e->args[0]->span;
        bytes->type = Type::compose(Type::SharedReference, Type::array(Type{"u8"}, Type::unsized));
        bytes->args.push_back(std::move(e->args[0]));
        e->args[0] = std::move(bytes);
        dereference_one(e->args[0]);
        expression(e->args[1], Type{"usize"});
        if (e->args.size() > 2) {
            expression(e->args[2], Type{"usize"});
        }
        e->kind = Expr::Subslice;
        e->text = "utf8";
        e->type = Type::compose(Type::SharedReference, Type::array(Type{"u8"}, Type::unsized));
        auto back = std::make_unique<Expr>();
        back->kind = Expr::Cast;
        back->span = e->span;
        back->type = text;
        back->args.push_back(std::move(e));
        e = std::move(back);
    }
    // R5.8a (variadics.md D615-D617, D-C208): a call to a `params` fn. One trailing argument
    // already a view (`Slice<T>`, or `T` unbound) or written `&arr` / `&[..]` passes through;
    // a bare `T[N]` is refused (a borrow is written, spec 4); otherwise every trailing argument
    // becomes an element of a caller temp array (`&[a, b, ..]`, typed in the Borrow case).
    void params_arguments(E& e, const Function& f) {
        const size_t last = f.parameters.size() - 1;
        const Type& view = f.parameters[last].type;
        const Type& element = *view.element->element;
        if (e->args.size() == f.parameters.size()) {
            auto& arg = e->args[last];
            if (arg->kind == Expr::Borrow && !arg->params_pack) {
                if (arg->args[0]->kind == Expr::ArrayLiteral) {
                    // HX1.4 (L422): the pack is a shared view; a written `&mut [..]` would
                    // silently turn shared, so it is refused.
                    if (arg->text == "&mut") {
                        s.fail("E0102",
                               "a `params` argument list is a shared view; note: write `&[..]`",
                               arg->span);
                    }
                    arg->params_pack = true; // `f(&[a, b])`: the written element form
                    return;
                }
                if (const auto told = hint(arg->args[0]);
                    told && told->form == Type::Array && told->length != Type::unsized) {
                    return; // `f(&arr)` (pass-through wins over a slice element, D616)
                }
            }
            if (const auto told = hint(arg)) {
                if (told->slice() && (!element.slice() || *told == view)) {
                    return; // `f(view)`
                }
                if (told->form == Type::Array && told->length != Type::unsized &&
                    element.form != Type::Array && arg->kind != Expr::ArrayLiteral) {
                    std::string message = "a fixed array is not a `params` view; note: write `&";
                    message += arg->kind == Expr::Name ? arg->text : std::string("arr");
                    message += "` to pass it";
                    s.fail("E0102", message, arg->span);
                }
            }
        }
        auto literal = std::make_unique<Expr>();
        literal->kind = Expr::ArrayLiteral;
        literal->span = last < e->args.size()
                            ? Span{e->args[last]->span.start, e->args.back()->span.end}
                            : e->span;
        for (size_t i = last; i < e->args.size(); ++i) {
            literal->args.push_back(std::move(e->args[i]));
        }
        e->args.resize(last);
        auto pack = std::make_unique<Expr>();
        pack->kind = Expr::Borrow;
        pack->text = "&";
        pack->span = literal->span;
        pack->params_pack = true;
        pack->args.push_back(std::move(literal));
        e->args.push_back(std::move(pack));
    }
    // R5.8a (D615, D617, D619): `&[a, b, ..]` of a `params` call. Each element is checked
    // against the view's element type like an array literal element (literal typing, no extra
    // conversions); with no expected element (a generic `T` still unbound) the first element
    // types the rest. The array is a caller temporary that lives for the call; the result is
    // always a `Slice<T>` view of it.
    void params_pack(E& e, const std::optional<Type>& expected) {
        auto& literal = e->args[0];
        std::optional<Type> element;
        if (expected && expected->slice()) {
            element = *expected->element->element;
        }
        for (auto& item : literal->args) {
            expression(item, element);
            if (!element) {
                element = item->type;
            }
        }
        if (!element) {
            s.fail("E0102",
                   "cannot infer the element type of an empty `params` argument list; write the "
                   "type argument explicitly",
                   e->span);
        }
        literal->type = Type::array(*element, literal->args.size());
        auto temporary = std::make_unique<Expr>();
        temporary->kind = Expr::Temporary;
        temporary->span = literal->span;
        temporary->type = literal->type;
        temporary->symbol = fresh_id(temporary->span);
        temporary->is_place = true;
        temporary->args.push_back(std::move(literal));
        e->args[0] = std::move(temporary);
        e->text = "&";
        e->type = Type::compose(Type::SharedReference, Type::array(*element, Type::unsized));
    }
    void array_place(E& e) {
        dereference(e);
        // H7.3: `v[i]` reads / writes lane i of a Simd (spec SIMD rule 2).
        if (e->type.form != Type::Array && !e->type.simd()) {
            s.fail("E0102", "type '" + e->type.name + "' is not an array or slice", e->span);
        }
        if (!e->is_place) {
            auto temporary = std::make_unique<Expr>();
            temporary->kind = Expr::Temporary;
            temporary->span = e->span;
            temporary->type = e->type;
            temporary->symbol = fresh_id(temporary->span);
            temporary->is_place = true;
            temporary->args.push_back(std::move(e));
            e = std::move(temporary);
        }
    }
    // A generic method's result binds only at the checked call (D468): no hint when it
    // mentions the method's parameters.
    // A method of a generic struct (D476) whose only generics are the owner's: the receiver's
    // instance binds them, so `u.as_mut_ptr().cast<U>()` chains (h2-4a-checks).
    std::optional<Type> method_hint(const Function* f, const std::optional<Type>& receiver = {}) {
        if (!f) {
            return {};
        }
        if (!f->generics.empty() && mentions_parameter(f->result)) {
            if (!receiver || !f->owner_generics || f->generics.size() != f->owner_generics ||
                f->parameters.empty()) {
                return {};
            }
            Type pattern = f->parameters[0].type, told = *receiver;
            while (pattern.reference() || pattern.form == Type::Owner) {
                pattern = *pattern.element;
            }
            while (told.reference() || told.form == Type::Owner) {
                told = *told.element;
            }
            Bindings bound(f->generics.size());
            if (!unify(*f, pattern, told, bound) || mentions_unbound(*f, f->result, bound)) {
                return {};
            }
            return substitute(*f, f->result, bound);
        }
        return f->result;
    }
    // R4b b3 (spec 8): the variant of error enum `outer` declared `wraps inner` (exact nominal
    // type), else -1. One step only: a chain (`outer` wraps W, W wraps `inner`) is E0305.
    int wrap_variant(const Type& outer, const Type& inner, Span span) {
        const auto* enumeration = wrapping_enum(outer);
        if (!enumeration) {
            return -1;
        }
        for (size_t v = 0; v < enumeration->variants.size(); ++v) {
            const auto& variant = enumeration->variants[v];
            if (variant.wraps && variant.fields[0].type == inner) {
                return static_cast<int>(v);
            }
        }
        for (const auto& variant : enumeration->variants) {
            const auto* middle = variant.wraps ? wrapping_enum(variant.fields[0].type) : nullptr;
            for (const auto& step : middle ? middle->variants : std::vector<Variant>{}) {
                if (step.wraps && step.fields[0].type == inner) {
                    s.fail("E0305",
                           "wrapping is one step only: `" + display_type(outer) + "." +
                               variant.name + "` wraps " + display_type(variant.fields[0].type) +
                               ", which wraps " + display_type(inner) +
                               "; map the error explicitly (.map_error)",
                           span);
                }
            }
        }
        return -1;
    }
    const Enumeration* wrapping_enum(const Type& type) const {
        if (type.form != Type::Named) {
            return nullptr;
        }
        auto found = program.enumerations->find(type.name);
        return found == program.enumerations->end() ? nullptr : found->second;
    }
    // `return r;` / `=> r` with `r: Result<T, E>` in a `fails Outer` fn whose `Outer` wraps E
    // (D-C211: any such expression, not only calls) = `return ok(try r);` (void T: `try r;
    // return ok();`), so the wrap is the one `try` lowers.
    bool wrap_return(Stmt& st) {
        if (!st.expr || result.form != Type::Result ||
            (st.expr->kind == Expr::Call && (st.expr->text == "ok" || st.expr->text == "err"))) {
            return false;
        }
        const auto given = hint(st.expr);
        if (!given || given->form != Type::Result || *given->element != *result.element ||
            *given->error == *result.error ||
            wrap_variant(*result.error, *given->error, st.expr->span) < 0) {
            return false;
        }
        const auto span = st.expr->span;
        auto attempt = std::make_unique<Expr>();
        attempt->kind = Expr::Try;
        attempt->span = span;
        attempt->args.push_back(std::move(st.expr));
        auto made = std::make_unique<Expr>();
        made->kind = Expr::Call;
        made->text = "ok";
        made->span = span;
        if (result.element->name != "void" || result.element->form != Type::Named) {
            made->args.push_back(std::move(attempt));
            st.expr = std::move(made);
            return false;
        }
        auto first = std::make_unique<Stmt>();
        first->kind = Stmt::Expression;
        first->span = span;
        first->expr = std::move(attempt);
        auto last = std::make_unique<Stmt>();
        last->kind = Stmt::Return;
        last->span = st.span;
        last->expr = std::move(made);
        st.kind = Stmt::Block;
        st.statements.push_back(std::move(first));
        st.statements.push_back(std::move(last));
        return true;
    }
    // R4c c7 (spec 11 Operators): MethodCall nodes made from an operator on a user type, each
    // with the std::ops conformance method the operand types chose.
    std::unordered_map<const Expr*, Function*> operator_methods;
    bool generic_operator = false; // generic_call on an operator's method (`a == b`, generic owner)
    const Interface* ops_interface(std::string_view name) const {
        for (const auto& u : program.units) {
            if (u->module.name != "std.ops") {
                continue;
            }
            for (const auto& i : u->module.interfaces) {
                if (i.name == name) {
                    return &i;
                }
            }
        }
        return nullptr;
    }
    bool user_operand(const Type& t) const {
        // D780: the StringView lang item keeps its built-in text operators (`+` fold, slicing).
        return t.form == Type::Named && !t.string_view() &&
               (program.structures->contains(t.name) || program.enumerations->contains(t.name));
    }
    // A Binary / Unary whose left (only) operand is a user struct / enum becomes a call of its
    // std::ops conformance method (`a * b` -> `Vec3.Mul<f32>.mul(a, b)`): the left type selects
    // the conformances, the right operand's type picks among them. Returns false when the
    // operator stays built in. `!=` = `!a.eq(&b)`.
    // c7 slice 3 (D735): the `fn f32.ops::Mul<V>.mul` members of statements `f32 impl
    // ops::Mul<V>;` visible here (this module, its imports, as impl_method searches): statement
    // methods are not in Program::conformance_methods. The statement's written interface names
    // `interface_name` (qualified or a symbol import; an `as` alias is not followed).
    std::vector<Function*> statement_operator_methods(const Type& left,
                                                      std::string_view interface_name,
                                                      std::string_view method, const E& operand,
                                                      Span span) {
        const bool floating = floating_literal(operand);
        const bool integral = !floating && operand->kind == Expr::Integer &&
                              operand->literal == Expr::Literal::Number;
        std::vector<Module*> homes{&module};
        for (const auto& [alias, index] : unit.imports) {
            homes.push_back(&program.units[index]->module);
        }
        std::vector<Function*> found;
        for (auto* home : homes) {
            for (auto& g : home->functions) {
                // An untyped literal left operand (`2.0 * v`) takes any scalar of its kind.
                const bool fits = g.method_type && (*g.method_type == left ||
                                                    (floating && g.method_type->floating()) ||
                                                    (integral && g.method_type->integer()));
                if (!g.conformance_statement || !fits || g.parameters.size() != 2 ||
                    std::string_view(g.name).substr(g.name.rfind('.') + 1) != method ||
                    *g.conformance_statement >= home->statement_records.size()) {
                    continue;
                }
                const std::string& written =
                    home->statement_records[*g.conformance_statement].interface_type.name;
                const auto dot = written.rfind('.');
                if (std::string_view(written).substr(dot == std::string::npos ? 0 : dot + 1) ==
                        interface_name &&
                    std::ranges::find(found, &g) == found.end()) {
                    // As impl_method: a private statement method of another module is E0111,
                    // a poisoned one silences the call (D201).
                    if (home != &module && !g.public_symbol) {
                        s.fail("E0111",
                               "method '" + g.name + "' is private to module " + home->name, span);
                    }
                    found.push_back(usable(&g));
                }
            }
        }
        return found;
    }
    bool operator_call(E& e, const std::optional<Type>& expected) {
        static const std::map<std::string, std::pair<std::string_view, std::string_view>,
                              std::less<>>
            binary = {{"+", {"Add", "add"}},       {"-", {"Sub", "sub"}},
                      {"*", {"Mul", "mul"}},       {"/", {"Div", "div"}},
                      {"%", {"Rem", "rem"}},       {"&", {"BitAnd", "bitand"}},
                      {"|", {"BitOr", "bitor"}},   {"^", {"BitXor", "bitxor"}},
                      {"<<", {"Shl", "shl"}},      {">>", {"Shr", "shr"}},
                      {"==", {"Eq", "eq"}},        {"!=", {"Eq", "eq"}},
                      {"<", {"Order", "compare"}}, {"<=", {"Order", "compare"}},
                      {">", {"Order", "compare"}}, {">=", {"Order", "compare"}}},
            unary = {{"-", {"Neg", "neg"}}, {"~", {"BitNot", "bitnot"}}};
        const bool is_unary = e->kind == Expr::Unary;
        auto left = hint(e->args[0]);
        // A borrowed operand (`a: &V`, `a == b`) selects the conformances of the pointee;
        // `receiver` re-borrows / copies it out of the reference.
        while (left && left->reference()) {
            left = *left->element;
        }
        // H3.1c (D706): a `distinct D: T` keeps its built-in `==` / `!=` (and refusal of every
        // other operator) through `distinct_compare`; it never dispatches to std::ops.
        // c7 slice 3: a type parameter (`a + b`, a: T) dispatches through its bounds; the
        // instance turns a scalar receiver back into the built-in operator (instances.cpp).
        const bool parameter = left && left->form == Type::Parameter;
        // c7 slice 3: a scalar left operand with a user-type right one (`2.0 * v`) dispatches to
        // the scalar's statement conformance `f32 impl ops::Mul<V>;` (D735).
        if (!left && !is_unary &&
            (floating_literal(e->args[0]) ||
             (e->args[0]->kind == Expr::Integer && e->args[0]->literal == Expr::Literal::Number))) {
            left = Type{floating_literal(e->args[0]) ? "f64" : "i32"}; // an untyped literal
        }
        const std::string_view text = e->text;
        const bool comparison = text == "==" || text == "!=" || text == "<" || text == "<=" ||
                                text == ">" || text == ">="; // Eq / Order take no Rhs
        const bool scalar_left =
            !is_unary && !comparison && left && !parameter && left->form == Type::Named &&
            (left->numeric() || left->name == "bool" || left->character()) && [&] {
                auto right = hint(e->args[1]);
                while (right && right->reference()) {
                    right = *right->element;
                }
                return right && user_operand(*right) && !distinct_structure(program, *right);
            }();
        if (!left || (!parameter && !scalar_left && !user_operand(*left)) ||
            distinct_structure(program, *left)) {
            return false;
        }
        const std::string op = e->text;
        const auto& table = is_unary ? unary : binary;
        const auto entry = table.find(op);
        if (entry == table.end()) {
            s.fail("E0102",
                   "operator '" + op + "' cannot be overloaded (spec 11 Operators); " +
                       display_type(*left) + " has no built-in '" + op + "'",
                   e->span);
        }
        const auto [interface_name, method] = entry->second;
        const Interface* interface = ops_interface(interface_name);
        const auto key = conformance_key(program, *left);
        std::vector<Function*> candidates;
        if (parameter) {
            if (interface && satisfies_interface(program, *left, interface)) {
                candidates.push_back(bound_method(*left, std::string(method), e->span));
            }
        } else if (scalar_left) {
            candidates =
                statement_operator_methods(*left, interface_name, method, e->args[0], e->span);
        } else if (interface) {
            for (auto it = program.conformance_methods.lower_bound({interface, key, "", ""});
                 it != program.conformance_methods.end() && std::get<0>(it->first) == interface &&
                 std::get<1>(it->first) == key;
                 ++it) {
                if (std::get<3>(it->first) == method) {
                    candidates.push_back(it->second.first);
                }
            }
            // R5c.1 slice 3 (D-C294): a conditional conformance answers only the instances
            // meeting its head.
            if (!candidates.empty() && program.conformance_conditions.contains({interface, key}) &&
                !satisfies_interface(program, *left, interface)) {
                std::string message = "operator '";
                message += op;
                message += "' needs ";
                message += display_type(*left);
                message += " to implement ops::";
                message += interface_name;
                message += "; its conformance holds only when the type arguments meet its bounds";
                s.fail("E0414", message, e->span);
            }
        }
        const std::string what = "ops::" + std::string(interface_name);
        if (candidates.empty()) {
            s.fail("E0102",
                   "operator '" + op + "' needs " + display_type(*left) + " to implement " + what +
                       " (spec 11 Operators)",
                   e->span);
        }
        // Spec 11: `Order` requires `Eq` (no interface inheritance, so the pair is checked here,
        // where the comparison needs it; D732).
        const bool ordering = interface_name == "Order";
        if (const Interface* eq = ops_interface("Eq");
            ordering && eq && !satisfies_interface(program, *left, eq)) {
            s.fail("E0102",
                   display_type(*left) + " implements ops::Order but not ops::Eq; Order requires Eq"
                                         " (spec 11 Operators)",
                   e->span);
        }
        Function* chosen = candidates.size() == 1 ? candidates[0] : nullptr;
        if (!chosen) {
            // Several `Mul<A>` conformances: the right operand's type picks one; an untyped
            // literal picks the only integer / floating right operand type.
            auto right = hint(e->args[1]);
            while (right && right->reference()) {
                right = *right->element;
            }
            const bool floating = floating_literal(e->args[1]);
            const bool integral = !floating && e->args[1]->kind == Expr::Integer &&
                                  e->args[1]->literal == Expr::Literal::Number;
            for (auto* f : candidates) {
                const Type& param = f->parameters[1].type;
                const Type& want = param.reference() ? *param.element : param;
                const bool fits = right      ? *right == want
                                  : floating ? want.floating()
                                  : integral ? want.integer()
                                             : false;
                if (fits) {
                    if (chosen) {
                        std::string message = "operator '" + op;
                        message += "': the right operand fits several ";
                        message += what;
                        message += " conformances of ";
                        message += display_type(*left);
                        message += "; give it a type";
                        s.fail("E0102", message, e->args[1]->span);
                    }
                    chosen = f;
                }
            }
            if (!chosen) {
                s.fail("E0102",
                       "operator '" + op + "': no " + what + " conformance of " +
                           display_type(*left) + " takes this right operand" +
                           (right ? " (" + display_type(*right) + ")" : std::string()),
                       e->args[1]->span);
            }
        }
        if (e->args[0]->kind == Expr::PlaceValue && !left->copyable()) {
            s.fail("E0102",
                   "compound assignment '" + op + "=' needs a copyable " + display_type(*left) +
                       " (spec 11 Operators); write `a = a " + op + " b`",
                   e->span);
        }
        auto call = std::make_unique<Expr>();
        call->kind = Expr::MethodCall;
        call->text = std::string(method);
        call->span = e->span;
        call->args = std::move(e->args);
        operator_methods[call.get()] = chosen;
        if (op == "!=") {
            e->args.clear();
            e->kind = Expr::Unary;
            e->text = "!";
            e->args.push_back(std::move(call));
        } else if (ordering) {
            // `a < b` = `a.compare(&b).is_lt()` (std::ops Ordering methods).
            static const std::map<std::string, std::string, std::less<>> test = {
                {"<", "is_lt"}, {"<=", "is_le"}, {">", "is_gt"}, {">=", "is_ge"}};
            e->args.clear();
            e->kind = Expr::MethodCall;
            e->text = test.find(op)->second;
            e->args.push_back(std::move(call));
        } else {
            e = std::move(call);
        }
        expression_value(e, expected);
        return true;
    }
    // c7 slice 4 (D736, spec 11 Operators): `a[i]` on a user type (or a type parameter bounded
    // by ops::Index) is the place `*a.index(i)`, a shared borrow of `a`. A mutable use
    // (assignment, compound assignment, `&mut`, a `&mut self` receiver) switches the node to
    // `*a.index_mut(i)` through `mutable_index`. The value is the IndexMut function or null.
    std::unordered_map<const Expr*, Function*> index_places;
    Function* index_method(const Type& base, std::string_view interface_name,
                           std::string_view method, const E& index) {
        const Interface* interface = ops_interface(interface_name);
        if (!interface) {
            return nullptr;
        }
        std::vector<Function*> candidates;
        if (base.form == Type::Parameter) {
            if (satisfies_interface(program, base, interface)) {
                candidates.push_back(bound_method(base, std::string(method), index->span));
            }
        } else {
            const auto key = conformance_key(program, base);
            for (auto it = program.conformance_methods.lower_bound({interface, key, "", ""});
                 it != program.conformance_methods.end() && std::get<0>(it->first) == interface &&
                 std::get<1>(it->first) == key;
                 ++it) {
                if (std::get<3>(it->first) == method) {
                    candidates.push_back(it->second.first);
                }
            }
        }
        if (candidates.size() <= 1) {
            return candidates.empty() ? nullptr : candidates[0];
        }
        // `Index<usize>` + `Index<Key>`: the index operand's type picks; an untyped integer
        // literal picks `usize` (else the only integer Idx).
        auto given = hint(index);
        // `-1` is a unary minus over a literal: still a literal, and only a signed Idx takes it.
        const Expr* operand = index.get();
        const bool negated =
            operand->kind == Expr::Unary && operand->text == "-" && operand->args.size() == 1;
        if (negated) {
            operand = operand->args[0].get();
        }
        const bool literal =
            !given && operand->kind == Expr::Integer && operand->literal == Expr::Literal::Number;
        Function* chosen = nullptr;
        Function* integral = nullptr;
        for (auto* f : candidates) {
            const Type& want = f->parameters[1].type;
            if (given && *given == want) {
                chosen = f;
            }
            if (literal && want.integer() && (!negated || want.signed_int())) {
                if (want.name == (negated ? "isize" : "usize")) {
                    chosen = f;
                }
                integral = integral ? integral : f;
            }
        }
        if (!chosen && literal) {
            chosen = integral;
        }
        if (!chosen) {
            s.fail("E0102",
                   "indexing: no ops::" + std::string(interface_name) + " conformance of " +
                       display_type(base) + " takes this index" +
                       (given ? " (" + display_type(*given) + ")" : std::string()),
                   index->span);
        }
        return chosen;
    }
    bool index_operator(E& e, const std::optional<Type>& expected) {
        auto base = hint(e->args[0]);
        while (base && base->reference()) {
            base = *base->element;
        }
        if (!base || (base->form != Type::Parameter &&
                      (!user_operand(*base) || distinct_structure(program, *base)))) {
            return false;
        }
        Function* read = index_method(*base, "Index", "index", e->args[1]);
        if (!read) {
            s.fail("E0102",
                   "indexing needs " + display_type(*base) +
                       " to implement ops::Index (spec 11 Operators)",
                   e->span);
        }
        Function* write = index_method(*base, "IndexMut", "index_mut", e->args[1]);
        if (write && base->form != Type::Parameter && read->result.element &&
            write->result.element && *read->result.element != *write->result.element) {
            s.fail("E0102",
                   display_type(*base) + ": the ops::IndexMut Output must be the ops::Index one",
                   e->span);
        }
        auto call = std::make_unique<Expr>();
        call->kind = Expr::MethodCall;
        call->text = "index";
        call->span = e->span;
        call->args = std::move(e->args);
        operator_methods[call.get()] = read;
        // The Index node itself becomes the Dereference, so place marks on it stay valid.
        e->args.clear();
        e->kind = Expr::Dereference;
        e->args.push_back(std::move(call));
        index_places[e.get()] = write;
        expression_value(e, expected);
        return true;
    }
    // A mutable use of `place` (assignment target, `&mut`, `&mut self` receiver): switch the
    // `*a.index(i)` it projects from (field / built-in element of it) to `*a.index_mut(i)`.
    // False when there is none or the base is not mutable (the caller reports E0104).
    bool mutable_index(Expr& place) {
        if ((place.kind == Expr::Member || place.kind == Expr::Index) && !place.args.empty() &&
            place.args[0] && !place.args[0]->type.reference()) {
            if (!mutable_index(*place.args[0])) {
                return false;
            }
            place.mutable_place = place.args[0]->mutable_place;
            return true;
        }
        const auto found = index_places.find(&place);
        if (found == index_places.end() || place.mutable_place || place.args.empty()) {
            return false;
        }
        Function* write = found->second;
        Expr& call = *place.args[0];
        if (!write) {
            auto base = call.args.empty() ? Type{} : call.args[0]->type;
            while (base.reference()) {
                base = *base.element;
            }
            s.fail("E0104",
                   "this `a[i]` needs mutable access: " + display_type(base) +
                       " implements ops::Index but not ops::IndexMut (spec 11 Operators)",
                   place.span);
        }
        if (call.args.empty() || call.args[0]->kind != Expr::Borrow || call.args[0]->args.empty()) {
            return false;
        }
        Expr& borrow = *call.args[0];
        Expr& base = *borrow.args[0];
        if (!base.mutable_place && !mutable_index(base)) {
            return false;
        }
        if (!base.mutable_place) {
            return false;
        }
        borrow.text = "&mut";
        borrow.type = Type::compose(Type::MutableReference, *borrow.type.element);
        call.text = "index_mut";
        call.operands_first = true;
        call.link_name = write->link_name;
        // HX1.4 (L324): conformance (E0413) gives index_mut exactly the owner's generics, so a
        // count unlike index's is a checker bug: raise it instead of linking the generic body.
        if (call.instance_call && write->generics.size() != call.instance_call->args.size()) {
            throw std::logic_error("internal error: index_mut type parameters differ from index");
        }
        if (call.instance_call) {
            // A generic owner (`ArrayList<T>`): index_mut binds the same owner args as index.
            auto instance = std::make_shared<InstanceCall>(*call.instance_call);
            instance->generic = write;
            bool concrete = true;
            for (const auto& argument : instance->args) {
                concrete = concrete && !mentions_parameter(argument);
            }
            if (concrete) {
                call.link_name = instance_link_name(write->link_name, instance->args);
            }
            call.instance_call = std::move(instance);
        }
        call.bound_interface = write->bound_interface;
        call.bound_arguments = write->bound_arguments;
        call.borrow_source = write->borrow_source;
        call.borrow_field = write->borrow_field;
        call.borrow_carried = write->borrow_carried;
        call.borrow_sources_more = write->borrow_sources_more;
        call.type = Type::compose(Type::MutableReference, *call.type.element);
        operator_methods[&call] = write;
        place.mutable_place = true;
        return true;
    }
    // Whether `place` projects from a `*a.index_mut(i)` (c7 slice 4): the write evaluates its
    // right side first (Stmt::value_first).
    static bool through_index_mut(const Expr* place) {
        while (place && !place->args.empty()) {
            if (place->kind == Expr::Dereference && place->args[0]->kind == Expr::Call &&
                place->args[0]->operands_first) {
                return true;
            }
            if (place->kind != Expr::Member && place->kind != Expr::Index &&
                place->kind != Expr::Dereference) {
                return false;
            }
            place = place->args[0].get();
        }
        return false;
    }
    std::optional<Type> hint(const E& e) {
        validate_qualification(e);
        if (e->kind == Expr::Try) {
            auto inner = hint(e->args[0]);
            return inner && inner->form == Type::Result ? std::optional<Type>{*inner->element}
                                                        : std::optional<Type>{};
        }
        if ((e->kind == Expr::Name || e->kind == Expr::Initializer || e->kind == Expr::Variant) &&
            !e->text.starts_with('.')) {
            const auto dot = e->text.find_last_of('.');
            Module* owner = nullptr;
            const bool bare_generic =
                dot != std::string::npos && dot != 0 && !(e->type_args && e->type_args_on_type) &&
                find_template(program, unit, e->text.substr(0, dot), &owner).second;
            if (bare_generic) {
                return {}; // the instance comes from the expected type
            }
            if (e->kind == Expr::Name && dot != std::string::npos &&
                c_enum_member(e->text, {}).first) {
                return resolve_type(program, unit, Type{e->text.substr(0, dot)}, e->span);
            }
            if (auto variant = variant_named(e->text, e->span, {}, e.get())) {
                return variant->first->type;
            }
        }
        if (e->kind == Expr::New) {
            // HX1.4: `new fn [..]` has no written type to read; its owner forms when checked.
            if (e->args[0]->kind == Expr::Name && e->args[0]->text.starts_with("$closure")) {
                return std::nullopt;
            }
            auto value = literal_type(*e->args[0], {});
            return Type::compose(Type::Owner, std::move(value));
        }
        if (e->kind == Expr::PlaceValue || e->kind == Expr::Temporary) {
            return e->type;
        }
        if (e->kind == Expr::Move) {
            return hint(e->args[0]);
        }
        if (e->kind == Expr::Borrow || e->kind == Expr::Dereference) {
            auto inner = hint(e->args[0]);
            if (!inner) {
                return {};
            }
            if (e->kind == Expr::Borrow) {
                return Type::compose(
                    e->text == "&mut" ? Type::MutableReference : Type::SharedReference, *inner);
            }
            return inner->reference() || inner->pointer() || inner->form == Type::Owner
                       ? std::optional<Type>{*inner->element}
                       : std::optional<Type>{};
        }
        if (e->kind == Expr::Boolean) {
            return Type{"bool"};
        }
        if (e->kind == Expr::Call && e->text == "char.from_u32" && !local_root(e->text)) {
            return Type::compose(Type::Optional, Type{"char"});
        }
        if (auto found = int_static(*e)) {
            return found->first;
        }
        if (auto found = simd_static(*e)) {
            return found->first;
        }
        if (auto converted = distinct_conversion_type(*e)) {
            return converted;
        }
        if (e->kind == Expr::Call) {
            // H2.3a: layout queries are usize, so `size_of<S>() == 24` types the literal.
            if (const auto query = memory_intrinsic_name(e->text);
                query && (*query == "size_of" || *query == "align_of" || *query == "offset_of")) {
                return Type{"usize"};
            }
        }
        if (retype_primitive(*e)) {
            return string_view_type(program);
        }
        if (e->kind == Expr::Integer && e->literal == Expr::Literal::Text) {
            return string_view_type(program);
        }
        if (e->kind == Expr::Integer && e->literal == Expr::Literal::Bytes) {
            return embed_bytes_type();
        }
        if (e->kind == Expr::Integer && e->literal == Expr::Literal::CText) {
            return lang_item_type(program, Type::cstr_name);
        }
        if (e->kind == Expr::Integer && e->literal == Expr::Literal::WText) {
            return lang_item_type(program, Type::wstr_name);
        }
        if (e->kind == Expr::Integer && e->literal != Expr::Literal::Number) {
            return Type{e->literal == Expr::Literal::Char ? "char" : "u8"};
        }
        if (e->kind == Expr::Name) {
            if (e->dyn_slot == Expr::fn_pointer_slot) {
                return e->type;
            }
            // D747: a capturing literal's type is its env ref struct, made when it is checked.
            if (capturing_closure(e->text, e->span)) {
                return std::nullopt;
            }
            if (auto* named = named_function_value(e->text, e->span)) {
                refuse_builtin_reference(*named, e->span);
                return function_pointer_of(*named, e->span);
            }
            return lookup(e->text, e->span).type;
        }
        if (e->kind == Expr::Call &&
            (e->text.empty() || (e->text.find('.') == std::string::npos && local_root(e->text)))) {
            // R4d d2: a call through a fn pointer has the pointer's result type.
            std::optional<Type> callee;
            if (e->text.empty()) {
                callee = hint(e->args[0]);
            } else {
                callee = lookup(e->text, e->span).type;
            }
            return callee && callee->fn_pointer() ? std::optional<Type>{*callee->element}
                                                  : std::optional<Type>{};
        }
        if (e->kind == Expr::Call) {
            auto dot = e->text.find_last_of('.');
            if (dot != std::string::npos && local_root(e->text)) {
                auto object = std::make_unique<Expr>();
                object->kind = Expr::Name;
                object->text = e->text.substr(0, dot);
                object->span = e->span;
                auto type = hint(object);
                const auto method = e->text.substr(dot + 1);
                if (type && type->pointer() && pointer_method_info(method)) {
                    return pointer_method_type(*type, method, e->type_args.get());
                }
                if (auto builtin =
                        type ? array_method(*type, e->text.substr(dot + 1)) : std::nullopt) {
                    return builtin;
                }
                if (auto atomic =
                        type ? atomic_method_type(*type, method, e->span) : std::nullopt) {
                    return atomic;
                }
                if (auto bits = type ? int_method_type(*type, method) : std::nullopt) {
                    return bits;
                }
                if (auto lanes = type ? simd_method_type(*type, method) : std::nullopt) {
                    return lanes;
                }
                auto f = type ? any_method(*type, e->text.substr(dot + 1), e->span) : nullptr;
                return method_hint(f, type);
            }
            auto f = find_function(e->text, e->span);
            // A generic result binds only at the checked call. Shape hints (`T?` vs a payload)
            // keep the unsubstituted result, but while inferring an outer generic call the
            // callee's own parameter must not leak into it: only explicit `f<..>` arguments
            // tell a type there.
            if (f && !f->generics.empty() && mentions_parameter(f->result)) {
                if (!infer_hint) {
                    if (f->result.form != Type::Parameter) {
                        return f->result;
                    }
                } else if (e->type_args && e->type_args->size() == f->generics.size()) {
                    Bindings explicit_bound(f->generics.size());
                    bool all = true;
                    for (size_t i = 0; i < explicit_bound.size(); ++i) {
                        const auto& w = (*e->type_args)[i];
                        if (w.value) {
                            all = false;
                            break;
                        }
                        explicit_bound[i] = resolve_local(w.type, w.span);
                    }
                    if (all) {
                        return substitute(*f, f->result, explicit_bound);
                    }
                }
            } else if (f) {
                return f->result;
            }
        }
        if (e->kind == Expr::MethodCall) {
            auto type = hint(e->args[0]);
            if (type && type->pointer() && pointer_method_info(e->text)) {
                return pointer_method_type(*type, e->text, e->type_args.get());
            }
            if (auto builtin = type ? array_method(*type, e->text) : std::nullopt) {
                return builtin;
            }
            if (auto atomic = type ? atomic_method_type(*type, e->text, e->span) : std::nullopt) {
                return atomic;
            }
            if (auto bits = type ? int_method_type(*type, e->text) : std::nullopt) {
                return bits;
            }
            if (auto lanes = type ? simd_method_type(*type, e->text) : std::nullopt) {
                return lanes;
            }
            auto f = type ? any_method(*type, e->text, e->span) : nullptr;
            return method_hint(f, type);
        }
        if (e->kind == Expr::Cast) {
            return resolve_local(e->cast_type, e->span);
        }
        if (e->kind == Expr::Initializer && !e->text.empty()) {
            // A generic literal's hint carries its args (`Holder<u8> { .. }` as a generic
            // call's argument); a bare template literal has no hint of its own.
            Module* owner = nullptr;
            if (!e->type_args && (find_template(program, unit, e->text, &owner).first ||
                                  find_generic_alias(program, unit, e->text, &owner))) {
                return {};
            }
            return literal_type(*e, std::nullopt);
        }
        if (e->kind == Expr::Member) {
            auto base = hint(e->args[0]);
            if (base) {
                while (base->reference() || base->form == Type::Owner) {
                    base = *base->element;
                }
                // A generic call's hint keeps its unsubstituted result (`&T`): the field is
                // known only once the call is checked, so no hint here.
                if (base->form == Type::Parameter) {
                    return {};
                }
                return field(*base, e->text, e->span).first->type;
            }
        }
        if (e->kind == Expr::Length) {
            return Type{"usize"};
        }
        if (e->kind == Expr::RawAddress) {
            auto place = hint(e->args[0]);
            return place ? std::optional<Type>{Type::compose(
                               e->text == "&raw mut" ? Type::Pointer : Type::ConstPointer, *place)}
                         : std::nullopt;
        }
        if (e->kind == Expr::Subslice || e->kind == Expr::PointerMethod) {
            return e->type;
        }
        if (e->kind == Expr::Index) {
            const auto written = hint(e->args[0]);
            auto base = written;
            while (base && (base->reference() || base->form == Type::Owner)) {
                base = *base->element;
            }
            if (e->range_index) { // L1: `xs[a..b]` is a view (`&mut` only from a `&mut` base)
                if (base && base->string_view()) {
                    return *base; // slice 4: text slices are text
                }
                return base && base->form == Type::Array
                           ? std::optional<Type>{Type::compose(
                                 written->form == Type::MutableReference ? Type::MutableReference
                                                                         : Type::SharedReference,
                                 Type::array(*base->element, Type::unsized))}
                           : std::nullopt;
            }
            if (base && base->form == Type::Named && user_operand(*base) &&
                !distinct_structure(program, *base)) {
                // c7 slice 4: `a[i]` on a user type is its ops::Index Output.
                // A generic owner's index (`ArrayList<T>.index`) binds T from the receiver.
                if (Function* read = index_method(*base, "Index", "index", e->args[1])) {
                    if (auto output = method_hint(read, *base); output && output->element) {
                        return *output->element;
                    }
                }
                return {};
            }
            return base && (base->form == Type::Array || base->simd())
                       ? std::optional<Type>{*base->element}
                       : std::optional<Type>{};
        }
        if (e->kind == Expr::Unary) {
            if (e->text == "!") {
                return Type{"bool"};
            }
            auto operand = hint(e->args[0]);
            if (auto output = operator_hint(e->text, operand, std::nullopt, nullptr)) {
                return output;
            }
            return operand;
        }
        if (e->kind == Expr::Binary) {
            auto op = e->text;
            if (op == "??") {
                auto left = hint(e->args[0]);
                return left && left->form == Type::Optional ? std::optional<Type>{*left->element}
                                                            : hint(e->args[1]);
            }
            if (op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=" ||
                op == "&&" || op == "||") {
                return Type{"bool"};
            }
            auto a = hint(e->args[0]), b = hint(e->args[1]);
            if (auto output = operator_hint(op, a, b, &e->args[1])) {
                return output;
            }
            if (a && b && a->integer() && b->integer() && a->signed_int() == b->signed_int()) {
                return a->bits() > b->bits() ? a : b;
            }
            return a ? a : b;
        }
        return {};
    }
    // c7 slice 5 (D738): the hint of an operator on a user type is its std::ops method's result
    // (the conformance's Output, `v * 2.0` with `Mul<f32>.Output = W` -> W), not the left type.
    // The same choice as operator_call (left type's conformances, right operand picks among
    // several), without its diagnostics: no / several fits -> no hint. A scalar left with a
    // user right (`k * v`) takes the statement method's result.
    std::optional<Type> operator_hint(std::string_view op, std::optional<Type> left,
                                      std::optional<Type> right, const E* rhs) {
        static const std::map<std::string, std::pair<std::string_view, std::string_view>,
                              std::less<>>
            binary = {{"+", {"Add", "add"}},     {"-", {"Sub", "sub"}},
                      {"*", {"Mul", "mul"}},     {"/", {"Div", "div"}},
                      {"%", {"Rem", "rem"}},     {"&", {"BitAnd", "bitand"}},
                      {"|", {"BitOr", "bitor"}}, {"^", {"BitXor", "bitxor"}},
                      {"<<", {"Shl", "shl"}},    {">>", {"Shr", "shr"}}},
            unary = {{"-", {"Neg", "neg"}}, {"~", {"BitNot", "bitnot"}}};
        const auto strip = [](std::optional<Type>& t) {
            while (t && t->reference()) {
                t = *t->element;
            }
        };
        strip(left);
        strip(right);
        const auto& table = rhs ? binary : unary;
        const auto entry = table.find(op);
        if (entry == table.end() || !left || distinct_structure(program, *left)) {
            return {};
        }
        const auto [interface_name, method] = entry->second;
        if (rhs && right && user_operand(*right) && !distinct_structure(program, *right) &&
            left->form == Type::Named && (left->numeric() || left->name == "bool")) {
            auto found =
                statement_operator_methods(*left, interface_name, method, *rhs, (*rhs)->span);
            return found.size() == 1 ? std::optional<Type>{found[0]->result} : std::nullopt;
        }
        const Interface* interface = ops_interface(interface_name);
        if (!interface || !user_operand(*left)) {
            return {};
        }
        const auto key = conformance_key(program, *left);
        std::vector<Function*> candidates;
        for (auto it = program.conformance_methods.lower_bound({interface, key, "", ""});
             it != program.conformance_methods.end() && std::get<0>(it->first) == interface &&
             std::get<1>(it->first) == key;
             ++it) {
            if (std::get<3>(it->first) == method) {
                candidates.push_back(it->second.first);
            }
        }
        if (candidates.size() > 1 && rhs) {
            const bool floating = floating_literal(*rhs);
            const bool integral = !floating && (*rhs)->kind == Expr::Integer &&
                                  (*rhs)->literal == Expr::Literal::Number;
            std::erase_if(candidates, [&](Function* f) {
                const Type& param = f->parameters[1].type;
                const Type& want = param.reference() ? *param.element : param;
                return !(right      ? *right == want
                         : floating ? want.floating()
                         : integral ? want.integer()
                                    : false);
            });
        }
        return candidates.size() == 1 ? std::optional<Type>{candidates[0]->result} : std::nullopt;
    }
    Wide fold(const std::string& op, Wide a, Wide b, Type t, Span span) {
        Wide v = 0, low = minimum(t), high = maximum(t);
        auto invalid = [&] {
            s.fail("E0501", "invalid constant arithmetic: '" + op + "' for " + t.name, span);
        };
        if (op == "+%" || op == "-%" || op == "*%") {
            // D49: modulo 2^bits, then reinterpreted as signed; never E0501. Unsigned 256-bit
            // host arithmetic wraps mod 2^256, which 2^bits divides, so the low bits are exact.
            using Bits = unsigned _BitInt(256);
            const Bits x = static_cast<Bits>(a), y = static_cast<Bits>(b);
            const Bits r = (op == "+%"   ? x + y
                            : op == "-%" ? x - y
                                         : x * y) &
                           ((Bits{1} << t.bits()) - 1);
            return t.signed_int() && r > static_cast<Bits>(high)
                       ? static_cast<Wide>(r) - (Wide{1} << t.bits())
                       : static_cast<Wide>(r);
        }
        if (op == "+") {
            v = a + b;
        } else if (op == "-") {
            v = a - b;
        } else if (op == "*") {
            // Bound magnitudes before multiplication (invalid() does not return): a product that
            // passes is within the type's range, so the 256-bit host Wide never overflows (D44).
            Wide aa = a < 0 ? -a : a, bb = b < 0 ? -b : b, limit = (a < 0) != (b < 0) ? -low : high;
            if (bb && aa > limit / bb) {
                invalid();
            }
            v = a * b;
        } else if (op == "/" || op == "%") {
            if (b == 0 || (a == low && b == -1 && t.signed_int())) {
                invalid();
            }
            v = op == "/" ? a / b : a % b;
        } else if (op == "<<" || op == ">>") {
            if (b < 0 || b >= t.bits()) {
                invalid();
            }
            Wide mask = (Wide{1} << t.bits()) - 1;
            if (op == "<<") {
                v = ((a & mask) << static_cast<int>(b)) & mask;
                if (t.signed_int() && v > high) {
                    v -= Wide{1} << t.bits();
                }
            } else {
                v = a >> static_cast<int>(b);
            }
        } else if (op == "&") {
            v = a & b;
        } else if (op == "|") {
            v = a | b;
        } else if (op == "^") {
            v = a ^ b;
        } else if (op == "==") {
            return a == b;
        } else if (op == "!=") {
            return a != b;
        } else if (op == "<") {
            return a < b;
        } else if (op == "<=") {
            return a <= b;
        } else if (op == ">") {
            return a > b;
        } else if (op == ">=") {
            return a >= b;
        } else if (op == "&&") {
            return a && b;
        } else if (op == "||") {
            return a || b;
        }
        if (v < low || v > high) {
            invalid();
        }
        return v;
    }
    static bool text_operand(const Expr& e) {
        return (e.kind == Expr::Integer && e.literal == Expr::Literal::Text) ||
               (e.kind == Expr::Binary && e.interpolation);
    }
    // D601 / D607 (string-format.md Typing): `+` on text and `$"..."` fold to one static
    // literal when every operand is constant text. Runtime text has no allocation-free value:
    // `+` refuses it for good (D601); interpolation waits for R5 handlers (D600, D562).
    void concatenate_text(E& e) {
        const Type view = string_view_type(program);
        if (e->interpolation && !e->link_name.empty()) {
            s.fail("E0901",
                   "interpolation alignment and format need a handler target such as "
                   "`buf.try_write($\"...\")` (D600)",
                   {e->field_indices[0], e->field_indices[1]});
        }
        for (auto& operand : e->args) {
            if (e->interpolation) {
                expression(operand);
            } else {
                expression(operand, view);
            }
            if (operand->kind == Expr::Integer && operand->literal == Expr::Literal::Text) {
                continue;
            }
            if (e->interpolation) {
                s.fail("E0901",
                       "runtime interpolation needs a handler target such as "
                       "`buf.try_write($\"...\")`; $\"...\" folds only when every hole is "
                       "constant text (D600, D607)",
                       operand->span);
            }
            s.fail("E0102",
                   "'+' joins only constant text (D601); runtime text needs $\"{a}{b}\" into a "
                   "target or String.append (R5)",
                   operand->span);
        }
        // Grow the longer side in place: a long left chain folds in linear time, and a deep
        // `$"{...}"` nest moves its inner text up instead of copying it per level.
        auto& left = e->args[0]->text;
        auto& right = e->args[1]->text;
        std::string folded;
        if (left.size() >= right.size()) {
            left += right;
            folded = std::move(left);
        } else {
            right.insert(0, left);
            folded = std::move(right);
        }
        e->args.clear();
        e->kind = Expr::Integer;
        e->literal = Expr::Literal::Text;
        e->text = std::move(folded);
        e->interpolation = false;
        e->type = view;
    }
    // A syntactic copy of a receiver path (`buf`, `self.buf`, `*p`), else nullptr: the handler
    // lowering names the receiver once per step, so only side-effect-free paths qualify.
    static E receiver_path(const Expr& e) {
        if (e.kind != Expr::Name && e.kind != Expr::Member && e.kind != Expr::Dereference) {
            return nullptr;
        }
        auto copy = std::make_unique<Expr>();
        copy->kind = e.kind;
        copy->text = e.text;
        copy->span = e.span;
        copy->parenthesized = e.parenthesized;
        copy->module_segments = e.module_segments;
        for (const auto& arg : e.args) {
            auto part = receiver_path(*arg);
            if (!part) {
                return nullptr;
            }
            copy->args.push_back(std::move(part));
        }
        return copy;
    }
    static E handler_number(uint64_t value, Span span) {
        auto e = std::make_unique<Expr>();
        e->kind = Expr::Integer;
        e->text = std::to_string(value);
        e->span = span;
        return e;
    }
    static E handler_cast(E value, const char* type) {
        auto cast = std::make_unique<Expr>();
        cast->kind = Expr::Cast;
        cast->span = value->span;
        cast->cast_type = Type{type};
        cast->args.push_back(std::move(value));
        return cast;
    }
    // `,alignment:format` of one hole (D605 / D611 / D614): alignment = a signed integer
    // literal, format = one of `D X x B` + optional minimum digits (<= the .NET cap).
    struct HoleFormat {
        int64_t align = 0;
        char spec = 0;
        uint64_t digits = 0;
    };
    HoleFormat hole_format(const Expr& join) {
        HoleFormat out;
        if (join.link_name.empty()) {
            return out;
        }
        const Span span = {join.field_indices[0], join.field_indices[1]};
        std::string_view text = join.link_name;
        const auto colon = text.find(':');
        auto align = text.substr(0, colon);
        if (!align.empty()) {
            align.remove_prefix(1); // the ','
            while (!align.empty() && (align.front() == ' ' || align.front() == '\t')) {
                align.remove_prefix(1);
            }
            while (!align.empty() && (align.back() == ' ' || align.back() == '\t')) {
                align.remove_suffix(1);
            }
            bool negative = false;
            if (!align.empty() && (align.front() == '-' || align.front() == '+')) {
                negative = align.front() == '-';
                align.remove_prefix(1);
            }
            uint64_t magnitude = 0;
            const auto [end, error] =
                std::from_chars(align.data(), align.data() + align.size(), magnitude);
            if (align.empty() || error != std::errc{} || end != align.data() + align.size() ||
                magnitude > 999999999) {
                s.fail("E0125",
                       "interpolation alignment must be an integer literal within +-999999999 "
                       "(D605)",
                       span);
            }
            out.align =
                negative ? -static_cast<int64_t>(magnitude) : static_cast<int64_t>(magnitude);
        }
        if (colon == std::string_view::npos) {
            return out;
        }
        const auto format = text.substr(colon + 1);
        if (format.empty() || std::string_view("DXxB").find(format[0]) == std::string_view::npos) {
            if (!format.empty() &&
                std::string_view("FEeG").find(format[0]) != std::string_view::npos) {
                s.fail("E0901", "float format specifiers `F E e G` land with float holes (R5.9b)",
                       span);
            }
            s.fail("E0125", "unknown format specifier; integers take `D`, `X`, `x` or `B` (D611)",
                   span);
        }
        out.spec = format[0];
        const auto digits = format.substr(1);
        if (!digits.empty()) {
            const auto [end, error] =
                std::from_chars(digits.data(), digits.data() + digits.size(), out.digits);
            if (error != std::errc{} || end != digits.data() + digits.size() ||
                out.digits > 999999999) {
                s.fail("E0125",
                       "format precision must be a decimal number from 0 to 999999999 (D614)",
                       span);
            }
        }
        return out;
    }
    // R5.9a (string-format.md Handlers, D608 / D610 / D842): `buf.try_write($"a{x,4:X}b")` on a
    // `std::fmt::Buffer` becomes
    // `buf.fmt_finish(buf.fmt_begin(), buf.fmt_literal("a"), buf.fmt_unsigned(..), ..)`, a
    // call whose `Slice<bool>` of steps all run left to right before the receiver borrow
    // (operands_first): every hole runs once even after an overflow.
    // SA.6 slice 2 (D-C295): std's `fmt::Handler` marker interface; null while std::fmt is not
    // loaded (then no type is a handler).
    const Interface* fmt_interface(std::string_view name) const {
        for (const auto& u : program.units) {
            if (u->module.name != "std.fmt") {
                continue;
            }
            for (const auto& i : u->module.interfaces) {
                if (i.name == name) {
                    return &i;
                }
            }
        }
        return nullptr;
    }
    const Interface* handler_marker() const {
        return fmt_interface("Handler");
    }
    const Interface* describe_interface() const {
        return fmt_interface("Describe");
    }
    bool interpolation_handler(E& e) {
        // `buf.try_write(..)` on a local parses as a dotted Call (args = the arguments);
        // `self.buf.try_write(..)` / `(*p).try_write(..)` as a MethodCall (args[0] = receiver).
        // The receiver probe runs on a copy; `e` is rewritten only once the target is known to be
        // a Buffer, so every other `x.try_write(..)` keeps its original AST shape.
        const auto dot = e->text.find_last_of('.');
        const bool dotted = e->kind == Expr::Call;
        const auto dotted_receiver = [&] {
            auto receiver = std::make_unique<Expr>();
            receiver->kind = Expr::Name;
            receiver->text = e->text.substr(0, dot);
            receiver->span = e->span;
            return receiver;
        };
        E probe;
        if (dotted) {
            if (dot == std::string::npos ||
                e->text.compare(dot + 1, std::string::npos, "try_write") != 0 ||
                e->args.size() != 1 || !text_operand(*e->args[0]) || !local_root(e->text)) {
                return false;
            }
            probe = dotted_receiver();
        } else {
            if (e->text != "try_write" || e->args.size() != 2 || !text_operand(*e->args[1])) {
                return false;
            }
            probe = receiver_path(*e->args[0]);
        }
        if (!probe) {
            return false;
        }
        expression(probe);
        const Type* target = &probe->type;
        while (target->reference() || target->form == Type::Owner) {
            target = target->element.get();
        }
        // SA.6 slice 2 (D-C295): a handler is any type conforming to `fmt::Handler`.
        const auto* marker = handler_marker();
        if (target->form != Type::Named || !marker || !satisfies(*target, marker)) {
            return false;
        }
        if (dotted) {
            e->args.insert(e->args.begin(), dotted_receiver());
            e->kind = Expr::MethodCall;
            e->text = "try_write";
        }
        // The left spine of the `+` chain, last piece first: each join's right operand with
        // the join's `,alignment:format`, then the leading text segment.
        E chain = std::move(e->args[1]);
        std::vector<std::pair<E, HoleFormat>> pieces;
        E* node = &chain;
        while ((*node)->kind == Expr::Binary && (*node)->interpolation) {
            pieces.emplace_back(std::move((*node)->args[1]), hole_format(**node));
            node = &(*node)->args[0];
        }
        pieces.emplace_back(std::move(*node), HoleFormat{});
        std::reverse(pieces.begin(), pieces.end());
        const Span span = e->span;
        const auto step = [&](const char* method) {
            auto call = std::make_unique<Expr>();
            call->kind = Expr::MethodCall;
            call->text = method;
            call->span = span;
            call->args.push_back(receiver_path(*e->args[0]));
            return call;
        };
        auto finish = step("fmt_finish");
        finish->operands_first = true;
        finish->args.push_back(step("fmt_begin"));
        for (auto& [value, format] : pieces) {
            const bool literal = value->kind == Expr::Integer &&
                                 value->literal == Expr::Literal::Text && format.align == 0 &&
                                 format.spec == 0;
            if (literal) {
                if (!value->text.empty()) {
                    auto call = step("fmt_literal");
                    call->args.push_back(std::move(value));
                    finish->args.push_back(std::move(call));
                }
                continue;
            }
            const Span at = value->span;
            expression(value);
            value->prechecked = true;
            const Type type = value->type;
            const auto align = [&](Expr& call) {
                auto number = handler_number(
                    static_cast<uint64_t>(format.align < 0 ? -format.align : format.align), at);
                if (format.align < 0) {
                    auto negate = std::make_unique<Expr>();
                    negate->kind = Expr::Unary;
                    negate->text = "-";
                    negate->span = at;
                    negate->args.push_back(std::move(number));
                    number = std::move(negate);
                }
                call.args.push_back(std::move(number));
            };
            if (type.form == Type::Named && type.integer()) {
                if (type.bits() > 64) {
                    s.fail("E0901", "128-bit interpolation holes are not implemented yet (R5.9a)",
                           at);
                }
                const char spec = format.spec ? format.spec : 'D';
                // Signed: std prints `X` / `x` / `B` as the two's-complement bits of the
                // hole's own width (.NET), so the width travels along.
                const bool signed_hole = type.signed_int();
                auto call = step(signed_hole ? "fmt_signed" : "fmt_unsigned");
                call->args.push_back(handler_cast(std::move(value), signed_hole ? "i64" : "u64"));
                if (signed_hole) {
                    call->args.push_back(handler_number(static_cast<uint64_t>(type.bits()), at));
                }
                align(*call);
                call->args.push_back(handler_number(static_cast<unsigned char>(spec), at));
                call->args.push_back(handler_number(format.digits, at));
                finish->args.push_back(std::move(call));
                continue;
            }
            // SA.7 (D-C304): a named type conforming to `fmt::Describe` (`String`, `io::Error`,
            // user error types) formats as its `description()` text; no name match. A type
            // parameter bounded by it (`T: fmt::Describe`) qualifies and lowers to the bound call.
            const bool nameable = type.form == Type::Named || type.form == Type::Parameter;
            const auto* describe = nameable ? describe_interface() : nullptr;
            const bool described = describe && satisfies(type, describe);
            const bool text = type.string_view() || described;
            if (format.spec != 0 && (text || type == Type{"bool"} || type.character())) {
                s.fail("E0125",
                       "format specifiers apply to integer holes only; bool, char and text "
                       "holes take an alignment alone (D614)",
                       at);
            }
            if (text) {
                if (described) {
                    auto view = std::make_unique<Expr>();
                    view->kind = Expr::MethodCall;
                    view->text = "description";
                    view->span = at;
                    view->args.push_back(std::move(value));
                    value = std::move(view);
                }
                auto call = step("fmt_text");
                call->args.push_back(std::move(value));
                align(*call);
                finish->args.push_back(std::move(call));
                continue;
            }
            if (type == Type{"bool"} || type.character()) {
                auto call = step(type.character() ? "fmt_char" : "fmt_bool");
                call->args.push_back(std::move(value));
                align(*call);
                finish->args.push_back(std::move(call));
                continue;
            }
            if (type.floating()) {
                s.fail("E0901", "float interpolation holes land in R5.9b (D965)", at);
            }
            if (value->kind == Expr::Name && value->text == "$e") {
                s.fail("E0107",
                       "main's error type cannot be printed: 'fails E' needs an integer, bool, "
                       "char, text or a type conforming to 'fmt::Describe' (D851, SA.7)",
                       at);
            }
            s.fail("E0102",
                   "this hole type cannot be formatted: holes take integers, bool, char, "
                   "StringView or a type conforming to 'fmt::Describe' (D603, SA.7)",
                   at);
        }
        // The steps travel as one `Slice<bool>` view of a caller temp array (the R5.8a pack
        // form; std spells no `params`, which tools/fmt-cx does not parse yet).
        auto literal = std::make_unique<Expr>();
        literal->kind = Expr::ArrayLiteral;
        literal->span = span;
        for (size_t i = 1; i < finish->args.size(); ++i) {
            literal->args.push_back(std::move(finish->args[i]));
        }
        finish->args.resize(1);
        auto pack = std::make_unique<Expr>();
        pack->kind = Expr::Borrow;
        pack->text = "&";
        pack->span = span;
        pack->params_pack = true;
        pack->args.push_back(std::move(literal));
        finish->args.push_back(std::move(pack));
        e = std::move(finish);
        return true;
    }
    // Every value borrow analysis and lowering track spends its result positions here.
    void expression(E& e, std::optional<Type> expected = {}) {
        expression_value(e, std::move(expected));
        charge_value_results(program, s, e->type, e->span);
    }
    void expression_value(E& e, std::optional<Type> expected) {
        if (e->prechecked) {
            allow_unsized = false;
            return;
        }
        if ((e->kind == Expr::MethodCall || e->kind == Expr::Call) && !e->args.empty() &&
            interpolation_handler(e)) {
            expression_value(e, std::move(expected));
            return;
        }
        const bool unsized_allowed = allow_unsized;
        allow_unsized = false;
        validate_qualification(e);
        expand_name(e);
        const Type* constructor_context = expected ? &*expected : nullptr;
        while (constructor_context && constructor_context->form == Type::Optional) {
            constructor_context = constructor_context->element.get();
        }
        if (e->kind == Expr::Call && (e->text == "ok" || e->text == "err") &&
            (!functions.contains(e->text) ||
             (constructor_context && constructor_context->form == Type::Result))) {
            if (!constructor_context || constructor_context->form != Type::Result) {
                s.fail("E0102", "ok/err constructors require an expected Result<T, E> type",
                       e->span);
            }
            bool ok = e->text == "ok";
            size_t count = ok && constructor_context->element->name == "void" ? 0 : 1;
            if (e->args.size() != count) {
                s.fail("E0102", "incorrect result constructor payload count", e->span);
            }
            e->kind = Expr::Variant;
            e->text = ok ? ".ok" : ".err";
            e->field_names.assign(count, "payload");
            e->result_constructor = true;
        }
        if ((e->kind == Expr::Name || (e->kind == Expr::Variant && e->args.empty())) &&
            c_enum_constant(e, expected)) {
            // R6a.7 slice 3: `Status.ok` / `.ok` against an expected c enum
            if (expected) {
                coerce(e, *expected);
            }
            return;
        }
        if (e->kind == Expr::Initializer && bare_generic_variant(*e)) {
            e->kind = Expr::Variant; // D485: the Variant case infers or takes `expected`
        } else if (e->kind == Expr::Name || e->kind == Expr::Initializer) {
            if (variant_named(e->text, e->span, expected, e.get())) {
                e->kind = Expr::Variant;
            }
        }
        // Presence is contextual: a fresh/copyable payload can initialize its optional type.
        // Existing optionals retain their identity rather than being silently unwrapped or widened.
        if (expected && expected->form == Type::Optional && e->kind != Expr::Null &&
            e->kind != Expr::Match) {
            auto natural = hint(e);
            if (!natural || natural->form != Type::Optional || *natural == *expected->element) {
                expression(e, *expected->element);
                auto present = std::make_unique<Expr>();
                present->kind = Expr::Present;
                present->span = e->span;
                present->type = *expected;
                present->args.push_back(std::move(e));
                e = std::move(present);
                return;
            }
        }
        switch (e->kind) {
        case Expr::Try: {
            if (result.form != Type::Result) {
                s.fail("E0302",
                       "try requires an enclosing fallible function with the same error type",
                       e->span);
            }
            if (e->args[0]->kind == Expr::Call &&
                (e->args[0]->text == "ok" || e->args[0]->text == "err")) {
                auto target = Type::result(expected.value_or(*result.element), *result.error);
                target = resolve_type(program, unit, target, e->span);
                expression(e->args[0], target);
            } else {
                expression(e->args[0]);
            }
            if (e->args[0]->type.form != Type::Result) {
                s.fail("E0302", "try requires exactly the enclosing function's error type",
                       e->span);
            }
            e->wrap = -1;
            if (*e->args[0]->type.error != *result.error) {
                e->wrap = wrap_variant(*result.error, *e->args[0]->type.error, e->span);
                if (e->wrap < 0) {
                    s.fail("E0302",
                           "try requires the enclosing function's error type or an error enum "
                           "variant that wraps it",
                           e->span);
                }
            }
            e->type = *e->args[0]->type.element;
            break;
        }
        case Expr::Match:
            check_match(*e, expected, false);
            break;
        case Expr::ArrayLiteral: {
            if (expected && expected->simd()) {
                // H7.3 (spec SIMD rule 2): `let v: f32x4 = [1.0, 2.0, 3.0, 4.0];`, one value
                // per lane.
                if (e->args.size() != expected->length) {
                    s.fail("E0102",
                           "Simd literal has " + std::to_string(e->args.size()) +
                               " lanes; expected " + std::to_string(expected->length),
                           e->span);
                }
                for (auto& element : e->args) {
                    expression(element, *expected->element);
                }
                e->type = *expected;
                break;
            }
            if (!expected || expected->form != Type::Array || expected->length == Type::unsized) {
                s.fail("E0102", "an array literal requires an expected fixed array type T[N]",
                       e->span);
            }
            if (e->args.size() != expected->length) {
                s.fail("E0102",
                       "array literal has " + std::to_string(e->args.size()) +
                           " elements; expected " + std::to_string(expected->length),
                       e->span);
            }
            for (auto& element : e->args) {
                expression(element, *expected->element);
            }
            e->type = *expected;
            break;
        }
        case Expr::ArrayRepeat: {
            if (!expected || expected->form != Type::Array || expected->length == Type::unsized) {
                s.fail("E0102", "a repeat literal requires an expected fixed array type T[N]",
                       e->span);
            }
            const LocalNames locals = local_names();
            const uint64_t count = fold_length(program, unit, *e->count, &locals);
            if (count != expected->length) {
                s.fail("E0102",
                       "repeat literal has " + std::to_string(count) + " elements; expected " +
                           std::to_string(expected->length),
                       e->count->span);
            }
            // DF.1a: `[null; N]` fills each slot with a fresh `null` (no value is copied).
            if (!expected->element->copyable() &&
                (expected->element->form != Type::Optional || e->args[0]->kind != Expr::Null)) {
                s.fail("E0102",
                       "a repeat literal requires a copyable element type or the constant `null`",
                       e->span);
            }
            expression(e->args[0], *expected->element);
            e->type = *expected;
            break;
        }
        case Expr::Index: {
            if (e->range_index) {
                subslice(e, expected);
                break;
            }
            if (index_operator(e, expected)) {
                break; // c7 slice 4: `*a.index(i)` on a user type
            }
            {
                PlaceMark base{place_operands, e->args[0].get()};
                array_base(e->args[0]);
            }
            expression(e->args[1], Type{"usize"});
            const auto& base = e->args[0]->type;
            if (e->args[1]->constant && base.length != Type::unsized &&
                *e->args[1]->constant >= static_cast<Wide>(base.length)) {
                s.fail("E0501", "constant index is out of bounds for " + base.name,
                       e->args[1]->span);
            }
            e->type = *base.element;
            if (e->args[0]->packed_align != 0) {
                // H3.2a: an element of an array field of a packed record.
                const uint64_t natural = natural_alignment(e->type);
                e->packed_align = e->args[0]->packed_align < natural ? e->args[0]->packed_align : 0;
            }
            e->is_place = true;
            e->mutable_place = e->args[0]->mutable_place;
            raw_value_check(*e);
            break;
        }
        case Expr::Length:
            throw std::logic_error("internal error: length expression checked twice");
        case Expr::Subslice:
            throw std::logic_error("internal error: slice expression checked twice");
        case Expr::Variant: {
            if (expected && expected->form == Type::Result && !e->result_constructor) {
                s.fail("E0102", "results are constructed with ok(...) or err(...)", e->span);
            }
            std::vector<bool> checked;
            std::optional<Type> instance = expected;
            if (auto inferred = infer_literal(e, expected, checked)) {
                instance = std::move(inferred); // D485: `Opt.some { v: 3 as u8 }`
            }
            auto variant = variant_named(e->text, e->span, instance, e.get());
            if (!variant) {
                s.fail("E0102", "unknown enum constructor", e->span);
            }
            e->type = variant->first->type;
            e->symbol = static_cast<int>(variant->second);
            index_variant(e->text, e->span, *variant->first, variant->second);
            std::set<size_t> seen;
            for (size_t i = 0; i < e->args.size(); ++i) {
                auto [field, index] = variant_field(*variant->first, variant->second,
                                                    e->field_names[i], e->args[i]->span);
                if (!seen.insert(index).second) {
                    s.fail("E0101", "duplicate enum initializer field", e->args[i]->span);
                }
                e->field_indices.push_back(index);
                if (i < checked.size() && checked[i]) {
                    coerce(e->args[i], field->type);
                } else {
                    expression(e->args[i], field->type);
                }
            }
            if (seen.size() != variant->first->variants[variant->second].fields.size()) {
                s.fail("E0103", "missing required enum payload field", e->span);
            }
            break;
        }
        case Expr::New: {
            if (e->args[0]->kind == Expr::Name && e->args[0]->text.starts_with("$closure")) {
                boxed_closure(e);
                break;
            }
            validate_qualification(e->args[0]); // `new Pair<T> { .. }`: E0901 (R4c c1)
            auto type = literal_type(*e->args[0], {});
            expression(e->args[0], type);
            // R4b b6 (spec 6): a ref struct's loans are scoped; never heap storage.
            if (e->args[0]->type.contains_ref_struct()) {
                s.fail("E0207", "a ref struct cannot be placed in owned storage (`new`)", e->span);
            }
            // DF.4a (D-C319): an owner drops its payload, so a linear one could only leak.
            if (e->args[0]->type.contains_linear()) {
                std::string message = "a linear value cannot be placed in owned storage (`new`)";
                message += linear_consume_hint(program, e->args[0]->type);
                s.fail("E0208", message, e->span);
            }
            // R5.1a: `new` allocates at the payload's alignment (no over-alignment refusal).
            e->type = Type::compose(Type::Owner, std::move(type));
            break;
        }
        case Expr::PlaceValue:
            break;
        case Expr::Temporary:
            throw std::logic_error("internal error: a receiver temporary was checked twice");
        case Expr::Borrow:
            if (e->params_pack) {
                params_pack(e, expected);
                break;
            }
            if (e->args[0]->kind == Expr::Index && e->args[0]->range_index) {
                // L1 (D632): `&xs[a..b]` / `&mut xs[a..b]` is the view itself (`Slice` /
                // `SliceMut`), not a borrow of one.
                auto view = std::move(e->args[0]);
                view->span = e->span;
                const int access = e->text == "&mut" ? 1 : 0;
                e = std::move(view);
                subslice(e, expected, access);
                break;
            }
            allow_unsized = true;
            {
                PlaceMark operand{place_operands, e->args[0].get()};
                expression(e->args[0]);
            }
            allow_unsized = false;
            if (expected && expected->reference() && e->args[0]->type.form == Type::Owner &&
                *expected->element == *e->args[0]->type.element) {
                dereference_one(e->args[0]);
            }
            if (!e->args[0]->is_place) {
                s.fail("E0106", "a borrow requires an addressable place", e->span);
            }
            if (foreign_root(*e->args[0]) >= 0) {
                // Spec 14: no safe reference to foreign storage (its lifetime, aliasing and
                // synchronization are the C side's); a raw address is the explicit form.
                s.fail("E0601",
                       "a safe reference to C storage cannot be formed; take `&raw` / "
                       "`&raw mut` in an `unsafe { }` block",
                       e->span);
            }
            if (e->text == "&mut" && !e->args[0]->mutable_place && !mutable_index(*e->args[0])) {
                s.fail("E0104", "an exclusive borrow requires a mutable place", e->span);
            }
            refuse_packed_borrow(*e->args[0], "`" + e->text + "`");
            e->type =
                Type::compose(e->text == "&mut" ? Type::MutableReference : Type::SharedReference,
                              e->args[0]->type);
            // An explicit borrow of a fixed array forms a view of the same mutability where one
            // is expected: `&a` a Slice<T>, `&mut a` a SliceMut<T>.
            if (expected && expected->slice() && e->type.form == expected->form &&
                e->args[0]->type.form == Type::Array &&
                *e->args[0]->type.element == *expected->element->element) {
                e->type = *expected;
            }
            break;
        case Expr::RawAddress: {
            // Spec 15 Raw memory rule 2: safe, no reference made (the borrow engine checks
            // only the place's move state, D579). `&raw mut` needs a mutable place.
            {
                // `&raw *p` / `&raw (*p).f[i]`: the projected `*p` is no access (op 2 safe form);
                // an index operand (`&raw a[*p]`) still reads.
                Expr* projected = e->args[0].get();
                while (projected->kind == Expr::Member || projected->kind == Expr::Index) {
                    projected = projected->args[0].get();
                }
                const bool marked =
                    projected->kind == Expr::Dereference && raw_operands.insert(projected).second;
                struct Unmark {
                    std::unordered_set<const Expr*>& set;
                    const Expr* expr;
                    bool active;
                    ~Unmark() {
                        if (active) {
                            set.erase(expr);
                        }
                    }
                } unmark{raw_operands, projected, marked};
                PlaceMark operand{place_operands, e->args[0].get()};
                expression(e->args[0]);
            }
            const auto& place = *e->args[0];
            if (!place.is_place) {
                s.fail("E0836", "`&raw` operand is not a place", e->span);
            }
            refuse_bitfield_borrow(place, "`" + e->text + "`");
            const bool writable = e->text == "&raw mut";
            if (writable && !place.mutable_place && !mutable_index(*e->args[0])) {
                if (foreign_root(place) >= 0) {
                    s.fail("E0602", "`&raw mut` of read-only C storage (`extern C let`)", e->span);
                }
                s.fail("E0104", "`&raw mut` requires a mutable place", e->span);
            }
            e->type = Type::compose(writable ? Type::Pointer : Type::ConstPointer, place.type);
            // Catalogue A23: the address of an Indirect parameter's slot may escape the call.
            const Expr* root = &place;
            while ((root->kind == Expr::Member || root->kind == Expr::Index) &&
                   !root->args[0]->type.reference()) {
                root = root->args[0].get();
            }
            if (root->kind == Expr::Name && root->link_name.empty() && current_function) {
                for (auto& p : current_function->parameters) {
                    p.raw_address = p.raw_address || p.symbol == root->symbol;
                }
            }
            break;
        }
        case Expr::Dereference: {
            // `**p` reads through the reference stored at `*p`; no loan is copied out.
            PlaceMark operand{place_operands, e->args[0].get()};
            expression(e->args[0]);
        }
            if (e->args[0]->type.pointer()) {
                // Spec 15 Raw memory rule 3 / raw-memory.md op 2: `*p` as a place (read, write,
                // projection) is unsafe; `&raw *p` (and `&raw (*p).f`) only computes an address.
                if (unsafe_depth == 0 && !raw_operands.contains(e.get())) {
                    s.fail("E0830",
                           "dereferencing a raw pointer requires an `unsafe { }` block (the "
                           "pointer must be valid, aligned and point to a live value)",
                           e->span);
                }
                e->type = *e->args[0]->type.element;
                e->is_place = true;
                e->mutable_place = e->args[0]->type.form == Type::Pointer;
                raw_value_check(*e);
                break;
            }
            if (e->args[0]->type.interface_reference()) {
                s.fail("E0102",
                       "an interface reference " + display(e->args[0]->type) +
                           " has no readable referent; call its methods",
                       e->span);
            }
            if (!e->args[0]->type.reference() && e->args[0]->type.form != Type::Owner) {
                s.fail("E0102", "dereferencing requires a safe reference", e->span);
            }
            if (e->args[0]->type.form == Type::Owner) {
                auto value = std::move(e->args[0]);
                dereference_one(value);
                e = std::move(value);
                break;
            }
            e->type = *e->args[0]->type.element;
            e->is_place = true;
            e->mutable_place =
                e->args[0]->type.form == Type::MutableReference && !through_shared(*e->args[0]);
            break;
        case Expr::Move:
            expression(e->args[0]);
            if (!e->args[0]->type.copyable() && !e->args[0]->is_place) {
                s.fail("E0106", "move requires an existing noncopyable place", e->span);
            }
            e->type = e->args[0]->type;
            e->constant = e->args[0]->constant;
            e->floating_constant = e->args[0]->floating_constant;
            record_partial_move(*e->args[0]);
            break;
        case Expr::Null:
            if (!expected || expected->form != Type::Optional) {
                s.fail("E0102", "null requires an expected optional type", e->span);
            }
            e->type = *expected;
            break;
        case Expr::Present:
        case Expr::OptionalTest:
        case Expr::PointerMethod: // made from a checked Call / MethodCall, never re-checked
            throw std::logic_error("internal error: expression checked twice");
        case Expr::Integer:
            if (e->embed_pending) {
                // Only load_program reads embed files; a bare parse + check never does.
                s.fail("E0891", "@build::embed file not read here (no package load)", e->span);
            }
            if (e->literal == Expr::Literal::Bytes) {
                // L4: `@build::embed` bytes are a static read-only `Slice<u8>` view.
                e->type = embed_bytes_type();
            } else if (e->literal == Expr::Literal::Text) {
                // A string literal is a static view: typed without importing StringView.
                e->type = string_view_type(program);
            } else if (e->literal == Expr::Literal::CText || e->literal == Expr::Literal::WText) {
                // R6a.9f: a C string literal is a static CStr / WStr, no import needed
                // (SA.5: the lang item struct, its leaf auto-loaded by the parser).
                e->type =
                    lang_item_type(program, e->literal == Expr::Literal::CText ? Type::cstr_name
                                                                               : Type::wstr_name);
            } else if (e->literal != Expr::Literal::Number) {
                // The lexer already checked the scalar (E0008 / E0009); `text` is its value.
                e->type = Type{e->literal == Expr::Literal::Char ? "char" : "u8"};
                e->constant = integer(*e, Type{"u32"});
            } else if (expected && expected->floating()) {
                e->type = *expected;
                e->floating_constant = floating(*e, e->type);
            } else {
                e->type = expected && expected->integer() ? *expected : Type{"i32"};
                e->constant = integer(*e, e->type);
            }
            break;
        case Expr::Float:
            e->type = expected && expected->floating() ? *expected : Type{"f64"};
            e->floating_constant = floating(*e, e->type);
            break;
        case Expr::Boolean:
            e->type = Type{"bool"};
            e->constant = e->text == "true";
            break;
        case Expr::Name: {
            refuse_capture(e->text, e->span);
            if (auto* closure = capturing_closure(e->text, e->span)) {
                closure_value(e, *closure, expected);
                return;
            }
            if (variant_named(e->text, e->span, expected, e.get())) {
                e->kind = Expr::Variant;
                expression(e, expected);
                return;
            }
            if (auto* named = named_function_value(e->text, e->span)) {
                refuse_builtin_reference(*named, e->span);
                // R4d d2: a named function as a value is its `fn(..)` pointer.
                e->type = function_pointer_of(*named, e->span);
                index_call(*e, *named, false);
                e->link_name = named->link_name;
                e->symbol = -1;
                e->dyn_slot = Expr::fn_pointer_slot;
                e->is_place = false;
                e->mutable_place = false;
                break;
            }
            const auto& b = lookup(e->text, e->span);
            if (b.foreign && unsafe_depth == 0) {
                // Spec 14: C may alias or synchronize on it; reads and writes are unsafe.
                s.fail("E0601",
                       "access to C storage '" + e->text + "' requires an `unsafe { }` block",
                       e->span);
            }
            index_name(*e);
            e->type = b.type;
            e->symbol = b.id;
            e->constant = b.constant;
            e->floating_constant = b.floating_constant;
            e->link_name = b.link_name;
            e->is_place = true;
            e->mutable_place = b.mut;
            break;
        }
        case Expr::Initializer: {
            std::vector<bool> checked;
            auto inferred = infer_literal(e, expected, checked);
            if (!inferred && variant_named(e->text, e->span, expected, e.get())) {
                e->kind = Expr::Variant;
                expression(e, expected);
                return;
            }
            if (inferred) {
                e->type = std::move(*inferred);
            } else if (!e->text.empty()) {
                e->type = literal_type(*e, expected);
            } else if (expected) {
                e->type = *expected;
            } else {
                s.fail("E0102", "unnamed initializer requires an expected nominal struct type",
                       e->span);
            }
            auto found = program.structures->find(e->type.name);
            if (found == program.structures->end()) {
                s.fail("E0102", "initializer requires a nominal struct type", e->span);
            }
            const auto& structure = *found->second;
            index_initializer(*e);
            std::set<size_t> seen;
            for (size_t i = 0; i < e->args.size(); ++i) {
                probe_initializer(*e, i);
                auto [f, index] = field(e->type, e->field_names[i], e->args[i]->span);
                if (!seen.insert(index).second) {
                    s.fail("E0101", "duplicate initializer field '" + f->name + "'",
                           e->args[i]->span);
                }
                e->field_indices.push_back(index);
                if (i < checked.size() && checked[i]) {
                    coerce(e->args[i], f->type);
                } else {
                    expression(e->args[i], f->type);
                }
                if (!structure.c_union) {
                    bit_constant(layout::bit_width(*f), f->type, *e->args[i]); // L18
                }
            }
            if (structure.c_union) {
                // Spec section 15: a `c union` initializer names exactly one member (safe).
                if (e->args.size() != 1) {
                    s.fail("E0103",
                           "c union initializer must name exactly one member, got " +
                               std::to_string(e->args.size()),
                           e->span);
                }
                break;
            }
            for (size_t i = 0; i < structure.fields.size(); ++i) {
                if (!seen.contains(i)) {
                    s.fail("E0103",
                           "missing required initializer field '" + structure.fields[i].name + "'",
                           e->span);
                }
            }
            break;
        }
        case Expr::Member: {
            {
                PlaceMark base{place_operands, e->args[0].get()};
                expression(e->args[0]);
            }
            dereference(e->args[0]);
            auto [f, index] = field(e->args[0]->type, e->text, e->span);
            if (!c_union_type(program, e->args[0]->type)) {
                e->bit_width = layout::bit_width(*f); // H3.3a: a bitfield place
            }
            index_member(*e, *f);
            // H3.1b3 (spec section 15 C unions): a member read / write / borrow is unsafe;
            // nothing tracks the active member.
            if (c_union_type(program, e->args[0]->type)) {
                if (unsafe_depth == 0) {
                    s.fail("E0612",
                           "c union member '" + e->text +
                               "' access requires an `unsafe { }` block (no active member is "
                               "tracked)",
                           e->span);
                }
                e->union_member = true;
            }
            e->type = f->type;
            // H3.2a: a field of a packed record (or any place inside one) may sit below its
            // natural alignment.
            if (const auto* packed = packed_record(program, e->args[0]->type);
                packed || e->args[0]->packed_align != 0) {
                const uint64_t natural = natural_alignment(f->type);
                uint64_t align = natural;
                if (packed) {
                    align = layout::field_alignment(natural, *packed, *f, *program.target);
                }
                if (e->args[0]->packed_align != 0) {
                    align = std::min(align, e->args[0]->packed_align);
                }
                e->packed_align = align < natural ? align : 0;
            }
            e->field_indices.push_back(index);
            e->is_place = e->args[0]->is_place;
            e->mutable_place = e->args[0]->mutable_place;
            raw_value_check(*e);
            break;
        }
        case Expr::Call:
        case Expr::MethodCall: {
            // D671: a deferred const item's layout query folds like in a body.
            if (constant_initializer && e->kind == Expr::Call &&
                layout_query_name(program, unit, *e) && memory_intrinsic(e)) {
                break;
            }
            if (int_static(*e) && int_method(e)) {
                break; // H7.1 `T.from_be(v)` / `T.from_le_bytes(b)` ..
            }
            if (simd_static(*e) && simd_method(e)) {
                break; // H7.3 `f32x4.splat(x)` / `f32x4.from_array(a)`
            }
            if (constant_initializer && int_constant_call(e)) {
                break; // H7.1 `K.count_ones()` in a const initializer folds
            }
            if (constant_initializer) {
                // Signatures are not resolved yet while constants are checked: resolve the
                // callee name only, so unknown functions keep E0100.
                if (e->kind == Expr::Call && !local_root(e->text) &&
                    !find_function(e->text, e->span)) {
                    s.fail("E0100", "unknown function '" + e->text + "'", e->span);
                }
                s.fail("E0901",
                       "constant requires a scalar constant expression; function evaluation is "
                       "not implemented",
                       e->span);
            }
            if (e->kind == Expr::Call && e->text == "char.from_u32" && !local_root(e->text)) {
                // The one checked u32 -> char entry (D535): a Cast to char?, null when the value
                // is a surrogate or above 0x10FFFF.
                if (e->args.size() != 1) {
                    s.fail("E0102", "char.from_u32 takes one u32", e->span);
                }
                expression(e->args[0], Type{"u32"});
                if (const auto& value = e->args[0]->constant;
                    value && (*value > 0x10ffff || (*value >= 0xd800 && *value <= 0xdfff))) {
                    s.fail("E0501", "constant is not a Unicode scalar value", e->span);
                }
                e->kind = Expr::Cast;
                e->text.clear();
                e->type = Type::compose(Type::Optional, Type{"char"});
                e->cast_type = e->type;
                break;
            }
            if (retype_primitive(*e)) {
                // D556 / D687: unsafe retype. The caller promises `bytes` is UTF-8 (std's
                // `utf8::view` validates first); the StringView
                // shares the slice's {ptr, len}, so lowering is the identity Cast `bytes()` uses.
                if (unsafe_depth == 0) {
                    s.fail("E0830", "StringView.from_utf8_unchecked requires an `unsafe { }` block",
                           e->span);
                }
                if (e->args.size() != 1) {
                    s.fail("E0102", "StringView.from_utf8_unchecked takes one Slice<u8>", e->span);
                }
                expression(e->args[0], Type::compose(Type::SharedReference,
                                                     Type::array(Type{"u8"}, Type::unsized)));
                e->kind = Expr::Cast;
                e->text.clear();
                e->type = string_view_type(program);
                e->cast_type = e->type;
                // D776: the view keeps the slice's bytes and its loans (borrowing.cpp Cast).
                break;
            }
            if (e->kind == Expr::Call && (memory_intrinsic(e) || atomic_fence(e))) {
                break;
            }
            if (e->kind == Expr::Call && e->text == "static_assert" && !local_root(e->text)) {
                // D670: a module item or block statement only, never a value.
                if (e.get() != assert_statement) {
                    s.fail("E0102",
                           "static_assert is a module item or block statement, not an expression",
                           e->span);
                }
                // c-raw-mem-ed4: keep the folded condition for LSP hover; lowering reads only
                // the `true` constant.
                static_assertion(e, true);
                break;
            }
            if (e->kind == Expr::Call && e->text == "assert" && !local_root(e->text) &&
                !functions.contains("assert")) {
                assertion(e);
                break;
            }
            if (raw_view_call(*e)) {
                raw_view(e);
                break;
            }
            if (e->kind == Expr::Call) {
                refuse_capture(e->text, e->span);
            }
            if (e->kind == Expr::Call && e->args.empty() && constant_receiver(e->text)) {
                const auto dot = e->text.find_last_of('.');
                auto object = std::make_unique<Expr>();
                object->kind = Expr::Name;
                object->text = e->text.substr(0, dot);
                object->span = e->span;
                e->text = e->text.substr(dot + 1);
                e->kind = Expr::MethodCall;
                e->args.insert(e->args.begin(), std::move(object));
            }
            if (e->kind == Expr::Call && local_root(e->text) &&
                e->text.find('.') != std::string::npos) {
                auto dot = e->text.find_last_of('.');
                auto object = std::make_unique<Expr>();
                object->kind = Expr::Name;
                object->text = e->text.substr(0, dot);
                object->span = e->span;
                e->text = e->text.substr(dot + 1);
                e->kind = Expr::MethodCall;
                e->args.insert(e->args.begin(), std::move(object));
            }
            if (distinct_conversion(e)) {
                break;
            }
            if (int_method(e)) {
                break; // H7.1 integer bit / byte methods
            }
            if (simd_method(e)) {
                break; // H7.3 Simd lane methods
            }
            if (fn_pointer_call(e)) {
                break;
            }
            bool instance = e->kind == Expr::MethodCall;
            // A local with this name shadows the module function, but is not callable.
            for (auto i = scopes.rbegin(); i != scopes.rend(); ++i) {
                if (!instance && i->contains(e->text)) {
                    s.fail("E0102", "binding '" + e->text + "' is not callable", e->span);
                }
            }
            if (instance && (e->text == "as_ptr" || e->text == "as_mut_ptr")) {
                // H2.2c (D573): a view's data pointer, safe (no access). Slices only; an
                // array's first element is `&raw a[0]`.
                if (auto receiver_type = hint(e->args[0]);
                    receiver_type && receiver_type->slice()) {
                    const bool mut = e->text == "as_mut_ptr";
                    if (mut && receiver_type->form != Type::MutableReference) {
                        s.fail("E0102", "as_mut_ptr() needs a SliceMut<T>; use as_ptr()", e->span);
                    }
                    if (e->args.size() != 1 || e->type_args) {
                        s.fail("E0102", e->text + "() takes no arguments", e->span);
                    }
                    array_base(e->args[0]);
                    e->kind = Expr::PointerMethod;
                    e->type = Type::compose(mut ? Type::Pointer : Type::ConstPointer,
                                            *receiver_type->element->element);
                    e->is_place = false;
                    break;
                }
            }
            if (instance && atomic_method(e)) {
                break;
            }
            if (instance && pointer_method_info(e->text)) {
                if (auto receiver_type = hint(e->args[0]);
                    receiver_type && receiver_type->pointer()) {
                    pointer_method(e);
                    break;
                }
            }
            Function* function = nullptr;
            const auto builtin =
                instance ? array_method(hint(e->args[0]).value_or(Type{}), e->text) : std::nullopt;
            if (builtin && e->type_args) {
                s.fail("E0102", "'" + e->text + "' is not generic; drop the type arguments",
                       e->span);
            }
            if (builtin && e->text == "slice") {
                // L1 (D-C205): one way to slice; the method is gone, no compat.
                s.fail("E0102", "arrays and views have no method 'slice'; slice with `xs[a..b]`",
                       e->span);
            }
            if (builtin && (e->text == "bytes" || e->text == "byte_len")) {
                // A StringView accessor: a Cast node (no new node kind), lowered as the view
                // itself (`bytes`) or its length field (`byte_len`).
                if (e->args.size() != 1) {
                    s.fail("E0102", e->text + "() takes no arguments", e->span);
                }
                expression(e->args[0]);
                dereference(e->args[0]);
                e->kind = Expr::Cast;
                e->type = *builtin;
                break;
            }
            if (builtin) {
                if (e->args.size() != 1) {
                    s.fail("E0102", "len() takes no arguments", e->span);
                }
                array_base(e->args[0]);
                e->kind = Expr::Length;
                e->type = Type{"usize"};
                break;
            }
            const auto operator_method = operator_methods.find(e.get());
            const bool from_operator = operator_method != operator_methods.end();
            if (from_operator) {
                function = operator_method->second; // c7: the operand types chose it
                // A scalar receiver (`2.0 * v`, D735) types an untyped literal left operand.
                const Type& self = function->parameters[0].type;
                expression(e->args[0], self.form == Type::Named && self.numeric()
                                           ? std::optional<Type>{self}
                                           : std::optional<Type>{});
            } else if (instance) {
                expression(e->args[0]);
                function = any_method(e->args[0]->type, e->text, e->span);
                if (function && !function->receiver) {
                    s.fail("E0102", "a factory/static method requires a type-qualified call",
                           e->span);
                }
            } else {
                function = find_function(e->text, e->span);
                if (const auto* param = static_bound_param(e->text);
                    param && function && function->link_name.starts_with("crux_bound$")) {
                    e->cast_type = param->type; // R4-1: lowering picks T's fn per instance
                }
            }
            if (!function) {
                if (instance) {
                    probe_member(e->args[0]->type, e->text);
                } else {
                    probe_name(e->text);
                }
                s.fail("E0100", "unknown function '" + e->text + "'", e->span);
            }
            refuse_builtin_reference(*function, e->span);
            index_call(*e, *function, instance);
            auto& f = *function;
            if (f.unsafe_function && unsafe_depth == 0) {
                s.fail("E0830",
                       "call to unsafe function '" + e->text +
                           "' requires an `unsafe { }` block (the caller upholds its contract)",
                       e->span);
            }
            e->link_name = f.link_name;
            e->dyn_interface = f.dyn_interface;
            e->dyn_slot = f.dyn_slot;
            e->bound_interface = f.bound_interface;
            e->bound_arguments = f.bound_arguments;
            e->borrow_source = f.borrow_source;
            e->borrow_field = f.borrow_field;
            e->borrow_carried = f.borrow_carried;
            e->borrow_sources_more = f.borrow_sources_more;
            e->fresh_loan = f.fresh_loan;
            e->store_into = f.store_into;
            e->store_result = f.store_result;
            e->scoped_spawn = f.scoped_spawn;
            if (!f.parameters.empty() && f.parameters.back().params &&
                e->args.size() + 1 >= f.parameters.size()) {
                params_arguments(e, f);
            }
            if (f.c_variadic && e->args.size() > f.parameters.size()) {
                // H9.1a (spec 14): the fixed arguments as usual, the rest by E0870.
                for (size_t i = 0; i < f.parameters.size(); ++i) {
                    expression(e->args[i], f.parameters[i].type);
                }
                for (size_t i = f.parameters.size(); i < e->args.size(); ++i) {
                    variadic_argument(e->args[i]);
                }
                e->type = f.result;
                e->kind = Expr::Call;
                e->terminates = f.never_result;
                break;
            }
            if (e->args.size() != f.parameters.size()) {
                probe_arguments(e, instance);
                s.fail("E0102",
                       "wrong argument count for '" + e->text + "'" +
                           (f.c_variadic
                                ? " (expected at least " + std::to_string(f.parameters.size()) + ")"
                                : std::string()),
                       e->span);
            }
            Type result_type = f.result;
            if (e->type_args && f.generics.empty()) {
                s.fail("E0102", "'" + e->text + "' is not generic; drop the type arguments",
                       e->span);
            }
            if (!f.generics.empty()) {
                // D115: the body checked once at its definition; the call binds each type
                // parameter (explicit, expected type, arguments) and checks its bounds.
                const bool outer_operator = generic_operator;
                generic_operator = from_operator;
                result_type = generic_call(e, f, expected, instance);
                generic_operator = outer_operator;
                // R8.3 (S1): the closure literal `thread::scope` runs is a scope body (a closure
                // value from elsewhere is not: it may run under another scope).
                if (f.scope_entry && e->args.size() == 1 && e->args[0]->kind == Expr::Initializer &&
                    e->args[0]->type.form == Type::Named) {
                    if (const auto env = program.structures->find(e->args[0]->type.name.str());
                        env != program.structures->end() && env->second->closure) {
                        env->second->closure->scope_body = true;
                    }
                }
            } else {
                for (size_t i = 0; i < e->args.size(); ++i) {
                    if (instance && i == 0) {
                        receiver(e->args[i], f.parameters[i].type);
                    } else if (from_operator && f.parameters[i].type.reference()) {
                        // `a == b` passes `b` as `&b` (ops::Eq takes `other: &Self`).
                        // An already borrowed `b: &V` takes no pointee hint.
                        if (const auto given = hint(e->args[i]); given && given->reference()) {
                            expression(e->args[i]);
                        } else {
                            expression(e->args[i], *f.parameters[i].type.element);
                        }
                        receiver(e->args[i], f.parameters[i].type);
                    } else {
                        expression(e->args[i], f.parameters[i].type);
                    }
                }
            }
            if (unsafe_depth == 0 && e->args.size() > 1 && !f.parameters.empty() &&
                f.parameters[0].name == "self") {
                // D589: a safe write of a Linear value into a never-dropped Uninit would be a
                // safe forget (D584). Checked on the resolved function, so the method form
                // (`u.write(v)`) and the path form (`Uninit<T>.write(&mut u, v)`) both hit it.
                // SA.6 slice 3: keyed on the receiver's never-drop marker (the Uninit lang
                // item) and a by-value Linear argument, not on the name `Uninit.write`.
                auto base = e->args[0]->type;
                while (base.reference() || base.form == Type::Owner) {
                    base = Type(*base.element);
                }
                std::unordered_set<std::string> seen;
                const bool stores_linear =
                    base.traits && base.traits->never_drops &&
                    std::any_of(e->args.begin() + 1, e->args.end(), [&](const E& arg) {
                        return !arg->type.reference() && holds_linear(arg->type, seen);
                    });
                if (stores_linear) {
                    std::string message = "'";
                    message += f.name;
                    message += "' of a Linear value requires an `unsafe { }` block (the ";
                    message += "Uninit never drops it; assume_init must take it out, D589)";
                    s.fail("E0830", message, e->span);
                }
            }
            e->type = result_type;
            e->kind = Expr::Call;
            // H2.1d: a call to a `never` fn has no value (void) and ends reachability.
            e->terminates = f.never_result;
            break;
        }
        case Expr::Cast: {
            expression(e->args[0]);
            e->type = resolve_local(e->cast_type, e->span);
            {
                // R6a.7 slice 3 (spec 14): no unchecked `as` into or out of a c enum, nor from
                // one into a closed enum: E.from_raw(v) / e.raw() (+ a validating match).
                const auto* from = distinct_structure(program, e->args[0]->type);
                const auto* to = distinct_structure(program, e->type);
                if ((from && from->c_enum) || (to && to->c_enum)) {
                    s.fail(
                        "E0605",
                        "'as' does not convert a c enum; use " +
                            std::string(to && to->c_enum ? to->name + ".from_raw(v)" : "e.raw()") +
                            " (a closed enum needs a validating match)",
                        e->span);
                }
            }
            if (e->type.simd() || e->args[0]->type.simd()) {
                // H7.3 (spec SIMD rule 4): `v as Simd<U, N>` converts lane by lane with the
                // scalar `as` rules (checked per lane); another lane count is no conversion.
                const auto& from = e->args[0]->type;
                if (!e->type.simd() || !from.simd() || from.length != e->type.length) {
                    s.fail("E0102",
                           "'as' converts a Simd only to a Simd of the same lane count; found `" +
                               display_type(from) + "` as `" + display_type(e->type) +
                               "` (memory::bitcast reinterprets bits)",
                           e->span);
                }
                break;
            }
            if (e->type.character()) {
                s.fail("E0102", "'as char' is not a conversion; use char.from_u32(x): char? (D535)",
                       e->span);
            }
            if (e->args[0]->type.character() && !e->type.integer()) {
                s.fail("E0102", "a char converts only to integer types with 'as'", e->span);
            }
            if (!e->type.numeric() ||
                !(e->args[0]->type.numeric() || e->args[0]->type.character())) {
                s.fail("E0102", "'as' requires numeric types", e->span);
            }
            if (e->args[0]->constant) {
                auto value = *e->args[0]->constant;
                if (e->type.floating()) {
                    // D51: an integer that rounds to +-inf as f32 (|v| >= 2^128 - 2^103, only
                    // u128 reaches it) is out of range, as f64 -> f32 overflow is.
                    if (e->type.name == "f32" &&
                        (value >= f32_overflow_integer() || value <= -f32_overflow_integer())) {
                        s.fail("E0501", "constant integer-to-float cast is out of range", e->span);
                    }
                    e->floating_constant = integer_to_floating(value, e->type);
                    if (e->type.half() && std::isinf(*e->floating_constant)) {
                        s.fail("E0501", "constant integer-to-float cast is out of range", e->span);
                    }
                } else {
                    if (value < minimum(e->type) || value > maximum(e->type)) {
                        s.fail("E0501", "constant checked cast is out of range", e->span);
                    }
                    e->constant = value;
                }
            } else if (e->args[0]->floating_constant) {
                double value = *e->args[0]->floating_constant;
                if (e->type.integer()) {
                    if (!floating_in_integer_range(value, e->type)) {
                        s.fail("E0501",
                               "constant float-to-integer cast is non-finite or out of range",
                               e->span);
                    }
                    e->constant = static_cast<Wide>(value);
                } else {
                    const auto half = half_max(e->type);
                    if ((e->type.name == "f32" || half) && std::isfinite(value) &&
                        std::abs(value) >
                            half.value_or(static_cast<double>(std::numeric_limits<float>::max()))) {
                        s.fail("E0501", "constant floating cast is out of range", e->span);
                    }
                    e->floating_constant = round_floating(value, e->type);
                }
            }
            break;
        }
        case Expr::Unary: {
            if (e->text != "!" && operator_call(e, expected)) {
                break; // R4c c7: ops::Neg / ops::BitNot on a user type
            }
            Type target =
                e->text == "!" ? Type{"bool"}
                : expected && expected->numeric()
                    ? *expected
                    : hint(e->args[0]).value_or(Type{floating_literal(e->args[0]) ? "f64" : "i32"});
            if (e->text == "-" && e->args[0]->kind == Expr::Integer &&
                e->args[0]->literal == Expr::Literal::Number && target.integer()) {
                e->type = target;
                e->constant = integer(*e->args[0], target, true);
                e->args[0]->type = std::move(target);
                break;
            }
            expression(e->args[0], target);
            e->type = e->args[0]->type;
            if (e->type.simd()) {
                // H7.3 (spec SIMD rule 3): lane-wise `-` (checked on integer lanes), `-%` and
                // `~` (integer lanes).
                const Type& lane = *e->type.element;
                if (e->text == "!" || ((e->text == "~" || e->text == "-%") && !lane.integer())) {
                    s.fail("E0102",
                           "operator '" + e->text + "' does not apply to `" +
                               display_type(e->type) + "` lanes",
                           e->span);
                }
                break;
            }
            if (e->text == "!" && e->type.name != "bool") {
                s.fail("E0102", "logical negation requires bool", e->span);
            }
            if (e->text != "!" && e->text != "-%" && !e->type.numeric()) {
                s.fail("E0102", "numeric unary operator requires a number", e->span);
            }
            if (e->text == "~" && !e->type.integer()) {
                s.fail("E0102", "bitwise complement requires an integer", e->span);
            }
            if (e->text == "-%" && !e->type.integer()) {
                s.fail("E0102", "wrapping operator requires integers", e->span);
            }
            if (e->args[0]->floating_constant) {
                e->floating_constant = e->text == "-" ? -*e->args[0]->floating_constant
                                                      : *e->args[0]->floating_constant;
            }
            if (e->args[0]->constant) {
                Wide v = *e->args[0]->constant;
                if (e->text == "-" || e->text == "-%") {
                    v = fold(e->text, 0, v, e->type, e->span);
                } else if (e->text == "!") {
                    v = !v;
                } else if (e->text == "~") {
                    v = e->type.signed_int() ? ~v : (~v) & maximum(e->type);
                }
                e->constant = v;
            }
            break;
        }
        case Expr::Binary: {
            const auto& op = e->text;
            if (op == "+" &&
                (e->interpolation || text_operand(*e->args[0]) || text_operand(*e->args[1]))) {
                concatenate_text(e);
                break;
            }
            if (op == "??") {
                bool fallback_checked = false;
                if (e->args[0]->kind == Expr::Null) {
                    auto payload = expected;
                    if (!payload) {
                        expression(e->args[1]);
                        fallback_checked = true;
                        payload = e->args[1]->type;
                    }
                    if (payload->name == "void") {
                        s.fail("E0102", "null-default requires a payload value", e->span);
                    }
                    expression(e->args[0], Type::compose(Type::Optional, *payload));
                } else {
                    expression(e->args[0]);
                }
                if (e->args[0]->type.form != Type::Optional) {
                    s.fail("E0102", "null-default left operand must be optional", e->args[0]->span);
                }
                e->type = *e->args[0]->type.element;
                if (!fallback_checked) {
                    expression(e->args[1], e->type);
                }
                break;
            }
            if ((op == "==" || op == "!=") &&
                (e->args[0]->kind == Expr::Null || e->args[1]->kind == Expr::Null)) {
                size_t value_index = e->args[0]->kind == Expr::Null ? 1 : 0;
                expression(e->args[value_index]);
                if (e->args[value_index]->type.form != Type::Optional) {
                    s.fail("E0102", "null comparison requires an optional value", e->span);
                }
                auto value = std::move(e->args[value_index]);
                e->args.clear();
                e->args.push_back(std::move(value));
                e->kind = Expr::OptionalTest;
                e->type = Type{"bool"};
                break;
            }
            if (operator_call(e, expected)) {
                break; // R4c c7: a std::ops method call on a user type
            }
            bool logical = op == "&&" || op == "||";
            bool compare =
                op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=";
            bool shift = op == "<<" || op == ">>";
            auto a = hint(e->args[0]), b = hint(e->args[1]);
            {
                // fix-distinct-eq nit: look through references like operator_call (`&D == &D`).
                auto pointee = a ? a : b;
                while (pointee && pointee->reference()) {
                    pointee = *pointee->element;
                }
                if (const auto* d = distinct_structure(program, pointee.value_or(Type{}))) {
                    distinct_compare(e, *d, *pointee);
                    break;
                }
            }
            if (!compare && !logical && ((a && a->pointer()) || (b && b->pointer()))) {
                pointer_operator(e->span);
            }
            Type fallback{floating_literal(e->args[0]) || floating_literal(e->args[1]) ? "f64"
                                                                                       : "i32"};
            // c7 slice 5 (D738): an operand with no hint (a generic call `sum(f, f)`, result
            // `T.Output`) beside an untyped number literal is checked first and types the
            // literal (`sum(f, f) != 4.0` with f: f32 compares f32), instead of the f64 / i32
            // literal fallback.
            std::array<bool, 2> checked{};
            if (!logical && !a && !b && !(!compare && expected && expected->numeric())) {
                const auto number = [&](const E& x) {
                    return floating_literal(x) ||
                           (x->kind == Expr::Integer && x->literal == Expr::Literal::Number);
                };
                const bool first = number(e->args[0]), second = number(e->args[1]);
                // `1 + 2 == 3.0` and `id(2) == 2.0` have no hint only because their literals
                // default later; a pre-check would default them to i32 before the float literal
                // is seen (checkable_first).
                if (first != second && checkable_first(e->args[first ? 1 : 0])) {
                    const size_t other = first ? 1 : 0;
                    expression(e->args[other]);
                    checked[other] = true;
                    if (e->args[other]->type.numeric()) {
                        (other == 0 ? a : b) = e->args[other]->type;
                    }
                }
            }
            Type target = logical ? Type{"bool"}
                          : (!compare && expected && expected->numeric())
                              ? *expected
                              : a.value_or(b.value_or(fallback));
            if (!logical && !shift && a && b && a->integer() && b->integer() &&
                a->signed_int() == b->signed_int() && b->bits() > target.bits()) {
                target = *b;
            }
            if (!checked[0]) {
                expression(e->args[0], target);
            }
            if (!checked[1]) {
                expression(e->args[1], shift ? std::optional<Type>{} : std::optional<Type>{target});
            }
            if (e->args[0]->type.pointer() || e->args[1]->type.pointer()) {
                // Pointer compare = address compare (icmp on ptr, unsigned order; raw-memory.md
                // Provenance lowering). Both sides were checked against one pointer type.
                if (!compare) {
                    pointer_operator(e->span);
                }
                e->type = Type{"bool"};
                break;
            }
            if (e->args[0]->type.simd() || e->args[1]->type.simd()) {
                simd_binary(e, logical, compare, shift);
                break;
            }
            // `("a" + "b") + ("c" + "d")`: an operand only shows it is text once checked (a
            // parenthesised `+` chain folds to one literal), so the D601 fold runs here too.
            if (op == "+" && (e->args[0]->type.string_view() || e->args[1]->type.string_view())) {
                concatenate_text(e);
                break;
            }
            if (shift && !e->args[1]->type.integer()) {
                s.fail("E0102", "shift count must be an integer", e->args[1]->span);
            }
            if (logical && target.name != "bool") {
                s.fail("E0102", "logical operators require bool", e->span);
            }
            const bool wrapping = op == "+%" || op == "-%" || op == "*%";
            // One E0102 per operator: a wrapping operator on a non-integer reports only the
            // wrapping message, not the generic numeric / integers ones as well.
            if (target.character() && !logical) {
                if (!compare) {
                    s.fail("E0102", "char has no arithmetic; convert with 'as u32' (D534)",
                           e->span);
                }
            } else if (wrapping && !target.integer()) {
                s.fail("E0102", "wrapping operator requires integers", e->span);
            } else if (!logical &&
                       !(compare && (op == "==" || op == "!=") && target.name == "bool") &&
                       !target.numeric()) {
                s.fail("E0102", "operator requires numeric operands", e->span);
            } else if (target.floating() && !compare && op != "+" && op != "-" && op != "*" &&
                       op != "/") {
                s.fail("E0102", "operator requires integers", e->span);
            }
            e->type = logical || compare ? Type{"bool"} : target;
            if (e->args[0]->constant && e->args[1]->constant) {
                // A char compare folds as its u32 scalars.
                e->constant = fold(op, *e->args[0]->constant, *e->args[1]->constant,
                                   target.character() ? Type{"u32"} : target, e->span);
            }
            if (e->args[0]->floating_constant && e->args[1]->floating_constant) {
                double left = *e->args[0]->floating_constant,
                       right = *e->args[1]->floating_constant;
                if (compare) {
                    if (op == "==") {
                        e->constant = left == right;
                    } else if (op == "!=") {
                        e->constant = left != right;
                    } else if (op == "<") {
                        e->constant = left < right;
                    } else if (op == "<=") {
                        e->constant = left <= right;
                    } else if (op == ">") {
                        e->constant = left > right;
                    } else {
                        e->constant = left >= right;
                    }
                } else {
                    double value = op == "+"   ? left + right
                                   : op == "-" ? left - right
                                   : op == "*" ? left * right
                                               : left / right;
                    e->floating_constant = round_floating(value, target);
                }
            }
            break;
        }
        }
        if (e->type.form == Type::Array && e->type.length == Type::unsized && !unsized_allowed) {
            s.fail("E0102", "a slice's elements cannot be used as one value; index or borrow it",
                   e->span);
        }
        if (expected) {
            coerce(e, *expected);
        }
    }
    // R6a.4e (D850): the statement `[try] io::println($"..");` (any `@runtime::print` fn;
    // `discard`, `return` and a statement `match` scrutinee) becomes `{ var $printN =
    // $print_homeU.Printer.to(kind); [try] $printN.try_write($".."); }`: a hidden handler local
    // (the callee module's `fmt::Handler` type, SA.6 slice 2) takes the text through the handler
    // protocol (stack buffer, no heap). `$print_homeU` is a hidden alias of the callee's module,
    // so a bare `import std::io::println;` works too.
    size_t print_handlers = 0;
    // SA.6 slice 2 (D-C295): the stream kind fn `leaf` of `home` declares by
    // `@runtime::print("kind")` (the choice's index), none when it carries no such annotation.
    static std::optional<uint64_t> print_stream(const Module& home, const std::string& leaf) {
        const auto* entry = annotations::find("runtime", "print");
        for (const auto& f : home.functions) {
            if (f.name != leaf) {
                continue;
            }
            for (const auto& a : f.annotations) {
                if (a.space != "runtime" || a.name != "print" || !a.text || !entry) {
                    continue;
                }
                const auto at = std::ranges::find(entry->choices, std::string_view(*a.text));
                if (at != entry->choices.end()) {
                    return static_cast<uint64_t>(at - entry->choices.begin());
                }
            }
        }
        return std::nullopt;
    }
    // SA.6 slice 2 (D-C295): the one type of `home` conforming to `fmt::Handler` (its leaf
    // name), empty when there is none or more than one.
    std::string print_handler_type(const Module& home) const {
        const auto* marker = handler_marker();
        std::string found;
        size_t count = 0;
        const auto prefix = home.name + '.';
        for (const auto& [interface, key] : program.conformances) {
            if (interface != marker || !key.starts_with(prefix) ||
                key.find('.', prefix.size()) != std::string::npos) {
                continue;
            }
            found = key.substr(prefix.size());
            ++count;
        }
        return count == 1 ? found : std::string{};
    }
    bool print_statement(Stmt& st) {
        if ((st.kind != Stmt::Expression && st.kind != Stmt::Discard && st.kind != Stmt::Return &&
             st.kind != Stmt::Match) ||
            !st.expr) {
            return false;
        }
        E* slot = &st.expr;
        if (st.kind == Stmt::Match) {
            if (st.expr->kind != Expr::Match || st.expr->args.empty()) {
                return false;
            }
            slot = &st.expr->args[0];
        }
        if ((*slot)->kind == Expr::Try && (*slot)->args.size() == 1) {
            slot = &(*slot)->args[0];
        }
        Expr& call = **slot;
        if (call.kind != Expr::Call || call.args.size() != 1 || !text_operand(*call.args[0]) ||
            local_root(call.text)) {
            return false;
        }
        // SA.6 slice 2 (D-C295): the callee declares the rewrite: `@runtime::print("kind")` on a
        // shipped-std fn; its module's `fmt::Handler` type is the hidden local.
        const auto member = module_member(program, unit, call.text);
        if (!member) {
            return false;
        }
        const auto stream = print_stream(*member->first, member->second);
        const auto handler = stream ? print_handler_type(*member->first) : std::string{};
        if (handler.empty()) {
            return false;
        }
        std::string home;
        for (size_t i = 0; i < program.units.size(); ++i) {
            if (&program.units[i]->module == member->first && program.units[i]->shipped_std) {
                home = "$print_home" + std::to_string(i);
                unit.imports.try_emplace(home, i);
            }
        }
        if (home.empty()) {
            return false;
        }
        const auto kind = *stream;
        const Span span = call.span;
        const auto name = "$print" + std::to_string(print_handlers++);
        auto init = std::make_unique<Expr>();
        init->kind = Expr::Call;
        init->text = home + '.' + handler + ".to";
        init->module_segments = 1;
        init->span = span;
        init->args.push_back(handler_number(kind, span));
        auto binding = std::make_unique<Stmt>();
        binding->kind = Stmt::Binding;
        binding->span = span;
        binding->name = name;
        binding->mutable_binding = true;
        binding->expr = std::move(init);
        auto write = std::make_unique<Expr>();
        write->kind = Expr::Call;
        write->text = name + ".try_write";
        write->span = span;
        write->args.push_back(std::move(call.args[0]));
        *slot = std::move(write);
        Stmt block;
        block.kind = Stmt::Block;
        block.span = st.span;
        block.statements.push_back(std::move(binding));
        block.statements.push_back(std::make_unique<Stmt>(std::move(st)));
        st = std::move(block);
        return true;
    }
    // L1 slice 2: whether a struct type (an instance answers by its template) declares method
    // `name`, without the lookup's diagnostics.
    bool has_method(Type type, const std::string& name) {
        while (type.reference() || type.form == Type::Owner) {
            type = *type.element;
        }
        auto structure = program.structures->find(type.name);
        if (structure == program.structures->end()) {
            return false;
        }
        const auto* named =
            structure->second->instance_of ? structure->second->instance_of : structure->second;
        const auto qualified = named->name + '.' + name;
        for (const auto& target : program.units) {
            if (target->module.name != structure->second->module_name) {
                continue;
            }
            for (const auto& f : target->module.functions) {
                if (f.name == qualified) {
                    return true;
                }
            }
        }
        const auto* methods = structure->second->interface_methods.get();
        return methods && methods->contains(name);
    }
    static E method_call(E receiver, const std::string& method, Span span) {
        auto call = std::make_unique<Expr>();
        call->span = span;
        if (receiver->kind == Expr::Name) {
            call->kind = Expr::Call;
            call->text = receiver->text + "." + method;
        } else {
            call->kind = Expr::MethodCall;
            call->text = method;
            call->args.push_back(std::move(receiver));
        }
        return call;
    }
    // L1 slice 2 (D631, D-C265): the parser wrote `for (x in xs)` as the view index loop
    // `{ [let $aN = v;] let $sN = &xs[..]; var $iN: usize = 0; for (; $iN < $sN.len(); $iN += 1)
    // { let x = &$sN[$iN]; body } }`. `told` = the iterable's type. Arrays / views keep it. A
    // container with `as_slice()` (`as_mut_slice()` for `&mut xs`) keeps the index loop over
    // that view. Anything with `next()` (std::iter::Iterator), or with `iter()` / `iter_mut()`
    // giving one, becomes `{ .. var $sN = it; for (; true;) { if let x = $sN.next() { body }
    // else { break; } } }`, so labels / `continue` still target the loop.
    // L1 slice 5 (D631, D-C268): `for (x in r)` over a std::ops::Range / RangeInclusive value
    // counts a copy: `{ var $sN = r; for (; $sN.start < $sN.end; $sN.start += 1) { let x =
    // $sN.start; body } }` (`<=` for RangeInclusive), the same counting loop as `a..b`.
    void range_value_form(Stmt& st, size_t at, bool inclusive, bool borrowed) {
        auto& view = *st.statements[at];
        const Span head = view.span;
        const std::string counter = view.name;
        const auto range_field = [&](const char* name, Span span) {
            auto base = std::make_unique<Expr>();
            base->kind = Expr::Name;
            base->text = counter;
            base->span = span;
            auto member = std::make_unique<Expr>();
            member->kind = Expr::Member;
            member->text = name;
            member->span = span;
            member->args.push_back(std::move(base));
            return member;
        };
        view.mutable_binding = true;
        view.expr = std::move(view.expr->args[0]->args[0]);
        // `for (i in &r)` / a `&Range<T>` value: the counter is a copy of the range itself, so
        // `start` steps in the copy, never through the reference (E0104 otherwise).
        if (view.expr->kind == Expr::Borrow && view.expr->text == "&") {
            view.expr = std::move(view.expr->args[0]);
        } else if (borrowed) {
            auto dereference = std::make_unique<Expr>();
            dereference->kind = Expr::Dereference;
            dereference->span = view.expr->span;
            dereference->args.push_back(std::move(view.expr));
            view.expr = std::move(dereference);
        }
        st.statements.erase(st.statements.begin() + static_cast<std::ptrdiff_t>(at) + 1);
        auto& loop = *st.statements.back();
        auto compare = std::make_unique<Expr>();
        compare->kind = Expr::Binary;
        compare->text = inclusive ? "<=" : "<";
        compare->span = head;
        compare->args.push_back(range_field("start", head));
        compare->args.push_back(range_field("end", head));
        loop.condition = std::move(compare);
        loop.increment->place = range_field("start", head);
        auto& element = *loop.body->statements[0];
        element.expr = range_field("start", element.span);
        if (inclusive) {
            // HX1.4 (L627, L1636): a RangeInclusive value ending at the type max stops there.
            auto flag = inclusive_range_step(
                loop, [&](Span span) { return range_field("start", span); },
                [&](Span span) { return range_field("end", span); }, counter + "$g", head);
            st.statements.insert(st.statements.end() - 1, std::move(flag));
        }
    }
    void for_in_form(Stmt& st, size_t at, const std::optional<Type>& told) {
        st.for_in = false;
        if (!told) {
            return;
        }
        Type base = *told;
        while (base.reference() || base.form == Type::Owner) {
            base = *base.element;
        }
        if (base.form == Type::Array || base.form == Type::Parameter ||
            !program.structures->contains(base.name)) {
            return; // views, arrays and anything else keep the index form (its errors)
        }
        if (const Structure* range_type = program.structures->at(base.name);
            range_type->module_name == "std.ops") {
            const auto& declared = range_type->instance_of ? *range_type->instance_of : *range_type;
            const std::string_view declared_name = declared.name;
            if (declared_name == "Range" || declared_name == "RangeInclusive") {
                if (range_type->instance_args.size() != 1 ||
                    !range_type->instance_args[0].integer()) {
                    s.fail("E0102",
                           "a `for` over a range needs integer bounds, found " +
                               display_type(*told),
                           st.statements[at]->span);
                }
                range_value_form(st, at, declared_name == "RangeInclusive", told->reference());
                return;
            }
        }
        auto& view = *st.statements[at];
        auto& receiver = view.expr->args[0]->args[0];
        const Span head = view.span;
        const bool exclusive = st.for_exclusive;
        E iterator;
        E place; // `&mut w` over a ref-struct iterator: `w.next()` runs on the place itself
        if (has_method(base, "next")) {
            iterator = std::move(receiver);
            if (exclusive && base.ref_struct()) {
                // A reference to a ref struct cannot be bound (E0902), so no `$sN = &mut w`;
                // each step borrows `w` for its `next()` call only.
                place = std::move(iterator);
            } else if (exclusive) {
                auto borrow = std::make_unique<Expr>();
                borrow->kind = Expr::Borrow;
                borrow->text = "&mut";
                borrow->span = head;
                borrow->args.push_back(std::move(iterator));
                iterator = std::move(borrow);
            }
        } else if (const char* slice = exclusive ? "as_mut_slice" : "as_slice";
                   has_method(base, slice)) {
            view.expr = method_call(std::move(receiver), slice, head);
            return;
        } else if (const char* iter = exclusive ? "iter_mut" : "iter"; has_method(base, iter)) {
            iterator = method_call(std::move(receiver), iter, head);
        } else {
            s.fail("E0102",
                   "cannot iterate over " + display_type(*told) +
                       ": a `for` takes a range, an array, a view, a container with `" +
                       (exclusive ? "as_mut_slice" : "as_slice") +
                       "()` or a std::iter::Iterator (`next(self: &mut Self): Self.Item?`)",
                   head);
        }
        const std::string view_name = view.name;
        if (place) {
            // Drop the view and index bindings; the loop statement slides into `at`.
            const auto first = st.statements.begin() + static_cast<std::ptrdiff_t>(at);
            st.statements.erase(first, first + 2);
        } else {
            view.mutable_binding = true;
            view.expr = std::move(iterator);
            st.statements.erase(st.statements.begin() + static_cast<std::ptrdiff_t>(at) + 1);
        }
        auto& loop = *st.statements.back();
        auto truth = std::make_unique<Expr>();
        truth->kind = Expr::Boolean;
        truth->text = "true";
        truth->span = head;
        loop.condition = std::move(truth);
        loop.increment = nullptr;
        auto& body = *loop.body;
        auto element = std::move(body.statements[0]);
        auto user = std::move(body.statements[1]);
        auto step = std::make_unique<Stmt>();
        step->kind = Stmt::IfLet;
        step->name = element->name;
        step->span = {element->span.start, user->span.end};
        auto name = std::make_unique<Expr>();
        name->kind = Expr::Name;
        name->text = view_name;
        name->span = element->span;
        step->condition =
            method_call(place ? std::move(place) : std::move(name), "next", element->span);
        step->body = std::move(user);
        auto brk = std::make_unique<Stmt>();
        brk->kind = Stmt::Break;
        brk->span = head;
        auto stop = std::make_unique<Stmt>();
        stop->kind = Stmt::Block;
        stop->span = head;
        stop->statements.push_back(std::move(brk));
        step->otherwise = std::move(stop);
        body.statements.clear();
        body.statements.push_back(std::move(step));
    }
    bool statement(Stmt& st, bool own_scope = true) {
        if (print_statement(st)) {
            return statement(st, own_scope);
        }
        switch (st.kind) {
        case Stmt::Block: {
            if (own_scope) {
                scopes.emplace_back();
            }
            // Restored on every exit, a failed check (Stop) included (R2.5 debt row).
            const DepthRestore depth(unsafe_depth, unsafe_depth + (st.unsafe_block ? 1 : 0));
            bool returned = false;
            for (size_t i = 0; i < st.statements.size(); ++i) {
                if (st.for_in && i == 0 && !st.statements[0]->name.starts_with("$a")) {
                    for_in_form(st, 0, hint(st.statements[0]->expr->args[0]->args[0]));
                } else if (st.for_in && i == 1) {
                    for_in_form(st, 1, st.statements[0]->type);
                }
                auto& child = st.statements[i];
                bool r = statement(*child);
                returned = returned || r;
                if (st.range_for && i == 0 && st.statements[1]->kind == Stmt::Binding) {
                    // L1 (D-C264): a range `for` counts in one integer type; the second bound
                    // takes the first one's (the parser puts a literal bound second).
                    if (!child->type.integer()) {
                        s.fail("E0102",
                               "a range `for` needs integer bounds, found " +
                                   display_type(child->type),
                               child->span);
                    }
                    if (!st.statements[1]->annotation) {
                        st.statements[1]->annotation = child->type;
                    }
                }
            }
            if (own_scope) {
                scopes.pop_back();
            }
            return returned;
        }
        case Stmt::Binding:
            if (st.annotation) {
                st.annotation = resolve_local(*st.annotation, st.span);
            }
            expression(st.expr, st.annotation);
            st.type = st.expr->type;
            if (st.destructure) {
                check_destructure(st);
            }
            // DF.3b slice 7 (D769): a local may hold a reference to a borrow-carrying value
            // (`let rr = &r`); each use of rr reads r's loans (borrow_cfg referents). Nested
            // forms (`(&R)?`, `&R[2]`, `& &R`) stay E0902 (D745: two-level loans at the top).
            if (references_borrowing(st.type) && !(st.type.reference() && st.type.element &&
                                                   !references_borrowing(*st.type.element))) {
                s.fail("E0902", "a reference to a ref struct can only be held at the top level",
                       st.span);
            }
            st.symbol = bind(st.name, st.type, st.mutable_binding, st.span);
            break;
        case Stmt::Expression:
            assert_statement = st.expr.get();
            expression(st.expr);
            assert_statement = nullptr;
            if (st.expr->type.contains_result()) {
                s.fail("E0301",
                       "a result must be handled, propagated, returned, or explicitly discarded",
                       st.span);
            } else if (st.expr->type.contains_linear()) {
                fail_unconsumed(st.expr->type, "a linear value is never consumed", st.span);
            }
            // H2.1d: a statement call to a `never` fn ends the path, like `while (true)`.
            return st.expr->kind == Expr::Call && st.expr->terminates;
        case Stmt::Discard:
            expression(st.expr);
            // R4-4: a destructuring `let` end marker ends its value (fields moved out).
            if (!st.destructure_end && st.expr->type.contains_linear()) {
                // DF.4a (spec 9 Linear): only a move ends a linear value.
                fail_unconsumed(st.expr->type, "`discard` cannot end a linear value", st.span);
            }
            break;
        case Stmt::Match:
            check_match(*st.expr, {}, true);
            if (st.expr->type.contains_result()) {
                s.fail("E0301", "the result of this match must be handled or explicitly discarded",
                       st.span);
            } else if (st.expr->type.contains_linear()) {
                fail_unconsumed(st.expr->type, "the linear value of this match is never consumed",
                                st.span);
            }
            return st.expr->terminates;
        case Stmt::Defer:
            expression(st.expr);
            if (st.expr->type.contains_result()) {
                s.fail("E0303", "a deferred call cannot be fallible", st.span);
            }
            if (st.expr->kind != Expr::Call) {
                s.fail("E0106", "defer requires one call expression", st.span);
            }
            break;
        case Stmt::Assign: {
            {
                PlaceMark target{place_operands, st.place.get()};
                expression(st.place);
            }
            if (!st.place->is_place) {
                s.fail("E0106", "assignment requires an addressable place", st.place->span);
            }
            // c7 slice 4: `a[i] = v` / `a[i] op= v` write through `a.index_mut(i)`.
            if (!st.place->mutable_place && !mutable_index(*st.place)) {
                const Expr* root = st.place.get();
                while ((root->kind == Expr::Member || root->kind == Expr::Index) &&
                       !root->args[0]->type.reference()) {
                    root = root->args[0].get();
                }
                if (root->kind == Expr::Dereference &&
                    root->args[0]->type.form == Type::ConstPointer) {
                    s.fail("E0104", "cannot write through a `const T*`; use a `T*`",
                           st.place->span);
                }
                if (foreign_root(*st.place) >= 0) {
                    s.fail("E0602",
                           "cannot assign to read-only C storage (`extern C let`); declare it "
                           "`extern C var`",
                           st.place->span);
                }
                if (root->kind == Expr::Name && root->link_name.starts_with("crux_static_")) {
                    // H4.3 (spec 4): no `static mut`; T's own API mutates it.
                    s.fail("E0862",
                           "a static is never assigned; mutate it through its type's API "
                           "(`Atomic`, `Mutex`, ..)",
                           st.place->span);
                }
                s.fail("E0104", "cannot assign through an immutable place", st.place->span);
            }
            st.type = st.place->type;
            // DF.2 (D128): a borrow stored through a reference to a ref struct may carry only
            // the loans the referent already holds there; borrowing.cpp checks it (E0204).
            st.value_first = through_index_mut(st.place.get());
            if (st.op != "=") {
                auto bin = std::make_unique<Expr>();
                bin->kind = Expr::Binary;
                bin->text = st.op.substr(0, st.op.size() - 1);
                bin->span = st.span;
                auto name = std::make_unique<Expr>();
                name->kind = Expr::PlaceValue;
                name->type = st.type;
                name->span = st.span;
                bin->args.push_back(std::move(name));
                bin->args.push_back(std::move(st.expr));
                st.expr = std::move(bin);
            }
            expression(st.expr, st.type);
            // `f |= x` on a c enum: distinct_compare wrapped the Binary back into the enum type
            // (checked above). The compound statement (borrowing, lowering) reads args[1] of a
            // Binary and the old value from the place, so it keeps the repr-typed Binary: the
            // same IR integer as the enum.
            if (st.op != "=" && st.expr->kind == Expr::PointerMethod &&
                st.expr->text == "distinct_repr" && st.expr->args[0]->kind == Expr::Binary) {
                st.expr = std::move(st.expr->args[0]);
            }
            if (st.value_first && st.op != "=" && st.expr->kind == Expr::Call) {
                st.expr->operands_first = true; // `a[i] op= v` on a user type: v before the place
            }
            bit_constant(st.place->bit_width, st.type, *st.expr);
            break;
        }
        case Stmt::Return:
            if (current_function && current_function->never_result) {
                s.fail("E0815", "a `never` function cannot return", st.span);
            }
            if (wrap_return(st)) {
                return statement(st);
            }
            if (st.expr) {
                expression(st.expr, result);
            } else if (result.name != "void") {
                s.fail("E0102", "return requires a " + result.name + " value", st.span);
            }
            return true;
        case Stmt::If: {
            expression(st.condition, Type{"bool"});
            bool a = statement(*st.body), b = st.otherwise ? statement(*st.otherwise) : false;
            return a && b;
        }
        case Stmt::IfLet: {
            expression(st.condition);
            const auto& scrutinee = st.condition->type;
            // Spec l.263: a borrowed scrutinee (`&opt`, `&mut opt`, or any `&T?` / `&mut T?`
            // value) binds the payload as `&T` / `&mut T`; a value scrutinee binds it by value.
            const bool borrowed =
                scrutinee.reference() && scrutinee.element->form == Type::Optional;
            if (scrutinee.form != Type::Optional && !borrowed) {
                s.fail("E0102", "if let requires an optional scrutinee", st.condition->span);
            }
            scopes.emplace_back();
            st.type = borrowed ? Type::compose(scrutinee.form, *scrutinee.element->element)
                               : *scrutinee.element;
            charge_value_results(program, s, st.type, st.span);
            st.symbol = bind(st.name, st.type, false, st.span);
            bool a = statement(*st.body, false);
            scopes.pop_back();
            bool b = st.otherwise ? statement(*st.otherwise) : false;
            return a && b;
        }
        case Stmt::While:
        case Stmt::For: {
            scopes.emplace_back();
            if (st.init) {
                statement(*st.init);
            }
            if (st.condition) {
                expression(st.condition, Type{"bool"});
            }
            if (!st.label.empty()) {
                for (const auto& frame : loop_breaks) {
                    if (frame.label == st.label) {
                        s.fail("E0911",
                               "label '" + st.label + "' shadows the label of an enclosing loop",
                               st.span);
                    }
                }
            }
            loop_breaks.push_back({false, false, st.label});
            statement(*st.body);
            if (st.increment) {
                statement(*st.increment);
            }
            const bool broke = loop_breaks.back().broke;
            const bool used = loop_breaks.back().label_used;
            loop_breaks.pop_back();
            if (!st.label.empty() && !used) {
                s.fail("E0912",
                       "label '" + st.label +
                           "' is never used; remove it or name it in a 'break' / 'continue'",
                       st.span);
            }
            scopes.pop_back();
            // Only a literal `while (true)` (parentheses allowed) without a break targeting it
            // never completes normally; other constant conditions are not inferred.
            return st.kind == Stmt::While && st.condition && st.condition->kind == Expr::Boolean &&
                   st.condition->text == "true" && !broke;
        }
        case Stmt::Break:
        case Stmt::Continue:
            if (loop_breaks.empty()) {
                s.fail("E0105", "break/continue requires an enclosing loop", st.span);
            }
            if (st.label.empty()) {
                st.loop_depth = -1;
                if (st.kind == Stmt::Break) {
                    loop_breaks.back().broke = true;
                }
                break;
            }
            {
                size_t target = loop_breaks.size();
                while (target > 0 && loop_breaks[target - 1].label != st.label) {
                    --target;
                }
                if (target == 0) {
                    s.fail("E0910", "no enclosing loop is labeled '" + st.label + "'", st.span);
                }
                auto& frame = loop_breaks[target - 1];
                frame.label_used = true;
                if (st.kind == Stmt::Break) {
                    frame.broke = true;
                }
                st.loop_depth = static_cast<int>(target - 1);
            }
            break;
        }
        return false;
    }

    // Editor resolution index (optional). When program.resolutions is set, use sites are linked
    // to the declarations selected above; recording never fails or changes checking.
    std::map<int, SymbolReference> binding_declarations;
    static std::vector<std::string> path_parts(const std::string& name) {
        std::vector<std::string> parts;
        size_t start = name.starts_with('.') ? 1 : 0;
        while (start <= name.size()) {
            const auto dot = name.find('.', start);
            parts.push_back(name.substr(start, dot - start));
            if (dot == std::string::npos) {
                break;
            }
            start = dot + 1;
        }
        return parts;
    }
    const Unit* unit_named(const std::string& module_name) const {
        for (const auto& candidate : program.units) {
            if (candidate->module.name == module_name) {
                return candidate.get();
            }
        }
        return nullptr;
    }
    template <typename Declaration>
    const Unit* unit_owning(const Declaration& declaration,
                            std::vector<Declaration> Module::* members) const {
        for (const auto& candidate : program.units) {
            const auto& list = candidate->module.*members;
            if (!list.empty() && &declaration >= list.data() &&
                &declaration < list.data() + list.size()) {
                return candidate.get();
            }
        }
        return nullptr;
    }
    void index_link(Span use, SymbolReference target) {
        if (!program.resolutions || use.end <= use.start) {
            return;
        }
        target.file = s.path;
        target.span = use;
        program.resolutions->references.push_back(std::move(target));
    }
    std::optional<SymbolReference> index_nominal(const std::string& name) {
        Module* target = &module;
        auto member = name;
        if (auto selected = module_member(program, unit, name)) {
            target = selected->first;
            member = selected->second;
        } else if (name.find('.') != std::string::npos) {
            return {};
        }
        if (const auto alias = visible_alias(program, unit, name); alias && alias->alias.resolved) {
            return describe(alias->owner, alias->alias);
        }
        const auto key = target->name + '.' + member;
        if (auto found = program.structures->find(key); found != program.structures->end()) {
            if (const auto* owner = unit_named(found->second->module_name)) {
                return describe(*owner, *found->second);
            }
        }
        if (auto found = program.enumerations->find(key); found != program.enumerations->end()) {
            if (const auto* owner = unit_named(found->second->module_name)) {
                return describe(*owner, *found->second);
            }
        }
        return {};
    }
    // Links every qualifier of `name` (modules, then types) and returns the identifier spans.
    std::vector<Span> index_qualifiers(const std::string& name, Span span) {
        auto segments = path_spans(s.text, span.start, span.end);
        const auto parts = path_parts(name);
        if (segments.size() == parts.size() + 1 &&
            s.text.compare(segments.front().start, segments.front().end - segments.front().start,
                           "new") == 0) {
            segments.erase(segments.begin());
        }
        // The root of an expanded `local.field` path carries the whole path span; keep its prefix.
        if (segments.size() > parts.size()) {
            const auto gap_start = segments[parts.size() - 1].end;
            const auto gap = s.text.substr(gap_start, segments[parts.size()].start - gap_start);
            if (gap.find(':') == std::string::npos) {
                segments.resize(parts.size());
            }
        }
        if (segments.size() != parts.size()) {
            return {};
        }
        for (size_t i = 0; i < parts.size(); ++i) {
            const auto& segment = segments[i];
            // c-raw-mem-ed4: `Self.make(..)` in a method was rewritten to the owner (D482); the
            // `Self` segment links to it. A single-segment `Self { .. }` literal never gets here
            // (a lone `Self` segment is refused by the `i + 1 == parts.size()` rule below); it is
            // linked outside index_qualifiers.
            if ((segment.end - segment.start != parts[i].size() ||
                 s.text.compare(segment.start, segment.end - segment.start, parts[i]) != 0) &&
                (i + 1 == parts.size() ||
                 s.text.compare(segment.start, segment.end - segment.start, "Self") != 0)) {
                return {};
            }
        }
        std::string prefix;
        for (size_t i = 0; i + 1 < parts.size(); ++i) {
            prefix += (i ? "." : "") + parts[i];
            if (local_root(prefix)) {
                break;
            }
            if (auto* target = exact_module(program, unit, prefix)) {
                if (const auto* owner = unit_named(target->name)) {
                    index_link(segments[i], describe_module(*owner));
                }
            } else if (auto nominal = index_nominal(prefix)) {
                index_link(segments[i], std::move(*nominal));
            }
        }
        return segments;
    }
    void index_binding(const std::string& name, const Type& type, bool mut, Span span, int id) {
        if (!program.resolutions) {
            return;
        }
        if (scopes.size() == 1) {
            for (const auto& constant : module.constants) {
                if (constant.name == name) {
                    binding_declarations[id] = describe(unit, constant);
                }
            }
            return;
        }
        const auto at = identifier_span(s.text, span, name);
        if (at.end <= at.start) {
            return;
        }
        SymbolReference declaration;
        declaration.kind = SymbolReference::Local;
        declaration.target = s.path;
        declaration.declaration = at;
        declaration.detail = std::string(mut ? "var " : "let ") + name + ": " + display_type(type);
        index_link(at, declaration);
        binding_declarations[id] = std::move(declaration);
    }
    void index_name(const Expr& e) {
        if (!program.resolutions) {
            return;
        }
        const auto segments = index_qualifiers(e.text, e.span);
        if (segments.empty()) {
            return;
        }
        if (e.text.find('.') == std::string::npos) {
            for (auto scope = scopes.rbegin(); scope != scopes.rend(); ++scope) {
                if (auto found = scope->find(e.text); found != scope->end()) {
                    if (auto declared = binding_declarations.find(found->second.id);
                        declared != binding_declarations.end()) {
                        index_link(segments.back(), declared->second);
                    }
                    return;
                }
            }
        }
        if (auto selected = module_member(program, unit, e.text)) {
            for (const auto& constant : selected->first->constants) {
                if (constant.name == selected->second) {
                    if (const auto* owner = unit_owning(constant, &Module::constants)) {
                        index_link(segments.back(), describe(*owner, constant));
                    }
                }
            }
        }
    }
    void index_member(const Expr& e, const Field& f) {
        if (!program.resolutions || e.args.empty()) {
            return;
        }
        Span at = member_after(s.text, e.args[0]->span.end);
        if (e.args[0]->span.start == e.span.start && e.args[0]->span.end == e.span.end) {
            // Expanded `local.field.field` path: every node shares the whole path span.
            size_t depth = 0;
            for (const Expr* node = &e; node;
                 node = node->args.empty() ? nullptr : node->args[0].get()) {
                if (node->kind == Expr::Member) {
                    ++depth;
                } else if (node->kind == Expr::Name) {
                    break;
                }
            }
            const auto segments = path_spans(s.text, e.span.start, e.span.end);
            at = depth < segments.size() ? segments[depth] : Span{};
        }
        auto found = program.structures->find(e.args[0]->type.name);
        if (found == program.structures->end()) {
            return;
        }
        if (const auto* owner = unit_named(found->second->module_name)) {
            index_link(at, describe(*owner, *found->second, f));
        }
    }
    void index_call(const Expr& e, const Function& f, bool instance) {
        if (!program.resolutions) {
            return;
        }
        if (const auto bound = bound_requirements.find(&f); bound != bound_requirements.end()) {
            // A bound call links to the interface requirement (the LSP adds the impls); a static
            // `T.make(..)` / `T.I.make(..)` (R4-1 slice 3) on its last path segment.
            const auto segments = path_spans(s.text, e.span.start, e.span.end);
            const auto at = instance && !e.args.empty() && e.args[0]->span.end < e.span.end
                                ? member_after(s.text, e.args[0]->span.end)
                            : segments.empty() ? Span{}
                                               : segments.back();
            index_link(at, describe(*bound->second.first, *bound->second.second));
            return;
        }
        const auto* owner = unit_owning(f, &Module::functions);
        if (!owner) {
            return;
        }
        if (instance && !e.args.empty() && e.args[0]->span.end < e.span.end) {
            index_link(member_after(s.text, e.args[0]->span.end), describe(*owner, f));
            return;
        }
        const auto segments = instance ? path_spans(s.text, e.span.start, e.span.end)
                                       : index_qualifiers(e.text, e.span);
        if (!segments.empty()) {
            index_link(segments.back(), describe(*owner, f));
        } else if (!instance && f.method_type) {
            if (const auto at = on_type_member(e.span, f.name.substr(f.name.rfind('.') + 1));
                at.end > at.start) {
                index_link(at, describe(*owner, f));
                index_generic_type_path(e);
            }
        }
    }
    // `m::Pair<u8>.make()`: path_spans stops at `<`, so index_qualifiers never matched; link the
    // module and type segments before the type args (c-raw-mem-ed2, `memory::Uninit<u32>.new()`).
    void index_generic_type_path(const Expr& e) {
        const auto segments = path_spans(s.text, e.span.start, e.span.end);
        const auto parts = path_parts(e.text);
        if (segments.empty() || segments.size() + 1 != parts.size()) {
            return;
        }
        std::string prefix;
        std::vector<std::string> names;
        for (size_t i = 0; i < segments.size(); ++i) {
            const auto& segment = segments[i];
            names.push_back(s.text.substr(segment.start, segment.end - segment.start));
            // c-raw-mem-ed4: `Twin<u8>.make()` was rewritten to the alias target (D483); the
            // type segment keeps its spelling, so it links to the alias.
            if (names.back() != parts[i] && i + 1 != segments.size()) {
                return;
            }
        }
        for (size_t i = 0; i < segments.size(); ++i) {
            prefix += (i ? "." : "") + names[i];
            if (local_root(prefix)) {
                return;
            }
            if (auto* target = exact_module(program, unit, prefix)) {
                if (const auto* owner = unit_named(target->name)) {
                    index_link(segments[i], describe_module(*owner));
                }
            } else if (auto nominal = index_nominal(prefix)) {
                index_link(segments[i], std::move(*nominal));
            }
        }
    }
    // `Pair<u8, u64>.make(..)` / `m::Pair<u8>.make(..)` (c5 slice 3): path_spans stops at `<`,
    // so the method is the member right after the type args' closing `>` (c-generic-methods).
    Span on_type_member(Span span, const std::string& name) const {
        const auto& text = s.text;
        const auto end = std::min(span.end, text.size());
        int depth = 0;
        for (size_t i = span.start; i < end; ++i) {
            const char c = text[i];
            if (c == '<') {
                ++depth;
            } else if (c == '>' && depth > 0) {
                if (--depth != 0) {
                    continue;
                }
                size_t at = i + 1;
                while (at < end && (text[at] == ' ' || text[at] == '\t' || text[at] == '\n')) {
                    ++at;
                }
                if (at >= end || text[at] != '.') {
                    return {};
                }
                ++at;
                while (at < end && (text[at] == ' ' || text[at] == '\t' || text[at] == '\n')) {
                    ++at;
                }
                const auto finish = at + name.size();
                const bool ident_after =
                    finish < end &&
                    (std::isalnum(static_cast<unsigned char>(text[finish])) || text[finish] == '_');
                if (finish <= end && text.compare(at, name.size(), name) == 0 && !ident_after) {
                    return {at, finish};
                }
                return {};
            } else if (depth == 0 && (c == '(' || c == '{' || c == ';')) {
                return {};
            }
        }
        return {};
    }
    void index_initializer(const Expr& e) {
        if (!program.resolutions) {
            return;
        }
        auto found = program.structures->find(e.type.name);
        if (found == program.structures->end()) {
            return;
        }
        const auto* owner = unit_named(found->second->module_name);
        if (!owner) {
            return;
        }
        if (!e.text.empty()) {
            const auto segments = index_qualifiers(e.text, e.span);
            if (!segments.empty()) {
                // `P { .. }` with `type P = Point;` names the alias, as a type position does.
                const auto alias = visible_alias(program, unit, e.text);
                auto target = alias && alias->alias.resolved ? describe(alias->owner, alias->alias)
                                                             : describe(*owner, *found->second);
                // c-c5g-ed (D485, D-C101): a bare generic literal `Pair { a: 1 as u8, b: 2 }`
                // hovers the instance its fields inferred (`struct Pair<u8, i32>`), built from
                // the instance's own args (c-unsafe-ed: nested `Pair<Holder<u8>, i32>` too).
                const auto& args = found->second->instance_args;
                if (!alias && found->second->instance_of && !args.empty() &&
                    e.text.find('<') == std::string::npos &&
                    target.detail.find('<') == std::string::npos) {
                    std::string shown = "<";
                    for (size_t i = 0; i < args.size(); ++i) {
                        shown += (i ? ", " : "") + display_type(args[i]);
                    }
                    target.detail += shown + '>';
                }
                index_link(segments.back(), std::move(target));
            }
        }
        for (size_t i = 0; i < e.args.size() && i < e.field_names.size(); ++i) {
            const auto at = identifier_before(s.text, e.args[i]->span.start, ':');
            for (const auto& field : found->second->fields) {
                if (field.name == e.field_names[i] && at.end - at.start == field.name.size() &&
                    s.text.compare(at.start, at.end - at.start, field.name) == 0) {
                    index_link(at, describe(*owner, *found->second, field));
                }
            }
        }
    }
    void index_variant(const std::string& text, Span span, const Enumeration& enumeration,
                       size_t variant) {
        if (!program.resolutions || enumeration.type.form == Type::Result) {
            return;
        }
        const auto* owner = unit_named(enumeration.module_name);
        const auto segments = index_qualifiers(text, span);
        if (owner && !segments.empty()) {
            index_link(segments.back(), describe(*owner, enumeration, variant));
        }
    }

    // Completion probe hooks (D207): called on lookup failure paths before the failure reports.
    // A type-qualifier (`Struct`, `m::Enum`, an alias of either) as a nominal key; empty if none.
    std::string probe_nominal(const std::string& name) {
        if (const auto alias = visible_alias(program, unit, name); alias && alias->alias.resolved) {
            return alias->alias.resolved->name;
        }
        Module* target = &module;
        auto member = name;
        if (auto selected = module_member(program, unit, name)) {
            target = selected->first;
            member = selected->second;
        } else if (name.find('.') != std::string::npos) {
            return {};
        }
        return target->name + '.' + member;
    }
    // A name or call path that failed to resolve.
    void probe_name(const std::string& name) {
        auto* probe = open_probe(program, unit, name);
        if (!probe) {
            return;
        }
        const auto dot = name.find_last_of('.');
        if (dot == std::string::npos) {
            probe->kind = CompletionProbe::Scope;
            std::set<std::string> seen;
            // scopes[0] holds module constants; the editor lists module items itself.
            for (size_t i = scopes.size(); i-- > 1;) {
                for (const auto& [local, binding] : scopes[i]) {
                    if (!seen.insert(local).second) {
                        continue;
                    }
                    auto declared = binding_declarations.find(binding.id);
                    probe->locals.push_back(
                        {local, declared != binding_declarations.end()
                                    ? declared->second.detail
                                    : std::string(binding.mut ? "var " : "let ") + local + ": " +
                                          display_type(binding.type)});
                }
            }
            return;
        }
        const auto prefix = name.substr(0, dot);
        if (const auto* target = exact_module(program, unit, prefix)) {
            probe->kind = CompletionProbe::Module;
            probe->module = target->name;
            return;
        }
        const auto key = probe_nominal(prefix);
        if (program.enumerations->contains(key)) {
            probe->kind = CompletionProbe::Variant;
            probe->type = key;
        } else if (program.structures->contains(key)) {
            probe->kind = CompletionProbe::TypeMember;
            probe->type = key;
        }
    }
    // `value.probe` / `value.probe()`: members of the value's (dereferenced) type.
    void probe_member(Type type, const std::string& name) {
        auto* probe = open_probe(program, unit, name);
        if (!probe) {
            return;
        }
        while (type.reference() || type.form == Type::Owner) {
            type = *type.element;
        }
        probe->kind = CompletionProbe::Member;
        probe->array = type.form == Type::Array;
        probe->type =
            program.structures->contains(type.name) ? std::string(type.name) : display_type(type);
    }
    // Signature help (D234) re-analyzes the text with the call being typed closed, so the outer
    // calls around it have too few arguments. In a probe analysis the arguments of a call with
    // the wrong argument count are still checked (their errors dropped), so a nested call is
    // indexed before the count error ends the declaration.
    void probe_arguments(E& e, bool instance) {
        if (!program.resolutions || !program.resolutions->probing || program.units.empty() ||
            program.units.front().get() != &unit) {
            return;
        }
        for (size_t i = instance ? 1 : 0; i < e->args.size(); ++i) {
            // A Stop mid-argument (a match arm's scope, a loop, a slice base) must not leak
            // into the next argument.
            const Unwind restore(*this);
            try {
                expression(e->args[i]);
            } catch (const Stop&) { // NOLINT(bugprone-empty-catch): errors dropped on purpose
            }
        }
    }
    void probe_variant(const Enumeration& enumeration, const std::string& name) {
        if (auto* probe = open_probe(program, unit, name)) {
            probe->kind = CompletionProbe::Variant;
            probe->type = enumeration.type.name;
        }
    }
    void probe_initializer(const Expr& e, size_t field) {
        if (auto* probe = open_probe(program, unit, e.field_names[field])) {
            probe->kind = CompletionProbe::InitializerField;
            probe->type = e.type.name;
            for (size_t i = 0; i < e.field_names.size(); ++i) {
                if (i != field) {
                    probe->given.push_back(e.field_names[i]);
                }
            }
        }
    }

  public:
    Checker(Program& program, Unit& unit)
        : s(*unit.source), module(unit.module), unit(unit), program(program) {}
    // Runs before signatures resolve (units deps first) so array lengths can name constants
    // declared anywhere in a module or in its imports. Forward const-to-const references stay
    // unsupported.
    void constants() {
        for (auto& f : module.functions) {
            // A parser placeholder (D227) registers poisoned: calls to it abort silently.
            if (!f.destructor_target.empty() || (f.poisoned && !f.placeholder)) {
                continue;
            }
            if (!recover(s, [&] {
                    // A real function takes a placeholder's name over (D227).
                    // IS1 A6: a qualified member keys by name + qualifier.
                    const auto key = f.conformance_qualifier ? qualified_member_name(f) : f.name;
                    if (const auto found = functions.find(key);
                        found != functions.end() && !found->second->placeholder) {
                        s.fail("E0101", "duplicate function '" + key + "'", f.span);
                    }
                    // D670: `static_assert` names the assertion in both forms (spec section 13).
                    if (f.name == "static_assert") {
                        s.fail("E0101", "'static_assert' is reserved for static assertions",
                               f.span);
                    }
                    functions[key] = &f;
                })) {
                f.poisoned = true;
            }
        }
        for (auto& c : module.constants) {
            // D671: a layout query needs struct fields resolved: checked after signatures.
            if (!c.placeholder && !c.poisoned && holds_layout_query(*c.expr)) {
                late_constants.push_back(&c);
                late_names.insert(c.name);
                c.late = true;
                continue;
            }
            check_constant(c);
        }
        // Unused aliases still report cycles and bounds; importers find them resolved. A
        // failure poisons the alias (resolve_alias).
        for (auto& alias : module.aliases) {
            if (!alias.poisoned) {
                recover(s, [&] { resolve_alias(program, unit, alias); });
            }
        }
    }
    void check_constant(Constant& c) {
        if (!c.placeholder && (c.poisoned || recover(s, [&] { constant(c); }))) {
            return;
        }
        // Still bound, so uses abort silently instead of reporting an unknown name.
        c.poisoned = true;
        constant_initializer = false;
        if (!scopes.back().contains(c.name)) {
            scopes.back()[c.name] = {c.type, -1, false, {}, {}, c.link_name, true};
        }
    }
    // D671: const items whose initializer holds memory::size_of / align_of / offset_of, checked
    // once struct fields and instances resolve (array lengths and signatures cannot name them).
    std::vector<Constant*> late_constants;
    // A const naming a late const is late too, kept in module order (forward const-to-const
    // references stay unsupported), so a chain folds in dependency order.
    std::unordered_set<std::string> late_names;
    // D690: a late const of an imported module (`d::SZ`, an item import) makes this one late
    // too; imports check first (constants() and layout_constants() run deps first).
    bool names_imported_late_constant(const Expr& e) {
        const auto selected = module_member(program, unit, e.text);
        if (!selected || selected->first == &module || !selected->first->constant_index) {
            return false;
        }
        const Constant* found = find_constant(*selected->first, selected->second);
        return found && found->late;
    }
    bool holds_layout_query(const Expr& e) {
        if (layout_query_name(program, unit, e) ||
            (e.kind == Expr::Name &&
             (late_names.contains(e.text) || names_imported_late_constant(e)))) {
            return true;
        }
        return std::any_of(e.args.begin(), e.args.end(),
                           [&](const E& arg) { return arg && holds_layout_query(*arg); });
    }
    void layout_constants() {
        for (Constant* c : late_constants) {
            check_constant(*c);
        }
        late_constants.clear();
    }
    // H4.3 (spec 12 rule 8, memory-model.md F): T must be Share and the initializer constant
    // (E0862). Fills what lowering emits: the byte image (empty = all zero: .bss), size,
    // alignment (`@layout::align` raises it) and placement (an InteriorMut inside = writable).
    void static_value(GlobalDeclaration& g) {
        // R8.5: a `thread_local static` is never shared (each thread has its own copy), but no
        // thread-exit destructor runs, so its type has no cleanup.
        if (g.per_thread && g.type.needs_cleanup()) {
            s.fail("E0862",
                   "thread_local static type '" + display_type(g.type) +
                       "' needs cleanup; no destructor runs at thread exit",
                   g.span);
        }
        if (!g.per_thread && !marker_type(program, g.type, true)) {
            s.fail("E0862",
                   "static type '" + display_type(g.type) + "' is not Share" +
                       marker_failure_tail(program, g.type, true) +
                       "; wrap the state in a synchronized type (`Atomic`, `Mutex`)",
                   g.span);
        }
        lowering::IrTypes types;
        std::set<std::string> open;
        const auto laid = laid_out(types, program, g.type, open);
        if (!laid) {
            s.fail("E0862", "static type '" + display_type(g.type) + "' has no fixed layout",
                   g.span);
        }
        g.size = types.alloc_size(*laid);
        g.align = std::max<uint64_t>(types.alignment(*laid), 1);
        for (const auto& a : g.annotations) {
            if (a.space == "layout" && a.name == "align" && a.number) {
                g.align = std::max<uint64_t>(g.align, *a.number);
            }
        }
        g.writable = g.type.traits && g.type.traits->interior;
        g.image.assign(g.size, '\0');
        static_image(g.initializer, g.type, 0, g);
        if (std::ranges::all_of(g.image, [](char byte) { return byte == 0; })) {
            g.image.clear();
        }
    }
    // R8.5 (D878): std constructors a static may call until `const fn` (D-H4.6). Their value
    // is all zero bytes except `payload` (when named), a field laid out like the one argument.
    struct ConstConstructor {
        std::string_view module, name, payload;
    };
    static constexpr std::array<ConstConstructor, 5> const_constructors{{
        {"std.cell", "Cell", "inner"},
        {"std.sync", "Mutex", "value"},
        {"std.sync", "Once", ""},
        {"std.sync", "Condvar", ""},
        {"std.thread", "MainThread", "value"},
    }};
    // The type a `T.new(..)` callee / `T { .. }` literal names: generic arguments and module
    // path dropped (`sync::Mutex<i32>.new` -> `Mutex`); empty for a callee not ending `.new`.
    static std::string spelled_type(const std::string& text, bool callee) {
        std::string head = text;
        if (callee) {
            const auto dot = head.rfind('.');
            if (dot == std::string::npos || head.compare(dot + 1, std::string::npos, "new") != 0) {
                return {};
            }
            head.resize(dot);
        }
        head = head.substr(0, head.find('<'));
        const auto cut = head.find_last_of(".:");
        return cut == std::string::npos ? head : head.substr(cut + 1);
    }
    // R8.5 (D878): the aggregate forms of a static initializer: a struct literal (every field,
    // each visible here), an array literal / `[v; N]`, and the std constructors above. False
    // when `init` is none of them.
    bool static_aggregate(E& init, const Type& type, uint64_t offset, GlobalDeclaration& g) {
        lowering::IrTypes types;
        std::set<std::string> open;
        if ((init->kind == Expr::ArrayLiteral || init->kind == Expr::ArrayRepeat) &&
            type.form == Type::Array && type.element && type.length != Type::unsized) {
            const auto element = laid_out(types, program, *type.element, open);
            const uint64_t width = element ? types.alloc_size(*element) : 0;
            if (init->kind == Expr::ArrayLiteral) {
                if (init->args.size() != type.length) {
                    s.fail("E0102",
                           "array literal has " + std::to_string(init->args.size()) +
                               " elements; expected " + std::to_string(type.length),
                           init->span);
                }
                for (size_t i = 0; i < init->args.size(); ++i) {
                    static_image(init->args[i], *type.element, offset + i * width, g);
                }
            } else {
                const LocalNames locals = local_names();
                if (fold_length(program, unit, *init->count, &locals) != type.length) {
                    s.fail("E0102",
                           "repeat literal count must equal the array length " +
                               std::to_string(type.length),
                           init->count->span);
                }
                static_image(init->args[0], *type.element, offset, g);
                for (uint64_t i = 1; i < type.length && width > 0; ++i) {
                    std::memcpy(g.image.data() + offset + i * width, g.image.data() + offset,
                                width);
                }
            }
            return true;
        }
        if (type.form != Type::Named ||
            (init->kind != Expr::Initializer && init->kind != Expr::Call)) {
            return false;
        }
        const auto found = program.structures->find(type.name);
        if (found == program.structures->end() || found->second->c_union) {
            return false;
        }
        const Structure& record = *found->second;
        const Structure& own = record.instance_of ? *record.instance_of : record;
        if (spelled_type(init->text, init->kind == Expr::Call) != own.name) {
            return false;
        }
        const auto laid = laid_out(types, program, type, open);
        const auto field_at = [&](std::string_view name) {
            for (size_t i = 0; i < record.fields.size(); ++i) {
                if (record.fields[i].name == name) {
                    return i;
                }
            }
            return record.fields.size();
        };
        if (init->kind == Expr::Call) {
            for (const auto& known : const_constructors) {
                if (own.module_name != known.module || own.name != known.name ||
                    init->args.size() != (known.payload.empty() ? 0U : 1U)) {
                    continue;
                }
                if (!known.payload.empty()) {
                    const size_t at = field_at(known.payload);
                    static_image(init->args[0], record.instance_args.at(0),
                                 offset + lowering::field_offset(types, *laid, {at}), g);
                }
                return true;
            }
            return false;
        }
        std::vector<bool> given(record.fields.size(), false);
        for (size_t i = 0; i < init->field_names.size(); ++i) {
            const auto& name = init->field_names[i];
            const size_t at = field_at(name);
            if (at == record.fields.size() || given[at]) {
                s.fail("E0102",
                       "struct '" + own.name + "' has no field '" + name + "' to initialize here",
                       init->args[i]->span);
            }
            if (!record.fields[at].public_symbol && own.module_name != unit.module.name) {
                s.fail("E0111", "field '" + name + "' of '" + own.name + "' is private",
                       init->args[i]->span);
            }
            given[at] = true;
            static_image(init->args[i], record.fields[at].type,
                         offset + lowering::field_offset(types, *laid, {at}), g);
        }
        for (size_t i = 0; i < given.size(); ++i) {
            if (!given[i]) {
                s.fail("E0102", "missing field '" + record.fields[i].name + "' in initializer",
                       init->span);
            }
        }
        return true;
    }
    // Writes the constant `init` of `type` into `g.image` at `offset`. `Atomic.new(c)` /
    // `InteriorMut.new(c)` are compiler-known constant constructors until `const fn` (D-H4.6):
    // their one field holds `c` at offset 0.
    void static_image(E& init, const Type& type, uint64_t offset, GlobalDeclaration& g) {
        if (static_aggregate(init, type, offset, g)) {
            return;
        }
        if (init->kind == Expr::Call && init->args.size() == 1 && type.form == Type::Named) {
            const auto found = program.structures->find(type.name);
            if (found != program.structures->end() && !found->second->instance_args.empty()) {
                const auto* own =
                    found->second->instance_of ? found->second->instance_of : found->second;
                const bool known =
                    (own->module_name == "std.atomic" && own->name == "Atomic") ||
                    (is_memory_module(own->module_name) && own->name == "InteriorMut");
                const auto dot = init->text.rfind('.');
                const auto head =
                    dot == std::string::npos ? std::string{} : init->text.substr(0, dot);
                const auto leaf =
                    head.substr(head.rfind('.') == std::string::npos ? 0 : head.rfind('.') + 1);
                if (known && dot != std::string::npos &&
                    init->text.compare(dot + 1, std::string::npos, "new") == 0 &&
                    leaf == own->name) {
                    static_image(init->args[0], found->second->instance_args[0], offset, g);
                    return;
                }
            }
        }
        if (composite_value(*init)) {
            s.fail("E0901",
                   "this static initializer is not implemented yet; use scalars, const items, "
                   "struct / array literals of them, `Atomic.new(c)`, `InteriorMut.new(c)` or "
                   "a std lock constructor",
                   init->span);
        }
        constant_initializer = true;
        expression(init, type);
        constant_initializer = false;
        if (init->kind == Expr::Null && type.null_niche()) {
            return; // H4.2c: a niche None is one null (all-zero) word
        }
        lowering::IrTypes types;
        std::set<std::string> open;
        const auto laid = laid_out(types, program, type, open);
        const uint64_t width = laid ? types.alloc_size(*laid) : 0;
        if (offset + width > g.image.size()) {
            s.fail("E0862", "static initializer does not fit its type", init->span);
        }
        if (init->constant) {
            const Wide value = *init->constant;
            for (uint64_t i = 0; i < width && i < 32; ++i) {
                g.image[offset + i] =
                    static_cast<char>(static_cast<unsigned>(value >> (8 * i)) & 0xFFU);
            }
        } else if (init->floating_constant) {
            const double value = *init->floating_constant;
            if (width == 4) {
                const auto narrow = static_cast<float>(value);
                std::memcpy(g.image.data() + offset, &narrow, sizeof narrow);
            } else if (width == 8) {
                std::memcpy(g.image.data() + offset, &value, sizeof value);
            }
        } else {
            s.fail("E0862",
                   "static initializer is not constant; use literals, const items, "
                   "`Atomic.new(c)` or `InteriorMut.new(c)`",
                   init->span);
        }
    }
    void constant(Constant& c) {
        if (functions.contains(c.name)) {
            s.fail("E0101", "constant conflicts with function '" + c.name + "'", c.span);
        }
        c.type = resolve_type(program, unit, c.type, c.span);
        if (c.type.contains_ref_struct()) {
            s.fail("E0207", "a ref struct cannot be stored in a global", c.span);
        } else if (c.type.contains_borrow()) {
            s.fail("E0204", "borrowed references cannot be stored in globals", c.span);
        }
        // This pass runs before struct fields and enum payloads resolve, so composite
        // values would report misleading type errors: they are unsupported in constants.
        if (c.type.form != Type::Named || c.type.bits() == 0 ||
            (composite_value(*c.expr) && !holds_layout_query(*c.expr))) {
            s.fail("E0901",
                   "constant requires a scalar constant expression; composite constants are "
                   "not implemented",
                   c.span);
        }
        constant_initializer = true;
        expression(c.expr, c.type);
        constant_initializer = false;
        if (!c.expr->constant && !c.expr->floating_constant) {
            s.fail("E0901",
                   "constant requires a scalar constant expression; function evaluation is not "
                   "implemented",
                   c.span);
        }
        c.symbol = bind(c.name, c.type, false, c.span, c.expr->constant, c.expr->floating_constant);
        scopes.back()[c.name].link_name = c.link_name;
    }
    // Bodies, one recovery each (D201): a failed body restores the checker's block state and
    // the next function starts clean. Functions whose signature failed are skipped.
    void run(bool executable) {
        if (executable) {
            recover(s, [&] {
                auto it = functions.find("main");
                if (it == functions.end()) {
                    s.fail(
                        "E0107",
                        "executable requires fn main() or fn main(): i32 (either may add fails E)",
                        {0, 0});
                }
                auto& f = *it->second;
                if (f.poisoned) {
                    throw Poisoned{};
                }
                if (!f.parameters.empty() || !f.generics.empty() ||
                    (f.result.name != "void" && f.result.name != "i32")) {
                    s.fail("E0107",
                           "main must take no parameters and return void or i32 (either may add "
                           "fails E)",
                           f.span);
                }
            });
        }
        for (auto& g : module.globals) {
            if (g.is_static && !g.poisoned && !recover(s, [&] { static_value(g); })) {
                g.poisoned = true;
            }
        }
        // A body-scoped probe recheck (D270) checks only the root body holding the cursor.
        auto* index = program.resolutions;
        const bool focused = index && index->probing && index->probe_focus &&
                             !program.units.empty() && &unit == program.units[0].get();
        for (auto& f : module.functions) {
            // A body the parser resynced (D227) lost statements: checking it would report
            // their missing bindings, so only its signature is checked.
            if (f.builtin && !unit.shipped_std) {
                // SA.6 slice 3 (D-C296): the compiler provides only std's builtins.
                s.fail("E0801", "@runtime::builtin attaches to fn declarations in shipped std",
                       f.span);
            }
            if (!unit.shipped_std) {
                // SA.6 slice 2 (D-C295): print handler binding is std's too.
                for (const auto& a : f.annotations) {
                    if (a.space == "runtime" && a.name == "print") {
                        s.fail("E0801",
                               "@runtime::print attaches to fn declarations in shipped std",
                               a.span);
                    }
                }
            }
            if (f.poisoned || f.partial_body || f.c_abi == Function::CAbi::Extern || f.builtin) {
                continue; // R6a.1: an `extern C fn` (or a builtin) has no body to check
            }
            if (focused && !(f.body && f.body->span.start <= *index->probe_focus &&
                             *index->probe_focus <= f.body->span.end)) {
                ++index->probe_bodies_skipped;
                continue;
            }
            const Unwind restore(*this);
            recover(s, [&] { body(f); });
        }
        if (!focused) {
            for (auto& assertion : module.static_asserts) {
                const Unwind restore(*this);
                recover(s, [&] { static_assertion(assertion.expr, true); });
            }
        }
    }
    void body(Function& f) {
        // R4d d3: a capturing closure's body checks only after its literal rewrote it (the
        // enclosing body runs first); a literal that never checked has reported its error.
        if (f.closure && !f.closure_rewritten) {
            if (!f.closure_scanned) {
                std::vector<std::string> rebound;
                f.closure_scanned = true;
                scan_closure(f, rebound, [&](const std::string& inner) {
                    return capturing_closure(inner, f.span);
                });
            }
            if (!f.closure_captures.empty()) {
                return;
            }
        }
        // D115: a generic body checks once, here, with its parameters opaque.
        const TypeParameters generic_scope(program, f);
        scope_floor = scopes.size();
        scopes.emplace_back();
        result = f.result;
        current_function = &f;
        // An unsafe fn body is not an unsafe block (D556); the caller's depth comes back after.
        const DepthRestore depth(unsafe_depth, 0);
        for (auto& p : f.parameters) {
            p.symbol = bind(p.name, p.type, p.mutable_binding, p.span);
        }
        bool returns = statement(*f.body, false);
        current_function = nullptr;
        if (f.never_result && !returns) {
            s.fail("E0815",
                   "a `never` function can reach the end of its body; end every path in a call to "
                   "a `never` function or a literal while (true) without break",
                   f.span);
        }
        if (f.result.name != "void" && !returns) {
            s.fail("E0108",
                   "non-void function must return on every path (only a literal while "
                   "(true) without break never completes)",
                   f.span);
        }
        scopes.pop_back();
    }
};
// The semantic phases of check(), in order. Each walks every unit (declaration order or
// dependency order) before the next starts.
class Phases {
    Program& program;
    bool executable;
    // Editor root recheck (D241): every phase visits units[0] only.
    bool root_only;
    std::vector<std::unique_ptr<Checker>> checkers;
    // Owning indirection breaks layout recursion; direct by-value cycles remain invalid.
    std::set<std::string> active;
    // The units a phase visits, in declaration (index) order or in dependency order.
    std::vector<size_t> units_in_index_order() const {
        std::vector<size_t> indices;
        for (size_t i = 0;
             i < (root_only ? std::min<size_t>(1, program.units.size()) : program.units.size());
             ++i) {
            indices.push_back(i);
        }
        return indices;
    }
    std::vector<size_t> units_in_order() const {
        return root_only ? std::vector<size_t>{0} : program.order;
    }
    // Program::checking_unit for one unit loop iteration (instances' root_made).
    struct Visiting {
        Program& program;
        const Unit* outer;
        Visiting(Program& p, const Unit* unit) : program(p), outer(p.checking_unit) {
            program.checking_unit = unit;
        }
        Visiting(const Visiting&) = delete;
        Visiting& operator=(const Visiting&) = delete;
        ~Visiting() {
            program.checking_unit = outer;
        }
    };

    // Declarations poisoned so far, and how many propagate() has seen.
    size_t poisonings = 0, propagated = 0;
    // R6a.1 (spec 14): every C function's symbol over the whole program (final linker names).
    std::unordered_map<std::string, std::string> c_symbols;
    // A C function's name is its linker symbol: ASCII C identifier only (no module punctuation,
    // no `$`, no non-ASCII, which a linker or header would mangle or misread), not a method, not
    // generic, one definition / declaration per symbol, never the runtime's names (E0611).
    // R6a.8: `@link::name("sym")` makes `sym` the symbol (same rules); the Crux name is then
    // any plain identifier, still no method.
    void c_symbol(Unit& unit, const Function& f) {
        const bool plain =
            f.destructor_target.empty() && f.name.find_first_of(".$") == std::string::npos;
        c_symbol_name(unit, f.link_name, f.span, plain, "function");
        if (!f.generics.empty()) {
            unit.source->fail("E0609", "a C function cannot be generic", f.span);
        }
    }
    // R6a.8: the `@link::name("sym")` text among `annotations`, else `name`.
    static std::string link_symbol(const std::vector<BuiltinAnnotation>& annotations,
                                   const std::string& name) {
        for (const auto& a : annotations) {
            if (a.space == "link" && a.name == "name" && a.text) {
                return *a.text;
            }
        }
        return name;
    }
    // R6a.7 slice 4: a function's or an `extern C let / var`'s C symbol (`what` names it).
    void c_symbol_name(Unit& unit, const std::string& name, Span span, bool plain,
                       const std::string& what) {
        const bool identifier = !name.empty() &&
                                !std::isdigit(static_cast<unsigned char>(name[0])) &&
                                std::ranges::all_of(name, [](char c) {
                                    const auto u = static_cast<unsigned char>(c);
                                    return u < 0x80 && (std::isalnum(u) || c == '_');
                                });
        if (!identifier || !plain) {
            unit.source->fail("E0603",
                              "a C " + what + " needs a plain ASCII C identifier as its name; '" +
                                  name + "' is not one (no methods, `$`, `.` or non-ASCII)",
                              span);
        }
        // R6a.3: std's own backends read runtime state through `crux_rt_*` (runtime/args.c).
        const bool runtime_hook = unit.shipped_std && name.starts_with("crux_rt_");
        if (name == "main" || (name.starts_with("crux_") && !runtime_hook)) {
            unit.source->fail("E0611",
                              "C symbol '" + name +
                                  "' conflicts with the Crux runtime (`main`, `crux_*` reserved)",
                              span);
        }
        const auto [found, fresh] = c_symbols.emplace(name, unit.module.name);
        if (!fresh) {
            unit.source->fail("E0611",
                              "duplicate C symbol '" + name + "' (also declared in module " +
                                  found->second + ")",
                              span);
        }
    }
    // R6a.7 slice 4 (spec 14 Foreign storage): an `extern C let / var` names a C object of a
    // C-compatible type: a C scalar (not native `bool`), raw / C fn / nullable pointer, c enum,
    // a sized `c struct` / `c union`, `i128` / `u128`, or a fixed array of those (E0609). Its
    // name is the C symbol (E0603 / E0611 as for functions).
    // H4.3 (spec 12 rule 8): a static's type; Share and the initializer are checked with the
    // module's bodies (Checker::static_value), once traits settle.
    void static_signature(Unit& unit, GlobalDeclaration& g, size_t index) {
        g.unit = index;
        g.type = resolve_type(program, unit, *g.annotation, g.span);
        if (g.type.contains_ref_struct()) {
            unit.source->fail("E0207", "a ref struct cannot be stored in a static", g.span);
        } else if (g.type.contains_borrow()) {
            unit.source->fail("E0204", "borrowed references cannot be stored in a static", g.span);
        }
    }
    void c_storage(Unit& unit, GlobalDeclaration& g) {
        g.link_name = link_symbol(g.annotations, g.name);
        c_symbol_name(unit, g.link_name, g.span, true, "global");
        const Type& spelled = *g.annotation;
        g.type = resolve_type(program, unit, spelled, g.span);
        if (!c_storage_fits(g.type, spelled)) {
            unit.source->fail("E0609",
                              "type '" + display(g.type) +
                                  "' cannot be the type of C storage; use C scalars (`c_int`, "
                                  "..), `c_bool`, raw pointers, c enum / c struct / c union or "
                                  "fixed arrays of them",
                              g.span);
        }
        for (const auto& annotation : g.annotations) {
            g.dllimport =
                g.dllimport || (annotation.space == "link" && annotation.name == "dllimport");
        }
    }
    bool c_storage_fits(const Type& resolved, const Type& written) {
        if (resolved.form == Type::Array) {
            return resolved.length != Type::unsized && resolved.element &&
                   c_storage_fits(*resolved.element, written.form == Type::Array && written.element
                                                         ? *written.element
                                                         : written);
        }
        const bool native_bool =
            written.form == Type::Named && !written.args && written.name == "bool";
        const bool scalar = resolved.form == Type::Named && !resolved.character() &&
                            resolved.bits() != 0 && resolved.bits() <= 128;
        if ((scalar && !native_bool) || resolved.pointer() || resolved.c_fn_pointer() ||
            c_nullable(resolved) || c_distinct_value(program, resolved)) {
            return true;
        }
        if (c_record(program, resolved)) {
            lowering::IrTypes types;
            std::set<std::string> open;
            const auto laid = laid_out(types, program, resolved, open);
            return !laid || types.alloc_size(*laid) != 0;
        }
        return false;
    }
    // Spec 14 allowed ABI elements (R6a.1 subset): fixed-width integers / floats, target C
    // scalars, `c_bool`, raw pointers; a void (or `never`) result. `written` = the parsed
    // parameter types then the result, before resolution: a written native `bool` is refused.
    void c_signature(Unit& unit, const Function& f, const std::vector<Type>& written) {
        const auto check = [&](const Type& resolved, const Type& spelled, Span span, bool result) {
            const bool native_bool =
                spelled.form == Type::Named && !spelled.args && spelled.name == "bool";
            const bool scalar = resolved.form == Type::Named && !resolved.character() &&
                                resolved.bits() != 0 && resolved.bits() <= 64;
            if ((scalar && !native_bool) || resolved.pointer() || resolved.c_fn_pointer() ||
                c_nullable(resolved) ||
                (result && resolved.form == Type::Named && resolved.name == "void")) {
                return;
            }
            if (c_distinct_value(program, resolved)) {
                return; // R6a.7 slice 3 / R6a.9b: a c enum / distinct crosses as its integer
            }
            // R6a.6: `c struct` / `c union` by value and `i128` / `u128` (clang `__int128`) per
            // the target's C rule (lowering/c_abi.cpp); a rule not implemented is refused here,
            // never lowered by guess.
            const auto rule = c_aggregate_rule(*program.target);
            const std::string target_name = program.target->name;
            if (const auto* record = c_record(program, resolved)) {
                lowering::IrTypes types;
                std::set<std::string> open;
                const auto laid = laid_out(types, program, resolved, open);
                if (laid && types.alloc_size(*laid) == 0) {
                    // C has no empty struct (clang's GNU one is Ignore); no rule lowers it.
                    unit.source->fail("E0609",
                                      std::string(record->c_union ? "c union" : "c struct") + " '" +
                                          display_name(resolved.name.str()) +
                                          "' has size zero and cannot pass by value in a C "
                                          "signature; pass a pointer",
                                      span);
                    return;
                }
                if (c_record_holds_half(program, resolved)) {
                    unit.source->fail("E0609",
                                      std::string(record->c_union ? "c union" : "c struct") + " '" +
                                          display_name(resolved.name.str()) +
                                          "' holds an f16 / bf16 field and cannot pass by value "
                                          "in a C signature yet; pass a pointer",
                                      span);
                    return;
                }
                if (rule != CAggregateRule::Unsupported) {
                    return;
                }
                unit.source->fail("E0609",
                                  std::string(record->c_union ? "c union" : "c struct") + " '" +
                                      display_name(resolved.name.str()) +
                                      "' cannot pass by value in a C signature on target " +
                                      target_name +
                                      " yet (only x86_64 Windows / SysV so far); pass a pointer",
                                  span);
                return;
            }
            if (resolved.form == Type::Named && resolved.integer() && resolved.bits() == 128) {
                return; // Win64 result: XMM0 `<2 x i64>`; elsewhere the plain scalar (c_abi.cpp)
            }
            std::string why =
                native_bool ? "; use `c_bool`"
                : resolved.form == Type::Optional
                    ? "; only a nullable raw or C fn pointer (`T*?`) crosses the C boundary"
                : resolved.form == Type::Result
                    ? "; wrap it: status result plus an out pointer"
                    : "; use C scalars (`c_int`, ..), fixed-width numbers or raw "
                      "pointers";
            unit.source->fail("E0609",
                              std::string("native type '") + display_name(resolved.name.str()) +
                                  "' cannot be exposed in a C signature" + why,
                              span);
        };
        for (size_t i = 0; i < f.parameters.size(); ++i) {
            check(f.parameters[i].type, written[i], f.parameters[i].span, false);
        }
        check(f.result, written.back(), f.span, true);
    }
    // One declaration under recovery (D201): skipped when poisoned, poisoned when it fails.
    template <typename Declaration, typename Body>
    void each(Source& source, Declaration& declaration, Body&& body) {
        if (!declaration.poisoned && !recover(source, body)) {
            declaration.poisoned = true;
            ++poisonings;
        }
    }
    // The declare pass: a parser placeholder (D227) registers like any declaration and stays
    // poisoned, so uses abort silently. One that fails to register (a duplicate) is an ordinary
    // poisoned duplicate from then on.
    // R4c c1 (D114): generic declarations parse and stay in the tree for tools; checking them
    // arrives with c3 (fns) / c5 (types). The declaration is poisoned, so uses stay quiet.
    static void refuse_generics(Source& source, const std::vector<GenericParam>& generics) {
        if (!generics.empty()) {
            source.fail("E0901", "generic declarations are parsed but not checked yet",
                        generics.front().span);
        }
    }
    // R4c c3 slice 1 (D115): a fn's type parameters become opaque Type::Parameter leaves;
    // slice 3 (D468): inherent methods (`fn S.m<T>`) too. Const parameters and the other
    // generic declarations stay E0901 (c5 / c6). Bounds resolve in the signature pass (interfaces
    // of every unit are parsed by then).
    // D947 (R4-1 slice 2): a param named like a module alias of the unit (`imports`) is E0101
    // here, at the param: `T.f(..)` would read as a requirement call and `T::f` as the module.
    static void declare_generics(Source& source, Function& f,
                                 const std::map<std::string, size_t>& imports) {
        if (f.generics.empty()) {
            return;
        }
        std::set<std::string> names;
        for (auto& p : f.generics) {
            if (p.const_type) {
                source.fail("E0901", "const generic parameters are not checked yet", p.span);
            }
            if (!names.insert(p.name).second) {
                source.fail("E0101", "duplicate type parameter '" + p.name + "'", p.span);
            }
            if (imports.contains(p.name)) {
                std::string message = "type parameter '";
                message.append(p.name).append("' is named like the module alias '");
                message.append(p.name).append("'; rename one");
                source.fail("E0101", message, p.span);
            }
            Type probe{p.name};
            if (probe.bits() || p.name == "void" || p.name == "Self") {
                source.fail("E0102", "type parameter '" + p.name + "' shadows a builtin type",
                            p.span);
            }
            p.type = Type{p.name};
            p.type.form = Type::Parameter;
        }
    }
    // R4c c5 slice 3 (D476): `fn Pair.m(..)` on a generic struct takes the template's params
    // (bounds included) as its leading generics; `Self` in its signature is `Pair<A, B>`.
    // An impl method's `Self` reaches here as the parser's substitution (the written target,
    // D479, marked `self_spelled`); a bare written `Holder` stays bare (E0102 needs type args).
    // IS1 A2: the owner's short-form associated types while adopt_owner_generics rewrites one
    // method (declare pass, one thread).
    static const std::map<std::string, Type>*& self_associated() {
        static thread_local const std::map<std::string, Type>* current = nullptr;
        return current;
    }
    struct SelfAssociated {
        const std::map<std::string, Type>* saved;
        explicit SelfAssociated(const std::map<std::string, Type>& map)
            : saved(std::exchange(self_associated(), &map)) {}
        ~SelfAssociated() {
            self_associated() = saved;
        }
        SelfAssociated(const SelfAssociated&) = delete;
        SelfAssociated& operator=(const SelfAssociated&) = delete;
    };
    static void replace_self(Type& t, const Type& with) {
        if (t.form == Type::Named && t.name.starts_with("Self.") && !t.args && self_associated()) {
            if (auto found = self_associated()->find(t.name.str().substr(5));
                found != self_associated()->end()) {
                t = found->second;
                return;
            }
        }
        if (t.form == Type::Named && (t.name == "Self" || t.self_spelled) && !t.args) {
            t = with;
            return;
        }
        if (t.element) {
            Type element = *t.element;
            replace_self(element, with);
            t.element = std::make_shared<const Type>(std::move(element));
        }
        if (t.error) {
            Type error = *t.error;
            replace_self(error, with);
            t.error = std::make_shared<const Type>(std::move(error));
        }
        if (t.args) {
            auto args = *t.args;
            for (auto& a : args) {
                replace_self(a.type, with);
            }
            t.args = std::make_shared<const std::vector<TypeArgument>>(std::move(args));
        }
    }
    static bool mentions_self(const Type& t, const std::string& name) {
        if (t.form == Type::Named && !t.args && t.name.str() == "Self." + name) {
            return true;
        }
        if ((t.element && mentions_self(*t.element, name)) ||
            (t.error && mentions_self(*t.error, name))) {
            return true;
        }
        return t.args && std::ranges::any_of(
                             *t.args, [&](const auto& a) { return mentions_self(a.type, name); });
    }
    // R5c.1 (D-R5c.11): a bounded member `fn Owner<T: B>.m` names every owner param, in order,
    // by its declared name and adds bounds to them (the member answers only instances meeting
    // them; a call on another instance is E0414). Anything else re-spelled is E0419.
    static void merge_owner_bounds(const Function& f, const std::string& owner,
                                   std::vector<GenericParam>& generics, Source* source) {
        bool fits = f.owner_bounds.size() == generics.size();
        for (size_t i = 0; fits && i < generics.size(); ++i) {
            const auto& written = f.owner_bounds[i];
            fits = written.name == generics[i].name && !written.const_type && !written.linear &&
                   !written.ref && !written.fn_bound;
        }
        if (!fits) {
            if (source) {
                std::string params;
                for (const auto& g : generics) {
                    params += params.empty() ? "" : ", ";
                    params += g.name;
                }
                std::string message = "a bounded member re-spells every parameter of ";
                message += owner;
                message += '<';
                message += params;
                message += ">, in order, only to add bounds (`fn ";
                message += owner;
                message += '<';
                message += generics.empty() ? std::string("T") : generics[0].name;
                message += ": ops::Eq";
                message += generics.size() > 1 ? ", ..>." : ">.";
                message += f.name.substr(f.name.find('.') + 1);
                message += "`)";
                source->fail("E0419", message, f.owner_bounds_span);
            }
            return;
        }
        for (size_t i = 0; i < generics.size(); ++i) {
            auto& p = generics[i];
            const auto& written = f.owner_bounds[i];
            p.bound_args.resize(p.bounds.size());
            for (size_t j = 0; j < written.bounds.size(); ++j) {
                p.bounds.push_back(written.bounds[j]);
                p.bound_args.push_back(j < written.bound_args.size() ? written.bound_args[j]
                                                                     : nullptr);
            }
        }
    }
    static void adopt_owner_generics(Unit& unit, Function& f, Source* source = nullptr) {
        Module& module = unit.module;
        const auto dot = f.conformance_statement ? f.name.rfind('.') : f.name.find('.');
        // c5 slice 5: `drop fn Holder(self: &mut Self)` on a generic struct takes its params too.
        if (dot == std::string::npos && f.destructor_target.empty()) {
            return;
        }
        const auto owner =
            f.destructor_target.empty() ? f.name.substr(0, dot) : f.destructor_target;
        const std::vector<GenericParam>* owner_params = nullptr;
        bool local_owner = false;
        for (const auto& s : module.structures) {
            local_owner = local_owner || s.name == owner;
            if (s.name == owner && !s.generics.empty()) {
                owner_params = &s.generics;
            }
        }
        for (const auto& e : module.enumerations) {
            local_owner = local_owner || e.name == owner;
            if (e.name == owner && !e.generics.empty()) {
                owner_params = &e.generics; // c5 slice 4: methods on `enum Opt<T>`
            }
        }
        // R5c.1 (D-R5c.10): `fn Slice.m` takes the view's element param `T`; `Self` in
        // `fn u32.m` is u32. Only shipped std may define them (E0415 in the signature pass).
        const SealedOwner sealed = local_owner || !f.destructor_target.empty() ||
                                           f.conformance_statement || f.conformance_qualifier
                                       ? SealedOwner::None
                                       : sealed_owner(builtin_owner(unit, owner));
        if (sealed == SealedOwner::View) {
            owner_params = &sealed_view_params();
        }
        local_owner = local_owner || sealed == SealedOwner::Scalar;
        // IS1 A2: `Self.Name` in any `fn T.m` is T's module-scope `type T.Name = X;` (short
        // form, one definition of Name for T; an ambiguous or unknown one stays `Self.Name`
        // and fails to resolve).
        std::map<std::string, Type> associated;
        std::set<std::string> ambiguous;
        // IS1 A6 slice 3 (D722): a qualified member `fn T.I<A>.m` reads `Self.Name` from
        // `type T.I<A>.Name` first; a Name only qualified defs give, for two or more
        // interfaces, is ambiguous in any other method -> E0416.
        std::map<std::string, Type> own;
        std::map<std::string, std::set<std::string>> qualified_defs;
        const auto qualifier =
            f.conformance_qualifier ? qualifier_text(*f.conformance_qualifier) : std::string();
        for (const auto& d : module.associated_definitions) {
            if (d.owner.name != owner) {
                continue;
            }
            if (d.interface) {
                if (f.conformance_qualifier && qualifier_text(*d.interface) == qualifier) {
                    own.emplace(d.name, d.type);
                } else {
                    qualified_defs[d.name].insert(qualifier_text(*d.interface));
                }
            } else if (!associated.emplace(d.name, d.type).second) {
                ambiguous.insert(d.name);
            }
        }
        for (const auto& name : ambiguous) {
            associated.erase(name);
        }
        for (auto& [name, type] : own) {
            associated[name] = type;
        }
        for (const auto& [name, interfaces] : qualified_defs) {
            if (source && interfaces.size() > 1 && !associated.contains(name) &&
                (std::ranges::any_of(f.parameters,
                                     [&](const auto& p) { return mentions_self(p.type, name); }) ||
                 mentions_self(f.result, name))) {
                std::string options;
                for (const auto& i : interfaces) {
                    options += (options.empty() ? "" : ", ") + i;
                }
                std::string message = "'Self.";
                message += name;
                message += "' is ambiguous for ";
                message += owner;
                message += " (defined for ";
                message += options;
                if (f.conformance_qualifier) {
                    // is1-a6c review nit: a qualified member is already the suggested form;
                    // what it lacks is its own `type T.I<A>.Name`.
                    message += "); define 'type ";
                    message += owner;
                    message += '.';
                    message += qualifier;
                    message += '.';
                    message += name;
                    message += " = ..;' or write the type";
                } else {
                    message += "); write the type, or define the method as a qualified member 'fn ";
                    message += owner;
                    message += ".I<A>.";
                    message += f.name.substr(f.name.rfind('.') + 1);
                    message += '\'';
                }
                source->fail("E0416", message, f.span);
            }
        }
        const SelfAssociated scope_associated(associated);
        if (!owner_params && !f.owner_bounds.empty() && source) {
            std::string message = "`";
            message += owner;
            message += "` takes no parameters here; a bounded member needs a generic owner";
            source->fail("E0419", message, f.owner_bounds_span);
        }
        if (!owner_params) {
            // IS1 A2: `Self` in a non-generic `fn T.m` names T. A statement's method names a
            // foreign or primitive owner: `Self` is the statement's written target.
            if ((f.conformance_statement || local_owner) && f.destructor_target.empty()) {
                const Type with = f.conformance_statement
                                      ? module.statement_records[*f.conformance_statement].target
                                      : Type{owner};
                for (auto& parameter : f.parameters) {
                    replace_self(parameter.type, with);
                }
                replace_self(f.result, with);
                if (f.body) {
                    replace_self_in_body(*f.body, owner, with);
                }
            }
            return;
        }
        if (f.owner_generics) {
            f.generics.erase(f.generics.begin(),
                             f.generics.begin() + static_cast<ptrdiff_t>(f.owner_generics));
        }
        std::vector<GenericParam> generics;
        auto self = std::make_shared<std::vector<TypeArgument>>();
        for (const auto& p : *owner_params) {
            GenericParam copy;
            copy.name = p.name;
            copy.span = p.span;
            copy.bounds = p.bounds;
            copy.bound_args = p.bound_args;
            copy.const_type = p.const_type;
            copy.linear = p.linear; // D824: `struct S<linear T>` methods admit linear T too
            copy.ref = p.ref;       // DF.3a: and `struct S<ref T>` methods borrowed T
            generics.push_back(std::move(copy));
            self->push_back(TypeArgument{Type{p.name}, nullptr, p.span});
        }
        if (!f.owner_bounds.empty()) {
            merge_owner_bounds(f, owner, generics, source);
        }
        f.owner_generics = generics.size();
        for (auto& p : f.generics) {
            generics.push_back(std::move(p));
        }
        f.generics = std::move(generics);
        Type with{owner};
        with.args = std::move(self);
        if (sealed == SealedOwner::View) {
            // The parser's spelling of `Slice<T>` / `SliceMut<T>`: a reference to `T[]`.
            with = Type::compose(owner == "Slice" ? Type::SharedReference : Type::MutableReference,
                                 Type::array(Type{"T"}, Type::unsized));
        }
        for (auto& parameter : f.parameters) {
            replace_self(parameter.type, with);
        }
        replace_self(f.result, with);
        if (f.body) {
            replace_self_in_body(*f.body, owner, with);
        }
    }
    // c5 slice 6 (D482): `Self` in a generic-struct / enum method's body is the parametric
    // instance `Pair<A, B>`: written types, literals (`Self { .. }`), static calls and variant
    // paths (`Self.make(..)`, `Self.some { .. }`) are rewritten to the owner with its params.
    static void replace_self_in_body(Stmt& s, const std::string& owner, const Type& with) {
        replace_self(s.type, with);
        if (s.annotation) {
            replace_self(*s.annotation, with);
        }
        for (E* e : {&s.expr, &s.condition, &s.place}) {
            if (*e) {
                replace_self_in_expr(**e, owner, with);
            }
        }
        for (auto& child : s.statements) {
            replace_self_in_body(*child, owner, with);
        }
        for (S* child : {&s.body, &s.otherwise, &s.init, &s.increment}) {
            if (*child) {
                replace_self_in_body(**child, owner, with);
            }
        }
    }
    static void replace_self_in_expr(Expr& e, const std::string& owner, const Type& with) {
        replace_self(e.cast_type, with);
        if (e.type_args) {
            auto args = *e.type_args;
            for (auto& a : args) {
                replace_self(a.type, with);
            }
            e.type_args = std::make_shared<const TypeArguments>(std::move(args));
        }
        // c5 slice 7: in an impl method the parser already wrote the target for `Self`
        // (`self_spelled`), so `Holder { .. }` / `Holder.make()` there means the instance too.
        const std::string_view head = e.self_spelled ? std::string_view(owner) : "Self";
        const bool bare = e.text == head && e.kind == Expr::Initializer;
        const bool path = e.text.size() > head.size() && e.text.starts_with(head) &&
                          e.text[head.size()] == '.' &&
                          (e.kind == Expr::Call || e.kind == Expr::Name ||
                           e.kind == Expr::Initializer || e.kind == Expr::Variant);
        if ((bare || path) && !e.type_args) {
            e.text = owner + e.text.substr(head.size());
            e.type_args = with.args;
            e.type_args_on_type = path;
        }
        if (e.count) {
            // Declare time: the parser's tree is not shared yet (instance clones come later).
            replace_self_in_expr(const_cast<Expr&>(*e.count), owner, with);
        }
        for (auto& a : e.args) {
            replace_self_in_expr(*a, owner, with);
        }
        for (auto& arm : e.arms) {
            for (auto& t : arm->types) {
                replace_self(t, with);
            }
            for (auto& v : arm->values) {
                if (v.low) {
                    replace_self_in_expr(*v.low, owner, with);
                }
                if (v.high) {
                    replace_self_in_expr(*v.high, owner, with);
                }
            }
            if (arm->guard) {
                replace_self_in_expr(*arm->guard, owner, with);
            }
            if (arm->expr) {
                replace_self_in_expr(*arm->expr, owner, with);
            }
            if (arm->body) {
                replace_self_in_body(*arm->body, owner, with);
            }
        }
    }
    // R4c c5 (D471): a generic struct / enum's type parameters become Type::Parameter leaves
    // for its own field check; bounds and const parameters stay E0901 (slice 2 / c6).
    static bool declare_type_generics(Source& source, std::vector<GenericParam>& generics,
                                      bool bounds = true) {
        std::set<std::string> names;
        for (auto& p : generics) {
            // D484: struct / enum const params take integer types; alias ones wait (c6).
            if (p.const_type && !bounds) {
                source.fail("E0901", "const parameters on generic aliases are not checked yet",
                            p.span);
            }
            if (p.const_type && (p.const_type->form != Type::Named || p.const_type->args ||
                                 !p.const_type->integer())) {
                source.fail("E0102",
                            "const parameter '" + p.name + "' needs an integer type (`const " +
                                p.name + ": usize`)",
                            p.span);
            }
            // D478: struct / enum param bounds resolve in the signature pass; alias ones wait.
            if (!bounds && !p.bounds.empty()) {
                source.fail("E0901", "bounds on generic alias parameters are not checked yet",
                            p.span);
            }
            if (!names.insert(p.name).second) {
                source.fail("E0101", "duplicate type parameter '" + p.name + "'", p.span);
            }
            Type probe{p.name};
            if (probe.bits() || p.name == "void" || p.name == "Self") {
                source.fail("E0102", "type parameter '" + p.name + "' shadows a builtin type",
                            p.span);
            }
            p.type = Type{p.name};
            p.type.form = Type::Parameter;
        }
        return !generics.empty();
    }
    template <typename Declaration, typename Body>
    void enter(Source& source, Declaration& declaration, Body&& body) {
        if (!declaration.placeholder) {
            each(source, declaration, body);
        } else if (recover(source, body)) {
            ++poisonings;
        } else {
            declaration.placeholder = false;
        }
    }
    bool poisoned_nominal(const Type& type) const {
        if (auto found = program.enumerations->find(type.name);
            found != program.enumerations->end()) {
            return found->second->poisoned;
        }
        auto found = program.structures->find(type.name);
        return found != program.structures->end() && found->second->poisoned;
    }
    // Resolved types are bounded by the type nesting limit, so the recursion is too.
    bool mentions_poisoned(const Type& type) const {
        return poisoned_nominal(type) || (type.element && mentions_poisoned(*type.element)) ||
               (type.error && mentions_poisoned(*type.error));
    }

  public:
    // A declaration whose resolved signature names a poisoned nominal type is poisoned too, so
    // later phases and bodies never see a type that failed (declaration order may have resolved
    // it before it failed). Runs only after new poisonings.
    void propagate() {
        if (poisonings == propagated) {
            return;
        }
        const auto fields = [&](const std::vector<Field>& list) {
            return std::any_of(list.begin(), list.end(),
                               [&](const Field& field) { return mentions_poisoned(field.type); });
        };
        bool changed = true;
        while (changed) {
            changed = false;
            for (auto& unit : program.units) {
                for (auto& structure : unit->module.structures) {
                    if (!structure.poisoned && fields(structure.fields)) {
                        structure.poisoned = changed = true;
                    }
                }
                for (auto& enumeration : unit->module.enumerations) {
                    if (!enumeration.poisoned &&
                        std::any_of(
                            enumeration.variants.begin(), enumeration.variants.end(),
                            [&](const Variant& variant) { return fields(variant.fields); })) {
                        enumeration.poisoned = changed = true;
                    }
                }
            }
        }
        for (auto& unit : program.units) {
            for (auto& alias : unit->module.aliases) {
                alias.poisoned =
                    alias.poisoned || (alias.resolved && mentions_poisoned(*alias.resolved));
            }
            for (auto& function : unit->module.functions) {
                function.poisoned =
                    function.poisoned || mentions_poisoned(function.result) ||
                    std::any_of(function.parameters.begin(), function.parameters.end(),
                                [&](const Parameter& p) { return mentions_poisoned(p.type); });
            }
        }
        propagated = poisonings;
    }
    Phases(Program& program, bool executable, bool root_only = false)
        : program(program), executable(executable), root_only(root_only),
          checkers(program.units.size()) {
        program.executable_build = executable;
    }
    Measured layout(const Type& type, Source& source, Span span) {
        return measure_layout(program, active, type, source, span);
    }
    // R4b b3 (spec 8): a wrap target is an exact nominal type (optional / reference / owner /
    // pointer / array / Result targets: E0305), wrapped by one variant only (E0304); a type
    // parameter target only as the sole `wraps` variant, so no instance wraps a type twice
    // (D-C210: checked here, at the declaration).
    static void check_wrap_target(Unit& unit, const Field& cause) {
        if (cause.type.form != Type::Named && cause.type.form != Type::Parameter) {
            unit.source->fail("E0305",
                              "`wraps` needs a nominal error type; " + display_type(cause.type) +
                                  " (optional, reference, owner, pointer, array or Result) "
                                  "cannot be wrapped",
                              cause.span);
        }
    }
    static void check_wraps(Unit& unit, const Enumeration& enumeration) {
        std::vector<const Variant*> wraps;
        for (const auto& variant : enumeration.variants) {
            if (variant.wraps) {
                wraps.push_back(&variant);
            }
        }
        for (size_t i = 0; i < wraps.size(); ++i) {
            const auto& target = wraps[i]->fields[0].type;
            const auto& span = wraps[i]->fields[0].span;
            if (target.form == Type::Parameter && wraps.size() > 1) {
                unit.source->fail("E0304",
                                  "a variant wrapping type parameter " + target.name +
                                      " must be the enum's only `wraps` variant (an instance "
                                      "could wrap one type twice)",
                                  span);
            }
            for (size_t j = 0; j < i; ++j) {
                if (wraps[j]->fields[0].type == target) {
                    unit.source->fail("E0304",
                                      "variants '" + wraps[j]->name + "' and '" + wraps[i]->name +
                                          "' both wrap " + display_type(target),
                                      span);
                }
            }
        }
    }
    void prepare() {
        size_t source_bytes = 0;
        for (const auto& unit : program.units) {
            source_bytes += unit->source->text.size();
        }
        program.reclaim_failed = false;
        program.root_rechecking = root_only;
        if (root_only) {
            // D243: the budgets follow the new program's size; the spend restarts from the last
            // full check's (the other units' names plus the old root's, forget_root_checking
            // gave back the root's result positions). The interning table is reset, as a full
            // check does: the composites built on the old root's nominal types are keyed by
            // names the new root replaces, so a table kept across rechecks grows with every
            // edit. Equality falls back to the type text, so a Type built before the reset
            // still compares equal to one built after.
            reset_type_interning();
            program.type_name_budget =
                std::max(Program::minimum_type_name_budget,
                         source_bytes > SIZE_MAX / type_name_bytes_per_source_byte
                             ? SIZE_MAX
                             : source_bytes * type_name_bytes_per_source_byte);
            program.alias_result_budget =
                std::max(Program::minimum_alias_result_budget, source_bytes);
            program.type_name_bytes_prior = program.type_name_bytes_full;
            program.type_name_bytes_start = interned_type_name_bytes();
            return;
        }
        // Allocate semantic lookup state after loading. Moving a Program remains allocation-free.
        program.structures = std::make_unique<std::map<std::string, Structure*>>();
        program.enumerations = std::make_unique<std::map<std::string, Enumeration*>>();
        program.type_name_budget = std::max(
            program.type_name_budget, source_bytes > SIZE_MAX / type_name_bytes_per_source_byte
                                          ? SIZE_MAX
                                          : source_bytes * type_name_bytes_per_source_byte);
        // One compilation's types per thread: a long-lived thread (fuzzer, editor service) must not
        // keep every earlier compilation's interned types.
        reset_type_interning();
        program.type_name_bytes_start = interned_type_name_bytes();
        program.type_name_bytes_prior = 0;
        program.alias_result_budget = std::max(program.alias_result_budget, source_bytes);
    }
    void declare() {
        for (size_t index : units_in_index_order()) {
            const Visiting visiting(program, program.units[index].get());
            auto& unit = program.units[index];
            auto& source = *unit->source;
            // name -> registered only by a parser placeholder (D227).
            std::map<std::string, bool> names;
            auto declare = [&](const std::string& name, Span span, bool placeholder) {
                const bool reserved = Type{name}.bits() || name == "void" || name == "Result" ||
                                      name == "Slice" || name == "SliceMut";
                if (!reserved) {
                    auto [found, fresh] = names.try_emplace(name, placeholder);
                    if (fresh) {
                        return;
                    }
                    // A clash with a placeholder is a cascade of its syntax error: the
                    // placeholder yields silently, a real declaration takes the name over.
                    if (placeholder) {
                        throw Poisoned{};
                    }
                    if (found->second) {
                        found->second = false;
                        return;
                    }
                }
                source.fail("E0101", "duplicate or reserved declaration name '" + name + "'", span);
            };
            for (const auto& import : unit->module.imports) {
                recover(source, [&] { declare(import.alias, import.span, false); });
            }
            for (auto& structure : unit->module.structures) {
                enter(source, structure, [&] {
                    declare(structure.name, structure.span, structure.placeholder);
                    structure.module_name = unit->module.name;
                    structure.type = Type{unit->module.name + "." + structure.name};
                    structure.type.traits = std::make_shared<TypeTraits>();
                    structure.type.traits->borrows = structure.ref_struct;
                    structure.type.traits->linear_root = structure.linear;
                    structure.type.traits->linear = structure.linear;
                    structure.type.traits->copyable = !structure.linear;
                    for (const auto& a : structure.annotations) {
                        // D780: the compiler-named std structs; only shipped std declares them,
                        // at the one path the compiler names (SA.5: CStr / WStr too).
                        if (a.space != "runtime" || a.name != "lang_item") {
                            continue;
                        }
                        if (!unit->shipped_std) {
                            source.fail("E0801",
                                        "@runtime::lang_item attaches to struct declarations in "
                                        "shipped std",
                                        a.span);
                        }
                        const std::string item = a.text.value_or("");
                        const char* expected = item == "CStr"   ? Type::cstr_name
                                               : item == "WStr" ? Type::wstr_name
                                                                : Type::string_view_name;
                        if (structure.type.name != expected || !structure.ref_struct) {
                            std::string home(expected);
                            home.resize(home.rfind('.'));
                            for (auto dot = home.find('.'); dot != std::string::npos;
                                 dot = home.find('.')) {
                                home.replace(dot, 1, "::");
                            }
                            std::string message = "lang item '";
                            message += item;
                            message += "' is the `ref struct ";
                            message += item;
                            message += "` of ";
                            message += home;
                            source.fail("E0801", message, a.span);
                        }
                    }
                    (*program.structures)[structure.type.name] = &structure;
                    if (declare_type_generics(source, structure.generics)) {
                        structure.generic_unit = unit.get();
                        structure.written_fields.clear();
                        for (const auto& field : structure.fields) {
                            structure.written_fields.push_back(field.type);
                        }
                    }
                });
            }
            for (auto& enumeration : unit->module.enumerations) {
                enter(source, enumeration, [&] {
                    declare(enumeration.name, enumeration.span, enumeration.placeholder);
                    enumeration.module_name = unit->module.name;
                    enumeration.type = Type{unit->module.name + '.' + enumeration.name};
                    enumeration.type.traits = std::make_shared<TypeTraits>();
                    enumeration.type.traits->enumeration = true;
                    // R4-13 (D948): a `ref enum` holds its payloads' loans (ref struct rules).
                    enumeration.type.traits->borrows = enumeration.ref_enum;
                    enumeration.type.traits->linear_root = enumeration.linear;
                    enumeration.type.traits->linear = enumeration.linear;
                    enumeration.type.traits->copyable = !enumeration.linear;
                    (*program.enumerations)[enumeration.type.name] = &enumeration;
                    if (declare_type_generics(source, enumeration.generics)) {
                        enumeration.generic_unit = unit.get();
                        enumeration.written_fields.clear();
                        for (const auto& variant : enumeration.variants) {
                            auto& types = enumeration.written_fields.emplace_back();
                            for (const auto& field : variant.fields) {
                                types.push_back(field.type);
                            }
                        }
                    }
                });
            }
            auto& module = unit->module;
            // An `extern C let / var` shares the module item namespace (a function or constant of
            // the same name is E0101); bind_foreign binds the scope entry later.
            for (auto& global : module.globals) {
                if (global.c_extern || global.is_static) {
                    recover(source, [&] { declare(global.name, global.span, false); });
                }
            }
            module.constant_index = std::make_unique<std::map<std::string, size_t>>();
            module.alias_index = std::make_unique<std::map<std::string, size_t>>();
            for (size_t i = 0; i < module.constants.size(); ++i) {
                enter(source, module.constants[i], [&] {
                    declare(module.constants[i].name, module.constants[i].span,
                            module.constants[i].placeholder);
                    (*module.constant_index)[module.constants[i].name] = i;
                });
            }
            for (size_t i = 0; i < module.aliases.size(); ++i) {
                enter(source, module.aliases[i], [&] {
                    declare(module.aliases[i].name, module.aliases[i].span,
                            module.aliases[i].placeholder);
                    (*module.alias_index)[module.aliases[i].name] = i;
                    declare_type_generics(source, module.aliases[i].generics, false);
                });
            }
            for (auto& interface : unit->module.interfaces) {
                enter(source, interface, [&] {
                    declare(interface.name, interface.span, interface.placeholder);
                    interface.module_name = unit->module.name;
                    // c2 slice 4 (D571): unbounded type parameters, substituted per impl.
                    std::set<std::string> parameters;
                    for (const auto& g : interface.generics) {
                        if (g.const_type || !g.bounds.empty()) {
                            source.fail("E0901",
                                        "const parameters and bounds on interface parameters "
                                        "are not checked yet",
                                        g.span);
                        }
                        if (g.name == "Self" || !parameters.insert(g.name).second) {
                            source.fail("E0101", "duplicate type parameter '" + g.name + "'",
                                        g.span);
                        }
                    }
                    std::set<std::string> members;
                    for (const auto& r : interface.requirements) {
                        refuse_generics(source, r.generics);
                        if (!members.insert(r.name).second) {
                            source.fail("E0101", "duplicate interface member '" + r.name + "'",
                                        r.span);
                        }
                    }
                    for (const auto& a : interface.types) {
                        if (!members.insert(a.name).second) {
                            source.fail("E0101", "duplicate interface member '" + a.name + "'",
                                        a.span);
                        }
                    }
                });
            }
            // IS1 A8 (D727): written owner args (`fn Holder<T>.m`) -> E0419 before members bind.
            reject_explicit_owner_args(*unit);
            // IS1 A3: statements `T impl I;` (with their `fn T.m` / `type T.Name`) join the
            // impl machinery before the methods declare; lists and other `type T.Name` are
            // check_conformances' (A2).
            register_marker_overrides(*unit);
            desugar_statements(*unit);
            // Statement methods after inherent ones: a clash names the statement (D566).
            for (auto& f : unit->module.functions) {
                if (f.conformance_statement) {
                    continue;
                }
                if (f.conformance_qualifier &&
                    f.receiver_path->name.str().find('.') == std::string::npos) {
                    // IS1 A6 (D701): `fn Vec3.Mul<f32>.mul` on a local type declares under
                    // name + qualifier; check_conformances links it to the conformance.
                    enter(source, f, [&] {
                        if (!written_interface(*unit, *f.conformance_qualifier)) {
                            source.fail("E0003",
                                        "'" + display_type(*f.conformance_qualifier) +
                                            "' is not an interface; a member is 'fn Type.member' "
                                            "or 'fn Type.Interface<A>.member'",
                                        f.span);
                        }
                        declare(qualified_member_name(f), f.span, f.placeholder);
                        adopt_owner_generics(*unit, f, &source);
                        declare_generics(source, f, unit->imports);
                    });
                    continue;
                }
                if (f.receiver_path) {
                    enter(source, f, [&] {
                        if (f.conformance_qualifier) {
                            // IS1 A6 slice 3 (D721): no statement reads like the qualifier.
                            source.fail("E0413",
                                        "'" + qualified_member_name(f) +
                                            "' is not a requirement of a conformance of " +
                                            f.receiver_path->name.str() +
                                            " (qualifier names no conformance statement here)",
                                        f.span);
                        }
                        // D707: legal only where a statement names the type (A3); with none,
                        // the pre-IS1 message.
                        source.fail("E0003",
                                    "define functions inside their module; members use "
                                    "'Type.member'",
                                    f.span);
                    });
                    continue;
                }
                enter(source, f, [&] {
                    declare(f.name, f.span, f.placeholder);
                    adopt_owner_generics(*unit, f, &source);
                    declare_generics(source, f, unit->imports);
                });
            }
            for (auto& f : unit->module.functions) {
                if (!f.conformance_statement) {
                    continue;
                }
                enter(source, f, [&] {
                    // IS1 A6 slice 3: a statement's qualified member keys by its qualifier.
                    const auto key = f.conformance_qualifier ? qualified_member_name(f) : f.name;
                    if (names.contains(key)) {
                        source.fail("E0416",
                                    "method '" + key +
                                        "' is already defined for this type (inherent or by "
                                        "another conformance); interfaces sharing a method "
                                        "name need "
                                        "distinct methods or an adapter type",
                                    f.span);
                    }
                    declare(key, f.span, f.placeholder);
                    refuse_generics(source, f.generics);
                    // D479: a method of a statement for Holder takes Holder's params like `fn
                    // Holder.m`.
                    adopt_owner_generics(*unit, f, &source);
                    if (f.owner_generics) {
                        declare_generics(source, f, unit->imports);
                    }
                });
            }
            for (auto& f : unit->module.functions) {
                if (f.c_abi != Function::CAbi::None) {
                    // R6a.1 (spec 14): the declared name is the linker name, unprefixed;
                    // R6a.8: `@link::name("sym")` names it instead.
                    f.link_name = link_symbol(f.annotations, f.name);
                    each(*unit->source, f, [&] { c_symbol(*unit, f); });
                    continue;
                }
                f.link_name = "crux_fn_" + unit->module.name + '$' +
                              (f.conformance_qualifier ? qualified_member_name(f) : f.name);
            }
            for (auto& c : unit->module.constants) {
                c.link_name = "crux_const_" + unit->module.name + '$' + c.name;
            }
            for (auto& g : unit->module.globals) {
                if (g.is_static) {
                    g.link_name = "crux_static_" + unit->module.name + '$' + g.name; // H4.3
                }
            }
        }
    }
    // Constants first (dependencies first): field, parameter and result array lengths may name
    // them. Each unit's checker keeps its constant bindings for the body pass.
    void constants() {
        program.checking_phase = Program::phase_constants;
        for (size_t index : units_in_order()) {
            const Visiting visiting(program, program.units[index].get());
            auto& unit = *program.units[index];
            checkers[index] = std::make_unique<Checker>(program, unit);
            checkers[index]->constants();
        }
    }
    // D671: const items holding a layout query, once struct fields and instances resolve.
    void layout_constants() {
        program.checking_phase = Program::phase_other;
        for (size_t index : units_in_order()) {
            const Visiting visiting(program, program.units[index].get());
            if (checkers[index]) {
                checkers[index]->layout_constants();
            }
        }
    }
    // Resolve all signatures before bodies, including forward-declared value types.
    void signatures() {
        program.checking_phase = Program::phase_signatures;
        program.instance_bounds_ready = false;
        program.instance_bound_checks.clear();
        // D478: every template's bounds resolve before any field / signature makes an instance.
        for (size_t index : units_in_index_order()) {
            const Visiting visiting(program, program.units[index].get());
            auto& unit = program.units[index];
            for (auto& structure : unit->module.structures) {
                if (!structure.generics.empty()) {
                    each(*unit->source, structure,
                         [&] { resolve_bounds(*unit, structure.generics); });
                }
            }
            for (auto& enumeration : unit->module.enumerations) {
                if (!enumeration.generics.empty()) {
                    each(*unit->source, enumeration,
                         [&] { resolve_bounds(*unit, enumeration.generics); });
                }
            }
        }
        // H3.1b3 (D702): named const directive arguments, before any field resolves (a generic
        // instance copies its template's directives then).
        for (size_t index : units_in_index_order()) {
            const Visiting visiting(program, program.units[index].get());
            auto& unit = program.units[index];
            for (auto& structure : unit->module.structures) {
                each(*unit->source, structure, [&] {
                    fold_directive_constants(program, *unit, structure.annotations);
                    for (auto& field : structure.fields) {
                        fold_directive_constants(program, *unit, field.annotations);
                    }
                });
            }
        }
        for (size_t index : units_in_index_order()) {
            const Visiting visiting(program, program.units[index].get());
            auto& unit = program.units[index];
            for (auto& structure : unit->module.structures) {
                each(*unit->source, structure, [&] {
                    TemplateFields scope(program, structure.generics);
                    const std::string c_kind = structure.c_union ? "c union" : "c struct";
                    if (structure.c_layout && !structure.generics.empty()) {
                        unit->source->fail("E0609", "a " + c_kind + " cannot be generic",
                                           structure.span);
                    }
                    if (structure.c_union && structure.fields.empty()) {
                        unit->source->fail("E0609", "a c union needs at least one member (C)",
                                           structure.span);
                    }
                    std::set<std::string> fields;
                    for (auto& field : structure.fields) {
                        if (!fields.insert(field.name).second) {
                            unit->source->fail("E0101", "duplicate field '" + field.name + "'",
                                               field.span);
                        }
                        field.type = resolve_type(program, *unit, field.type, field.span);
                        // R4b b6 (spec 6): borrowed fields only in a `ref struct`; a ref
                        // struct value only in another ref struct (E0207).
                        if (!structure.ref_struct && field.type.contains_ref_struct()) {
                            unit->source->fail(
                                "E0207", "a ref struct can only be a field of another ref struct",
                                field.span);
                        } else if (!structure.ref_struct && stores_borrow(field.type)) {
                            unit->source->fail(
                                "E0204",
                                "borrowed references can only be stored in ref struct fields",
                                field.span);
                        } else if (structure.ref_struct && structure.c_layout) {
                            unit->source->fail("E0207", "a ref struct cannot have C layout",
                                               field.span);
                        } else if (references_borrowing(field.type)) {
                            // R4b b7 (D745): two-level loans exist only for parameters and
                            // locals; a field `&N` of ref struct N is self-referential.
                            const bool self = field.type.reference() &&
                                              field.type.element->name.str() ==
                                                  unit->module.name + '.' + structure.name;
                            unit->source->fail(
                                "E0207",
                                self ? "a ref struct cannot reference itself"
                                     : "a ref struct field cannot reference a ref struct",
                                field.span);
                        }
                        if (field.type.name == "void") {
                            unit->source->fail("E0102", "struct fields cannot have type void",
                                               field.span);
                        }
                        check_bitfield(*unit->source, structure, field);
                        layout::gpu_field_check(*unit->source, structure, field);
                        if (structure.c_layout && !c_compatible(program, field.type)) {
                            unit->source->fail(
                                "E0609",
                                c_kind + " field '" + field.name + "' has type " +
                                    display_type(field.type) +
                                    ", which has no C layout (use fixed-width numbers, raw "
                                    "pointers, fixed arrays or a c struct / c union)",
                                field.span);
                        }
                    }
                });
            }
            for (auto& enumeration : unit->module.enumerations) {
                each(*unit->source, enumeration, [&] {
                    TemplateFields scope(program, enumeration.generics);
                    if (enumeration.variants.empty()) {
                        unit->source->fail("E0102", "an enum requires at least one variant",
                                           enumeration.span);
                    }
                    // Representation bound only: the tag is an i32.
                    if (enumeration.variants.size() > static_cast<size_t>(INT32_MAX)) {
                        unit->source->fail("E0002", "an enum exceeds 2^31 - 1 variants (i32 tag)",
                                           enumeration.span);
                    }
                    std::set<std::string> names;
                    for (auto& variant : enumeration.variants) {
                        if (!names.insert(variant.name).second) {
                            unit->source->fail("E0101",
                                               "duplicate enum variant '" + variant.name + "'",
                                               variant.span);
                        }
                        std::set<std::string> fields;
                        for (auto& field : variant.fields) {
                            if (!fields.insert(field.name).second) {
                                unit->source->fail("E0101", "duplicate enum payload field",
                                                   field.span);
                            }
                            field.type = resolve_type(program, *unit, field.type, field.span);
                            if (variant.wraps) {
                                check_wrap_target(*unit, field);
                            }
                            if (enumeration.ref_enum) {
                                // R4-13 (D948): a ref enum payload may borrow, as a ref
                                // struct field.
                            } else if (field.type.contains_ref_struct()) {
                                // DF.3a nit: a `<ref T>` value is not spelled a ref struct.
                                const Type* leaf = &field.type;
                                while (!leaf->borrow_parameter() && !leaf->ref_struct() &&
                                       leaf->element) {
                                    leaf = leaf->error && leaf->error->contains_ref_struct()
                                               ? leaf->error.get()
                                               : leaf->element.get();
                                }
                                unit->source->fail(
                                    "E0207",
                                    leaf->borrow_parameter()
                                        ? "a `ref T` value cannot be stored in a plain enum "
                                          "payload; declare `ref enum`"
                                        : "a ref struct cannot be stored in a plain enum "
                                          "payload; declare `ref enum`",
                                    field.span);
                            } else if (stores_borrow(field.type)) {
                                unit->source->fail(
                                    "E0204",
                                    "borrowed references cannot be stored in plain enum "
                                    "payloads; declare `ref enum`",
                                    field.span);
                            }
                            if (field.type.name == "void") {
                                unit->source->fail("E0102",
                                                   "enum payload fields cannot have type void",
                                                   field.span);
                            }
                        }
                    }
                    check_wraps(*unit, enumeration);
                });
            }
            // Requirement types resolve at the interface, implemented or not (c2 slice 3).
            for (auto& interface : unit->module.interfaces) {
                each(*unit->source, interface, [&] {
                    for (const auto& r : interface.requirements) {
                        for (const auto& parameter : r.parameters) {
                            requirement_type(*unit, interface, parameter.type, parameter.span);
                        }
                        requirement_type(*unit, interface, r.result, r.span);
                        requirement_from(*unit, r);
                        requirement_lends_fails(*unit->source, interface, r);
                    }
                });
            }
            // Impl targets first: their methods' signatures need the implementing type.
            for (auto& impl : unit->module.statement_records) {
                each(*unit->source, impl,
                     [&] { impl.resolved_target = statement_target(*unit, impl); });
            }
            for (auto& f : unit->module.functions) {
                each(*unit->source, f, [&] {
                    const TypeParameters scope(program, f);
                    resolve_bounds(*unit, f);
                    std::vector<Type> written;
                    if (f.c_abi != Function::CAbi::None) {
                        for (const auto& parameter : f.parameters) {
                            written.push_back(parameter.type);
                        }
                        written.push_back(f.result);
                    }
                    for (auto& parameter : f.parameters) {
                        parameter.type =
                            resolve_type(program, *unit, parameter.type, parameter.span);
                        if (parameter.type.name == "void") {
                            unit->source->fail("E0102", "parameters cannot have type void",
                                               parameter.span);
                        }
                        if (references_borrowing(parameter.type) &&
                            !(parameter.type.reference() &&
                              !references_borrowing(*parameter.type.element))) {
                            unit->source->fail("E0902",
                                               "a reference to a ref struct is supported only "
                                               "as a whole parameter type",
                                               parameter.span);
                        }
                    }
                    // H2.1d: `never` is a result marker only, not a type (spec 7).
                    if (f.result.form == Type::Named && f.result.name == "never" &&
                        !f.result.args) {
                        f.never_result = true;
                        f.result = canonical_type("void");
                    } else {
                        f.result = resolve_type(program, *unit, f.result, f.span);
                    }
                    if (references_borrowing(f.result)) {
                        unit->source->fail("E0902",
                                           "returning a reference to a ref struct is not "
                                           "supported yet",
                                           f.span);
                    }
                    closure_parameters_stay(*unit, f);
                    if (f.c_abi != Function::CAbi::None) {
                        c_signature(*unit, f, written);
                    }
                    if (!f.destructor_target.empty()) {
                        const auto key = unit->module.name + '.' + f.destructor_target;
                        auto found = program.structures->find(key);
                        // c5 slice 7 (D486): an enum (generic or not) takes a destructor too.
                        Enumeration* enumeration = nullptr;
                        if (found == program.structures->end()) {
                            if (auto e = program.enumerations->find(key);
                                e != program.enumerations->end()) {
                                enumeration = e->second;
                            }
                        }
                        if (f.destructor_target.find('.') != std::string::npos ||
                            (found == program.structures->end() && !enumeration)) {
                            unit->source->fail("E0111",
                                               "destructors must name a struct or enum in their "
                                               "defining module",
                                               f.span);
                        }
                        const auto& type = enumeration ? enumeration->type : found->second->type;
                        // c5 slice 5: a generic struct's destructor takes the parametric
                        // `&mut Holder<T>` (its own params, in order; `Self` spells it).
                        const auto receiver_matches = [&](const Type& t) {
                            if (t == type) {
                                return true;
                            }
                            const auto& generics =
                                enumeration ? enumeration->generics : found->second->generics;
                            const std::vector<Type>* instance_args = nullptr;
                            if (enumeration) {
                                const auto e = program.enumerations->find(t.name);
                                if (e != program.enumerations->end() &&
                                    e->second->instance_of == enumeration) {
                                    instance_args = &e->second->instance_args;
                                }
                            } else if (const auto s = program.structures->find(t.name);
                                       s != program.structures->end() &&
                                       s->second->instance_of == found->second) {
                                instance_args = &s->second->instance_args;
                            }
                            if (generics.empty() || !instance_args) {
                                return false;
                            }
                            const auto& args = *instance_args;
                            for (size_t i = 0; i < args.size(); ++i) {
                                if (args[i].form != Type::Parameter ||
                                    args[i].name != generics[i].name) {
                                    return false;
                                }
                            }
                            return args.size() == generics.size();
                        };
                        if (f.parameters.size() != 1 || f.parameters[0].name != "self" ||
                            f.parameters[0].mutable_binding ||
                            f.parameters[0].type.form != Type::MutableReference ||
                            !receiver_matches(*f.parameters[0].type.element)) {
                            unit->source->fail("E0102",
                                               "a destructor requires exactly self: &mut " +
                                                   f.destructor_target,
                                               f.span);
                        }
                        if (enumeration) {
                            enumeration->destructor = &f;
                        } else {
                            if (found->second->c_layout) {
                                unit->source->fail("E0609",
                                                   std::string(found->second->c_union
                                                                   ? "a c union"
                                                                   : "a c struct") +
                                                       " has no custom destructor (C "
                                                       "frees it as plain bytes)",
                                                   f.span);
                            }
                            found->second->destructor = &f;
                        }
                        type.traits->destructor = true;
                        return;
                    }
                    auto dot = f.conformance_statement ? f.name.rfind('.') : f.name.find('.');
                    if (dot != std::string::npos) {
                        auto owner = f.name.substr(0, dot), method = f.name.substr(dot + 1);
                        auto found = program.structures->find(unit->module.name + '.' + owner);
                        // c5 slice 4: inherent methods on an enum (generic or not) in its module.
                        const Enumeration* enumeration = nullptr;
                        static const std::vector<Field> no_fields;
                        if (!f.conformance_statement && found == program.structures->end()) {
                            if (auto e =
                                    program.enumerations->find(unit->module.name + '.' + owner);
                                e != program.enumerations->end()) {
                                enumeration = e->second;
                            }
                        }
                        const SealedOwner sealed =
                            f.conformance_statement || f.conformance_qualifier ||
                                    found != program.structures->end() || enumeration ||
                                    method.find('.') != std::string::npos
                                ? SealedOwner::None
                                : sealed_owner(builtin_owner(*unit, owner));
                        if (sealed != SealedOwner::None) {
                            // R5c.1 (D-R5c.10): sealed std methods on built-in types, only
                            // from shipped std; the built-in accessors are not redefinable.
                            if (!unit->shipped_std) {
                                std::string message = "methods on the built-in type ";
                                message += owner;
                                message += " are sealed (only std defines them); write a free "
                                           "function `fn ";
                                message += method;
                                message += "(..)` instead";
                                unit->source->fail("E0415", message, f.span);
                            }
                            // The receiver is `self`'s type (references stripped): `T[]` for a
                            // view owner, the scalar itself otherwise.
                            Type receiver{owner};
                            if (!f.parameters.empty() && f.parameters[0].name == "self") {
                                receiver = f.parameters[0].type;
                            }
                            while (receiver.reference()) {
                                receiver = *receiver.element;
                            }
                            const bool fits = sealed == SealedOwner::View
                                                  ? receiver.form == Type::Array &&
                                                        receiver.length == Type::unsized
                                                  : receiver == Type{builtin_owner(*unit, owner)};
                            if (!fits) {
                                std::string message = "a sealed method takes self: Self (the "
                                                      "built-in ";
                                message += owner;
                                message += ')';
                                unit->source->fail("E0102", message, f.span);
                            }
                            static const std::set<std::string> view_builtins{
                                "len", "slice", "as_ptr", "as_mut_ptr"};
                            if (sealed == SealedOwner::View && view_builtins.contains(method)) {
                                std::string message = "'";
                                message += method;
                                message += "' is a built-in method of ";
                                message += owner;
                                message += " and cannot be redefined";
                                unit->source->fail("E0101", message, f.span);
                            }
                            f.method_type = receiver;
                            f.sealed_builtin = true;
                            if (unit->shipped_std) {
                                auto& index = program.sealed_methods[method];
                                if (std::ranges::find(index, &f) == index.end()) {
                                    index.push_back(&f);
                                }
                            }
                        } else if (f.conformance_statement) {
                            if (auto target = statement_method_type(*unit, f, method)) {
                                f.method_type = *target;
                            } else {
                                found = statement_structure(*unit, f, owner, method);
                            }
                        } else if (method.find('.') != std::string::npos ||
                                   (found == program.structures->end() && !enumeration)) {
                            if (f.conformance_qualifier) {
                                // IS1 A6 slice 3 (D721): no statement of the target reads
                                // like the qualifier.
                                unit->source->fail(
                                    "E0413",
                                    "'" + qualified_member_name(f) +
                                        "' is not a requirement of a conformance of " + owner +
                                        " (qualifier names no conformance statement here)",
                                    f.span);
                            }
                            unit->source->fail(
                                "E0111", "methods must be defined on a type in its defining module",
                                f.span);
                        }
                        if (!f.method_type) {
                            f.method_type = enumeration ? enumeration->type : found->second->type;
                            if (f.owner_generics) {
                                // D476: the receiver type is the parametric `Pair<A, B>`.
                                Type shape{owner};
                                auto args = std::make_shared<std::vector<TypeArgument>>();
                                for (size_t i = 0; i < f.owner_generics; ++i) {
                                    args->push_back(
                                        TypeArgument{Type{f.generics[i].name}, nullptr, f.span});
                                }
                                shape.args = std::move(args);
                                f.method_type = resolve_type(program, *unit, shape, f.span);
                            }
                            for (const auto& field :
                                 enumeration ? no_fields : found->second->fields) {
                                if (field.name == method) {
                                    unit->source->fail(
                                        "E0101", "field and method names cannot collide", f.span);
                                }
                            }
                        }
                        f.receiver = !f.parameters.empty() && f.parameters[0].name == "self";
                        if (f.receiver) {
                            auto type = f.parameters[0].type;
                            if (type.reference() || type.form == Type::Owner) {
                                type = *type.element;
                            }
                            if (type != *f.method_type) {
                                unit->source->fail(
                                    "E0102", "self must be the defining type or a reference to it",
                                    f.parameters[0].span);
                            }
                            // DF.4a (D-DF2): a by-value `self` method of a `linear struct`, in
                            // its defining module, is a consumer: it ends `self`.
                            const auto& self_type = f.parameters[0].type;
                            f.linear_consumer =
                                !enumeration && found != program.structures->end() &&
                                found->second->linear &&
                                found->second->module_name == unit->module.name &&
                                !self_type.reference() && self_type.form != Type::Owner;
                            if (f.linear_consumer) {
                                auto& consumers = found->second->linear_consumers;
                                if (std::ranges::find(consumers, f.name) == consumers.end()) {
                                    consumers.push_back(f.name);
                                }
                            }
                        }
                    }
                    // R8.3 (sealed by path): the scoped-thread entry points (S1-S2).
                    f.scoped_spawn = unit->shipped_std && unit->module.name == "std.thread" &&
                                     f.receiver && f.name == "Scope.start";
                    f.scope_entry = unit->shipped_std && unit->module.name == "std.thread" &&
                                    !f.receiver && f.name == "scope";
                    // SA.12 (D-C314): stores into `&mut T` parameters, by signature.
                    f.store_into = store_plan(f);
                    if (!f.result.contains_borrow()) {
                        if (!f.borrow_from.empty()) {
                            unit->source->fail("E0204", "'from' requires a borrowed result",
                                               f.span);
                        }
                        return;
                    }
                    if (!f.borrow_from.empty()) {
                        for (size_t i = 0; i < f.parameters.size(); ++i) {
                            if (f.parameters[i].name == f.borrow_from) {
                                f.borrow_source = i;
                                break;
                            }
                        }
                        if (!f.borrow_source ||
                            !f.parameters[*f.borrow_source].type.contains_borrow()) {
                            unit->source->fail("E0204", "'from' must name a borrowed input",
                                               f.span);
                        }
                        // R4-14 (D949): further listed inputs; each a distinct borrowed one.
                        if (!f.borrow_from_more.empty()) {
                            auto more = std::make_shared<std::vector<size_t>>();
                            for (const auto& name : f.borrow_from_more) {
                                std::optional<size_t> index;
                                for (size_t i = 0; i < f.parameters.size(); ++i) {
                                    if (f.parameters[i].name == name) {
                                        index = i;
                                        break;
                                    }
                                }
                                if (!index || !f.parameters[*index].type.contains_borrow()) {
                                    unit->source->fail("E0204", "'from' must name a borrowed input",
                                                       f.span);
                                }
                                if (*index == *f.borrow_source ||
                                    std::find(more->begin(), more->end(), *index) != more->end()) {
                                    unit->source->fail(
                                        "E0204", "'from' names an input more than once", f.span);
                                }
                                more->push_back(*index);
                            }
                            f.borrow_sources_more = std::move(more);
                        }
                        // R4b b7: `from p.field` names the loans a ref struct field carries;
                        // a mutable result needs an exclusive outer path and field.
                        Type source = f.parameters[*f.borrow_source].type;
                        bool exclusive = true;
                        if (!f.borrow_from_fields.empty() && source.reference()) {
                            exclusive = source.form == Type::MutableReference;
                            source = *source.element;
                        }
                        f.borrow_field.clear();
                        for (const auto& name : f.borrow_from_fields) {
                            const auto found = program.structures->find(source.name.str());
                            const Field* field = nullptr;
                            if (source.ref_struct() && found != program.structures->end()) {
                                const auto& fields = found->second->fields;
                                for (size_t i = 0; i < fields.size(); ++i) {
                                    if (fields[i].name == name) {
                                        f.borrow_field.push_back(i);
                                        field = &fields[i];
                                    }
                                }
                            }
                            if (!field) {
                                unit->source->fail("E0204",
                                                   "'from' field '" + name +
                                                       "' is not a ref struct field",
                                                   f.span);
                            }
                            source = field->type;
                        }
                        if (!f.borrow_from_fields.empty()) {
                            if (!source.contains_borrow()) {
                                unit->source->fail("E0204", "'from' must name a borrowed field",
                                                   f.span);
                            }
                            if (f.result.contains_mutable_borrow() &&
                                (!exclusive || !source.contains_mutable_borrow())) {
                                unit->source->fail(
                                    "E0204",
                                    "a mutable returned borrow requires an exclusive input",
                                    f.span);
                            }
                        }
                    } else if (f.receiver && f.parameters[0].type.contains_borrow()) {
                        f.borrow_source = 0;
                    } else {
                        for (size_t i = 0; i < f.parameters.size(); ++i) {
                            if (f.parameters[i].type.contains_borrow()) {
                                if (f.borrow_source) {
                                    unit->source->fail(
                                        "E0204", "ambiguous returned borrow; specify 'from NAME'",
                                        f.span);
                                }
                                f.borrow_source = i;
                            }
                        }
                        if (!f.borrow_source && static_text_result(f.result)) {
                            // D776: no borrowed input -> only static text can be returned
                            // (a local's view still fails the escape check): `fn help():
                            // StringView`.
                            return;
                        }
                        if (!f.borrow_source) {
                            unit->source->fail(
                                "E0204", "a returned borrow requires a borrowed input", f.span);
                        }
                    }
                    // R5.6a (D838): the sealed audited list (spec 6) is the only exception; its
                    // results are fresh places under a shared loan on the receiver.
                    f.fresh_loan = unit->shipped_std && unit->module.name == "std.arena" &&
                                   f.receiver && f.borrow_from.empty() &&
                                   (f.name == "Arena.create" || f.name == "Arena.try_create") &&
                                   f.parameters[0].type.form == Type::SharedReference;
                    // SA.12 (D-C314 rule 4): `fn r<ref T>(d: &mut T, ..): T from d` returns a
                    // `T` the callee held: the loans `*d` held plus those the call stores.
                    if (f.store_into && f.borrow_field.empty() && !f.borrow_sources_more &&
                        f.result.form == Type::Parameter) {
                        for (const auto& entry : *f.store_into) {
                            f.store_result =
                                f.store_result ||
                                (entry.exact && entry.dest == *f.borrow_source &&
                                 f.parameters[entry.dest].type.element->name == f.result.name);
                        }
                    }
                    // R4-14 (D949): with `from a, b`, any listed exclusive input will do.
                    bool exclusive_source =
                        f.parameters[*f.borrow_source].type.contains_mutable_borrow();
                    if (f.borrow_sources_more) {
                        for (const size_t i : *f.borrow_sources_more) {
                            exclusive_source =
                                exclusive_source || f.parameters[i].type.contains_mutable_borrow();
                        }
                    }
                    if (f.result.contains_mutable_borrow() && !f.fresh_loan && !exclusive_source) {
                        unit->source->fail("E0204",
                                           "a mutable returned borrow requires an exclusive input",
                                           f.span);
                    }
                });
            }
            for (auto& global : unit->module.globals) {
                if (global.c_extern && checkers[index]) {
                    each(*unit->source, global, [&] {
                        c_storage(*unit, global);
                        checkers[index]->bind_foreign(global);
                    });
                }
                if (global.is_static && checkers[index]) {
                    each(*unit->source, global, [&] {
                        static_signature(*unit, global, index);
                        checkers[index]->bind_static(global, global.name, global.span);
                    });
                }
            }
            check_statements(*unit);
            check_conformances(*unit);
        }
        // HX1.4: `import m::NAME` of a static, once every static has its type (units above run
        // in index order, not dependency order).
        for (size_t index : units_in_index_order()) {
            auto& unit = *program.units[index];
            const Visiting visiting(program, &unit);
            for (const auto& [name, symbol] : unit.imported_symbols) {
                if (symbol.kind != Unit::ImportedSymbol::Static || !checkers[index]) {
                    continue;
                }
                for (const auto& global : program.units[symbol.unit]->module.globals) {
                    if (global.is_static && global.name == symbol.name && !global.poisoned) {
                        recover(*unit.source, [&] {
                            checkers[index]->bind_static(global, name, symbol.import_span);
                        });
                    }
                }
            }
        }
        // D478: every conformance is known now; instances written before it check their bounds.
        program.instance_bounds_ready = true;
        auto pending = std::move(program.instance_bound_checks);
        program.instance_bound_checks.clear();
        for (auto& [name, use, span] : pending) {
            const Structure* s = nullptr;
            const Enumeration* e = nullptr;
            if (auto found = program.structures->find(name); found != program.structures->end()) {
                s = found->second;
            } else if (auto en = program.enumerations->find(name);
                       en != program.enumerations->end()) {
                e = en->second;
            }
            const auto* generic = s ? static_cast<const void*>(s->instance_of)
                                    : (e ? static_cast<const void*>(e->instance_of) : nullptr);
            if (!generic) {
                continue; // the instance failed to make (already reported)
            }
            recover(*use->source, [&] {
                check_instance_bounds(program,
                                      s ? s->instance_of->generics : e->instance_of->generics,
                                      s ? s->instance_args : e->instance_args,
                                      s ? s->instance_of->name : e->instance_of->name, *use, span);
            });
        }
    }
    // R4c c3 (D115): each bound names an interface (local or `alias::I`, visible) -> the
    // parameter's method source. Bounds are not types: no Self / alias / generic interfaces.
    void resolve_bounds(Unit& unit, Function& f) {
        resolve_bounds(unit, f.generics, true);
    }
    // Whether `t` names type parameter `name` anywhere (instances via their args).
    bool names_parameter(const Type& t, const std::string& name) const {
        if (t.form == Type::Parameter) {
            return t.name == name;
        }
        if (t.params) {
            for (const auto& p : *t.params) {
                if (names_parameter(p, name)) {
                    return true;
                }
            }
        }
        if (t.form == Type::Named && t.traits && t.traits->parametric) {
            const std::vector<Type>* args = nullptr;
            if (auto s = program.structures->find(t.name.str()); s != program.structures->end()) {
                args = &s->second->instance_args;
            } else if (auto e = program.enumerations->find(t.name);
                       e != program.enumerations->end()) {
                args = &e->second->instance_args;
            }
            if (!args) {
                return true; // unknown parametric shape: assume it does
            }
            for (const auto& a : *args) {
                if (names_parameter(a, name)) {
                    return true;
                }
            }
        }
        return (t.element && names_parameter(*t.element, name)) ||
               (t.error && names_parameter(*t.error, name));
    }
    // R4d d3 slice 2 (D747): a closure type argument holds the closure's loans, so a
    // Fn-bounded parameter F appears in the signature only as a whole parameter `F`, `&F` or
    // `&mut F`: never in the result or inside another type, so no instance can return or store
    // the closure past the call (its loans end with the call, like any by-value argument).
    void closure_parameters_stay(Unit& unit, const Function& f) {
        for (const auto& g : f.generics) {
            if (!g.fn_signature) {
                continue;
            }
            if (names_parameter(f.result, g.name)) {
                unit.source->fail("E0204",
                                  "closure type parameter '" + g.name +
                                      "' cannot escape through the result (a closure borrows "
                                      "its captures for the call only)",
                                  f.span);
            }
            for (const auto& parameter : f.parameters) {
                const Type& t = parameter.type;
                const bool whole = t.form == Type::Parameter ||
                                   (t.reference() && t.element->form == Type::Parameter);
                if (!whole && names_parameter(t, g.name)) {
                    unit.source->fail("E0204",
                                      "closure type parameter '" + g.name +
                                          "' may only be a whole parameter type (" + g.name +
                                          ", &" + g.name + " or &mut " + g.name + ")",
                                      parameter.span);
                }
            }
        }
    }
    // Plain implies copyable (D677), which a Linear bound forbids (either order).
    static void plain_linear(Source& source, const GenericParam& p) {
        if (p.plain_bound && p.linear_bound) {
            source.fail("E0102",
                        "type parameter '" + p.name +
                            "' cannot be both Plain and Linear (Plain types are copyable)",
                        p.span);
        }
    }
    // A module-scope item `name` the unit declares or imports (shadows a builtin bound name).
    static bool scope_item(const Unit& unit, const std::string& name) {
        const auto& m = unit.module;
        const auto named = [&](const auto& item) { return item.name == name; };
        return imported_symbol(unit, name) || std::ranges::any_of(m.interfaces, named) ||
               std::ranges::any_of(m.structures, named) ||
               std::ranges::any_of(m.enumerations, named);
    }
    // R5c.1 slice 3 (D-R5c.11, D-C294): conditional conformance `Box<T: ops::Eq> impl ops::Eq;`
    // in Box's own module (the one statement form a local type keeps: a declaration head has no
    // place for conditions). It becomes a list item of Box (owner set, statement cleared) whose
    // statement_generics are the conditions: only instances whose args meet them conform
    // (satisfies_interface), and a bounded member `fn Box<T: ops::Eq>.eq` may serve it.
    static bool conditional_conformance(Module& module, ConformanceDecl& decl) {
        const std::string target = decl.target.name.str();
        const auto same_params = [&](const std::vector<GenericParam>& generics) {
            if (generics.size() != decl.statement_generics.size()) {
                return false;
            }
            for (size_t i = 0; i < generics.size(); ++i) {
                if (generics[i].name != decl.statement_generics[i].name || generics[i].const_type) {
                    return false;
                }
            }
            return true;
        };
        for (size_t i = 0; i < module.structures.size(); ++i) {
            if (module.structures[i].name == target && same_params(module.structures[i].generics)) {
                decl.owner = i;
                decl.owner_enumeration = false;
                decl.statement = false;
                return true;
            }
        }
        for (size_t i = 0; i < module.enumerations.size(); ++i) {
            if (module.enumerations[i].name == target &&
                same_params(module.enumerations[i].generics)) {
                decl.owner = i;
                decl.owner_enumeration = true;
                decl.statement = false;
                return true;
            }
        }
        return false;
    }
    // H4.1: a conformance to the builtin marker `Share` / `Transfer` (not a user item so named).
    static bool marker_override(const Unit& unit, const ConformanceDecl& decl) {
        const std::string path = decl.interface_type.name;
        return (path == "Share" || path == "Transfer") && !decl.interface_type.args &&
               !scope_item(unit, path);
    }
    void resolve_bounds(Unit& unit, std::vector<GenericParam>& generics,
                        bool function_bounds = false) {
        auto& source = *unit.source;
        for (auto& p : generics) {
            p.interfaces.clear();
            p.interface_args.clear();
            p.fn_signature.reset();
            p.fn_bound_mutable = p.fn_bound_once = false;
            p.copy_bound = p.plain_bound = false;
            p.share_bound = p.transfer_bound = false;
            p.linear_bound = p.linear; // D-C216: `<linear T>` prefix
            p.type.traits = nullptr;
            if (p.default_type) {
                source.fail("E0102",
                            "type parameter '" + p.name +
                                "' cannot have a default (defaults are for interface parameters)",
                            p.span);
            }
            for (size_t bound_index = 0; bound_index < p.bounds.size(); ++bound_index) {
                const auto& path = p.bounds[bound_index];
                const TypeArguments* written_args =
                    bound_index < p.bound_args.size() ? p.bound_args[bound_index].get() : nullptr;
                // R4d d3 slice 2 (D747): `F: Fn(A): R` / `FnMut(A): R` on a generic fn's own
                // parameter; static dispatch per closure type (mono).
                if (path == "Fn" || path == "FnMut" || path == "FnOnce") {
                    if (!p.fn_bound) {
                        std::string message = "bound '" + path + "' needs its signature: write `";
                        message += p.name;
                        message += ": ";
                        message += path;
                        message += "(A): R`";
                        source.fail("E0102", message, p.span);
                    }
                    if (!function_bounds) {
                        source.fail("E0901",
                                    "a closure bound on a type's parameter is not implemented "
                                    "(a borrowing closure cannot be stored; owned closures are "
                                    "R4d d4); bound a generic fn's parameter",
                                    p.span);
                    }
                    // R8.1 (D861): the Share / Transfer markers may join the Fn bound
                    // (`F: FnOnce(): R + Transfer`, thread::spawn); markers read the closure's
                    // captures.
                    const auto other_bound = [](const std::string& bound) {
                        return bound != "Share" && bound != "Transfer";
                    };
                    const auto others =
                        std::count_if(p.bounds.begin(), p.bounds.end(), other_bound);
                    if (others != 1 || p.linear) {
                        source.fail("E0901",
                                    "a closure bound '" + path +
                                        "' combined with other bounds "
                                        "is not implemented; give '" +
                                        p.name + "' only the Fn bound",
                                    p.span);
                    }
                    // Part by part: the signature may name type parameters (`Fn(T): U`),
                    // which a `fn(..)` pointer type may not (E0901).
                    std::vector<Type> params;
                    for (const auto& t : *p.fn_bound->params) {
                        params.push_back(resolve_type(program, unit, t, p.span));
                    }
                    p.fn_signature = Type::function_pointer(
                        std::move(params),
                        resolve_type(program, unit, *p.fn_bound->element, p.span), false);
                    p.fn_bound_mutable = path == "FnMut";
                    p.fn_bound_once = path == "FnOnce";
                    continue;
                }
                // D-C130: the old bound spelling is an error whose fix is the prefix.
                if (path == "Linear") {
                    source.fail("E0102",
                                "'Linear' is not a bound: write the prefix `<linear " + p.name +
                                    ">` (linear admission is a parameter prefix, D-C216)",
                                p.span);
                }
                // H2.3b (D575): `Plain` = builtin marker bound, satisfied exactly when the
                // inferred property holds (plain_type); no impl can grant it.
                if (path == "Plain") {
                    if (p.plain_bound) {
                        source.fail("E0101", "duplicate bound 'Plain'", p.span);
                    }
                    p.plain_bound = true;
                    plain_linear(source, p);
                    // D677: every Plain type is copyable, so `T: Plain` values copy.
                    if (!p.type.traits) {
                        p.type.traits = std::make_shared<TypeTraits>();
                    }
                    continue;
                }
                // H4.1: `Share` / `Transfer` = builtin marker bounds, satisfied exactly when
                // the structural property holds (marker_type) or the type opts in unsafely. A
                // user item of that name in scope (declared or imported) is not the builtin.
                if ((path == "Share" || path == "Transfer") && !scope_item(unit, path)) {
                    bool& flag = path == "Share" ? p.share_bound : p.transfer_bound;
                    if (flag) {
                        source.fail("E0101", "duplicate bound '" + path + "'", p.span);
                    }
                    flag = true;
                    continue;
                }
                // D458 / D121: `Copy` is the builtin marker bound (std_ops.cx names it).
                if (path == "Copy") {
                    if (p.copy_bound) {
                        source.fail("E0101", "duplicate bound '" + path + "'", p.span);
                    }
                    p.copy_bound = true;
                    if (p.linear_bound) {
                        source.fail("E0102",
                                    "type parameter '" + p.name +
                                        "' cannot be both linear and Copy (linear types are "
                                        "never copyable)",
                                    p.span);
                    }
                    if (p.copy_bound && !p.type.traits) {
                        // A fresh traits object: the parameter's memoized facts are its own.
                        p.type.traits = std::make_shared<TypeTraits>();
                    }
                    continue;
                }
                Module* home = &unit.module;
                std::string name = path;
                if (auto dot = path.rfind('.'); dot != std::string::npos) {
                    std::tie(home, name) =
                        exact_member(program, unit, path.substr(0, dot), path.substr(dot + 1));
                } else if (Module* imported = imported_interface(program, unit, name)) {
                    home = imported;
                }
                if (!home) {
                    source.fail("E0102", "unknown interface '" + display_name(path) + "'", p.span);
                }
                const Interface* interface = nullptr;
                for (const auto& candidate : home->interfaces) {
                    if (candidate.name == name) {
                        interface = &candidate;
                    }
                }
                if (!interface) {
                    source.fail("E0102",
                                "unknown interface '" + display_name(path) +
                                    "' in the bounds of '" + p.name + "'",
                                p.span);
                }
                if (interface->poisoned) {
                    throw Poisoned{};
                }
                if (home != &unit.module && !interface->public_symbol) {
                    source.fail("E0111",
                                "interface '" + display_name(path) + "' is private to module " +
                                    home->name,
                                p.span);
                }
                // c7 slice 3: an omitted interface arg takes its default (`T: ops::Add` =
                // `ops::Add<T>`). c7 slice 5 (D737): written args (`T: ops::Mul<f32>`) are
                // concrete types; one naming a type parameter waits (E0901).
                std::vector<Type> arguments;
                const size_t given = written_args ? written_args->size() : 0;
                if (given > interface->generics.size()) {
                    source.fail("E0102",
                                "interface " + display_name(path) + " takes " +
                                    std::to_string(interface->generics.size()) +
                                    " type argument(s), " + std::to_string(given) + " given",
                                p.span);
                }
                for (size_t i = 0; i < given; ++i) {
                    const auto& argument = (*written_args)[i];
                    if (argument.value) {
                        source.fail("E0102", "interface type arguments are types", argument.span);
                    }
                    auto resolved = resolve_type(program, unit, argument.type, argument.span);
                    if (type_mentions_parameter(resolved)) {
                        source.fail("E0901",
                                    "a bound argument naming a type parameter is not "
                                    "implemented; write a concrete type",
                                    argument.span);
                    }
                    arguments.push_back(std::move(resolved));
                }
                for (size_t i = given; i < interface->generics.size(); ++i) {
                    if (!interface->generics[i].default_type) {
                        source.fail("E0102",
                                    "bound " + display_name(path) +
                                        " needs its type argument(s): " + "write `" + p.name +
                                        ": " + display_name(path) + "<..>`",
                                    p.span);
                    }
                }
                Unit* owner = nullptr;
                for (auto& u : program.units) {
                    if (&u->module == home) {
                        owner = u.get();
                    }
                }
                for (const auto& [_, earlier] : p.interfaces) {
                    if (earlier == interface) {
                        source.fail("E0101", "duplicate bound '" + display_name(path) + "'",
                                    p.span);
                    }
                }
                p.interfaces.emplace_back(owner, interface);
                p.interface_args.push_back(std::move(arguments));
            }
            // R8.1 (D861): `F: FnOnce(): R + Transfer` may outlive the caller's frame (another
            // thread runs it), so a Transfer closure bound does not imply `ref`: the closure
            // must own its captures (E0204 at the call) and the body may box or store it.
            if (p.ref || (p.fn_signature && !p.transfer_bound)) {
                // DF.3a (D122): a `ref T` value carries an opaque loan set, stored only where a
                // ref struct may be. Without `Copy` it may hold an exclusive loan.
                // DF.3b slice 5 (D766): an `Fn..` bound implies `ref` (a closure may borrow its
                // captures), so `<F: Fn(): i32>` takes borrowing closures without the prefix.
                const bool copies = p.copy_bound || p.plain_bound;
                if (!p.type.traits) {
                    p.type.traits = std::make_shared<TypeTraits>();
                }
                p.type.traits->copyable = copies;
                p.type.traits->borrows = true;
                p.type.traits->mutable_borrows = !copies;
            }
        }
    }
    // R4c c2 (spec 11 Interface conformance), after the unit's signatures resolved. Slice 1:
    // the impl lives in the target struct's module (an impl of a local interface for a foreign
    // type is E0901 until slice 2; one in a third module is E0705).
    // Whether `t` names Self, `Self.Name` or one of the interface's type parameters (D571).
    static bool interface_parameter(const Interface& interface, const Type& t) {
        for (const auto& g : interface.generics) {
            if (t.form == Type::Named && t.name == g.name) {
                return true;
            }
        }
        return false;
    }
    static bool mentions_self(const Interface& interface, const Type& t) {
        if (t.form == Type::Named) {
            return t.name == "Self" || t.name.starts_with("Self.") ||
                   interface_parameter(interface, t);
        }
        return (t.element && mentions_self(interface, *t.element)) ||
               (t.error && mentions_self(interface, *t.error));
    }
    // NOLINTNEXTLINE(bugprone-exception-escape): std::map move allocates on MSVC (bad_alloc only)
    struct Conformance {
        Unit* owner;
        const Type* self;
        std::map<std::string, Type> types;
        const Interface* interface;
        // The impl's resolved type argument per interface parameter.
        std::map<std::string, Type> arguments = {};
    };
    // Non-Self requirement parts resolved once by requirement_type, keyed by the written part
    // (parser-owned, stable), so conformance compares without resolving (or reporting) again.
    std::map<const Type*, Type> requirement_parts;
    // A requirement's written type: every non-Self part resolves, `Self.Name` names one of the
    // interface's associated types.
    // R4-14 s3: a requirement's `from` names follow the module-fn rules (each a distinct
    // borrowed parameter); unchecked, an unknown name silently fell back to the receiver.
    void requirement_from(Unit& unit, const Function& r) {
        if (r.borrow_from.empty()) {
            return;
        }
        const auto borrowed = [&](const Type& t) {
            const auto found = requirement_parts.find(&t);
            return t.contains_borrow() ||
                   (found != requirement_parts.end() && found->second.contains_borrow());
        };
        std::vector<size_t> seen;
        auto names = r.borrow_from_more;
        names.insert(names.begin(), r.borrow_from);
        for (const auto& name : names) {
            std::optional<size_t> index;
            for (size_t i = 0; i < r.parameters.size(); ++i) {
                if (r.parameters[i].name == name) {
                    index = i;
                    break;
                }
            }
            if (!index || !borrowed(r.parameters[*index].type)) {
                unit.source->fail("E0204", "'from' must name a borrowed input", r.span);
            }
            if (std::find(seen.begin(), seen.end(), *index) != seen.end()) {
                unit.source->fail("E0204", "'from' names an input more than once", r.span);
            }
            seen.push_back(*index);
        }
    }
    void requirement_type(Unit& unit, const Interface& interface, const Type& t, Span span) {
        if (!mentions_self(interface, t)) {
            requirement_parts.insert_or_assign(&t, resolve_type(program, unit, t, span));
            return;
        }
        if (t.form == Type::Named) {
            if (t.name == "Self" || interface_parameter(interface, t)) {
                return;
            }
            const auto name = std::string(t.name).substr(5);
            for (const auto& a : interface.types) {
                if (a.name == name) {
                    return;
                }
            }
            unit.source->fail("E0102", "interface has no associated type '" + name + "'", span);
        }
        if (t.form == Type::Array) {
            unit.source->fail("E0901", "arrays of Self in interfaces are not implemented", span);
        }
        if (t.error) {
            requirement_type(unit, interface, *t.error, span);
        }
        if (t.element) {
            requirement_type(unit, interface, *t.element, span);
        }
    }
    // Whether requirement type `want` (unresolved, in the interface's unit) is `got` (resolved
    // impl type) once Self / Self.Name are the impl's.
    bool requirement_matches(const Type& want, const Type& got, Conformance& c, Span span) {
        if (!mentions_self(*c.interface, want)) {
            // Unvisited only in an editor root recheck (the interface's unit is not root).
            auto found = requirement_parts.find(&want);
            return (found != requirement_parts.end()
                        ? found->second
                        : resolve_type(program, *c.owner, want, span)) == got;
        }
        if (want.form == Type::Named) {
            if (want.name == "Self") {
                return got == *c.self;
            }
            if (auto argument = c.arguments.find(want.name.str()); argument != c.arguments.end()) {
                return got == argument->second;
            }
            auto found = c.types.find(std::string(want.name).substr(5));
            if (found == c.types.end()) {
                c.owner->source->fail("E0102",
                                      "interface has no associated type '" +
                                          std::string(want.name).substr(5) + "'",
                                      span);
            }
            return got == found->second;
        }
        if (want.form == Type::Array) {
            c.owner->source->fail("E0901", "arrays of Self in interfaces are not implemented",
                                  span);
        }
        if (want.form != got.form || !got.element) {
            return false;
        }
        if (want.form == Type::Result && !requirement_matches(*want.error, *got.error, c, span)) {
            return false;
        }
        return requirement_matches(*want.element, *got.element, c, span);
    }
    // A foreign impl target written as `module::Type` itself, not a local or qualified alias
    // (spec 11: conformance through an alias is unsupported).
    bool names_type(Unit& unit, const std::string& written, const std::string& name,
                    const std::string& module_name) {
        const auto dot = written.rfind('.');
        if (dot == std::string::npos || written.substr(dot + 1) != name) {
            return false;
        }
        const Module* home = exact_module(program, unit, written.substr(0, dot));
        return home && home->name == module_name;
    }
    bool names_struct(Unit& unit, const std::string& written, const Structure& structure) {
        return names_type(unit, written, structure.name, structure.module_name);
    }
    // A statement method on an enum or a primitive (D570): no method table, find_method scans
    // statement methods. One method name per type in a module. A struct target -> nullopt; an
    // unsupported target poisons quietly (check_statements names the statement).
    // c5 slice 4 (D479): `impl I for Holder` on a local generic struct / enum targets the
    // template; its params are implicit (as for `fn Holder.m`, D476), so the resolved target is
    // the parametric shape `Holder<T>`. Args on the target (one instance) are E0102; a generic
    // type from another module is E0901 for now.
    Type conformance_target(Unit& unit, const Type& written, Span written_span) {
        Module* owner = nullptr;
        auto [structure, enumeration] =
            written.form == Type::Named ? find_template(program, unit, written.name.str(), &owner)
                                        : std::pair<Structure*, Enumeration*>{};
        if (!structure && !enumeration) {
            return resolve_type(program, unit, written, written_span);
        }
        if (owner != &unit.module) {
            unit.source->fail("E0901",
                              "impls for a generic type of another module are not implemented",
                              written_span);
        }
        if (written.args) {
            unit.source->fail("E0102",
                              "a conformance for a generic type names the template bare (" +
                                  written.name.str() +
                                  " impl I); its type parameters are implicit, one "
                                  "conformance for every instance",
                              written_span);
        }
        const auto& generics = structure ? structure->generics : enumeration->generics;
        Type shape{written.name};
        auto args = std::make_shared<std::vector<TypeArgument>>();
        for (const auto& p : generics) {
            args->push_back(TypeArgument{Type{p.name}, nullptr, p.span});
        }
        shape.args = std::move(args);
        const TypeParameters scope(program, generics);
        return resolve_type(program, unit, shape, written_span);
    }
    Type statement_target(Unit& unit, const StatementRecord& impl) {
        return conformance_target(unit, impl.target, impl.target_span);
    }
    std::optional<Type> statement_method_type(Unit& unit, Function& f, const std::string& method) {
        auto& impl = unit.module.statement_records[*f.conformance_statement];
        if (impl.poisoned || !impl.resolved_target) {
            throw Poisoned{};
        }
        const auto& target = *impl.resolved_target;
        if (program.structures->contains(target.name)) {
            return std::nullopt;
        }
        if (!impl_target(program, target)) {
            throw Poisoned{};
        }
        for (const auto& g : unit.module.functions) {
            // IS1 A6 slice 3: qualified members key apart (D719); same keys are E0101.
            if (&g != &f && g.conformance_statement && g.method_type && *g.method_type == target &&
                !g.conformance_qualifier && !f.conformance_qualifier &&
                g.name.substr(g.name.rfind('.') + 1) == method) {
                unit.source->fail(
                    "E0416",
                    "method '" + method + "' is already defined for " + display_type(target) +
                        " (another conformance); interfaces sharing a method name need "
                        "distinct methods or an adapter type",
                    f.span);
            }
        }
        return target;
    }
    // The struct a statement method belongs to. A failing case poisons the method quietly:
    // check_statements names the statement (non-struct target, alias, self-qualified path).
    // A foreign target (local interface, type elsewhere) registers the method on the struct,
    // one name per type (D566).
    std::map<std::string, Structure*>::iterator statement_structure(Unit& unit, Function& f,
                                                                    const std::string& owner,
                                                                    const std::string& method) {
        auto& impl = unit.module.statement_records[*f.conformance_statement];
        if (impl.poisoned || !impl.resolved_target) {
            throw Poisoned{};
        }
        auto found = program.structures->find(impl.resolved_target->name);
        if (found == program.structures->end()) {
            throw Poisoned{};
        }
        auto& structure = *found->second;
        if (structure.module_name == unit.module.name) {
            if (unit.module.name + '.' + owner != conformance_key(program, structure.type)) {
                throw Poisoned{};
            }
            return found;
        }
        if (!names_struct(unit, owner, structure)) {
            throw Poisoned{}; // check_statements reports the alias
        }
        if (!structure.interface_methods) {
            structure.interface_methods =
                std::make_unique<std::map<std::string, std::pair<Function*, const Module*>>>();
        }
        if (f.conformance_qualifier) {
            // IS1 A6 slice 3 (D719): qualified members key apart (`Mul<f32>.mul`); `v.m()`
            // reaches a sole one by name, several stay call-by-key (E0102 on `v.m()`).
            const auto key = qualified_member_name(f).substr(owner.size() + 1);
            auto& methods = *structure.interface_methods;
            if (auto plain = methods.find(method); plain != methods.end()) {
                if (plain->second.first && plain->second.first->conformance_qualifier) {
                    methods.erase(plain);
                }
            } else if (!std::ranges::any_of(methods, [&](const auto& m) {
                           return m.second.first && m.second.first != &f &&
                                  m.second.first->conformance_qualifier &&
                                  m.first.ends_with('.' + method);
                       })) {
                methods[method] = {&f, &unit.module};
            }
            methods[key] = {&f, &unit.module};
            return found;
        }
        // is1-a6c review SHOULD: a sole qualified member's plain-name alias never clashes; the
        // plain method takes the name (same result whichever is declared first).
        const auto alias = structure.interface_methods->find(method);
        bool clash = alias != structure.interface_methods->end() &&
                     !(alias->second.first && alias->second.first->conformance_qualifier);
        for (const auto& other : program.units) {
            if (other->module.name != structure.module_name) {
                continue;
            }
            for (const auto& g : other->module.functions) {
                clash = clash || g.name == structure.name + '.' + method;
            }
        }
        for (const auto& field : structure.fields) {
            clash = clash || field.name == method;
        }
        if (clash) {
            unit.source->fail("E0416",
                              "method '" + method + "' is already defined for " +
                                  display_type(*impl.resolved_target) +
                                  " (inherent, field or another conformance); interfaces sharing a "
                                  "method name need distinct methods or an adapter type",
                              f.span);
        }
        (*structure.interface_methods)[method] = {&f, &unit.module};
        return found;
    }
    // An interface reference (`I`, `m::I`, `I<A>`) of an impl or a conformance item: the
    // interface, its module and unit, and its resolved type arguments (D571).
    // NOLINTNEXTLINE(bugprone-exception-escape): std::map move allocates on MSVC (Conformance)
    struct ResolvedInterface {
        Interface* interface = nullptr;
        Module* home = nullptr;
        Unit* owner = nullptr;
        std::string instance;
        std::map<std::string, Type> arguments;
        std::vector<Type> instance_arguments;
        bool local_argument = false;
    };
    // `self_type` yields the implementing type for a defaulted `Rhs = Self` argument (c7).
    // R5.7b (D840): a conformance's `impl unsafe I` must match I's safety. Implementing an
    // `unsafe interface` is the unsafe act (its callers trust the contract), so a plain
    // `impl I` is E0422; `unsafe` on a safe interface is E0102 (D703; Share / Transfer are
    // E0901 before this, at the written name). Both report and continue: the conformance still
    // registers, so its uses stay quiet (one diagnostic per mistake).
    static void check_conformance_safety(Source& source, bool unsafe_marker,
                                         const Interface& interface, Span span) {
        if (interface.unsafe_interface == unsafe_marker) {
            return;
        }
        std::string message;
        if (interface.unsafe_interface) {
            message = "interface ";
            message += interface.name;
            message += " is an unsafe interface; write `impl unsafe ";
            message += interface.name;
            message += "` and keep its documented contract";
        } else {
            message = "'unsafe' marks only a conformance to an unsafe interface or ";
            message += "Share / Transfer (D703); interface ";
            message += interface.name;
            message += " is safe";
        }
        try {
            source.fail(interface.unsafe_interface ? "E0422" : "E0102", message, span);
        } catch (const Stop&) { // NOLINT(bugprone-empty-catch): reported; checking goes on
        }
    }
    ResolvedInterface resolve_interface(Unit& unit, const Type& written, Span span,
                                        const std::function<Type()>& self_type = {}) {
        auto& module = unit.module;
        auto& source = *unit.source;
        const std::string path = written.name;
        if (written.form != Type::Named) {
            source.fail("E0102", "an impl names an interface", span);
        }
        Module* home = &module;
        std::string name = path;
        if (auto dot = path.rfind('.'); dot != std::string::npos) {
            std::tie(home, name) =
                exact_member(program, unit, path.substr(0, dot), path.substr(dot + 1));
            if (!home) {
                source.fail("E0102", "unknown interface '" + path + "'", span);
            }
        } else if (Module* imported = imported_interface(program, unit, name)) {
            home = imported;
        }
        Interface* interface = nullptr;
        for (auto& candidate : home->interfaces) {
            if (candidate.name == name) {
                interface = &candidate;
            }
        }
        if (!interface && path == "Plain") {
            // D575: Plain holds exactly when inferred (spec section 15 rule 7).
            source.fail("E0832",
                        "'Plain' is inferred from the type's layout and cannot be "
                        "implemented",
                        span);
        }
        if (!interface) {
            source.fail("E0102", "unknown interface '" + path + "'", span);
        }
        if (interface->poisoned) {
            throw Poisoned{};
        }
        // D571: `impl I<A, B> for T` binds each interface parameter to a resolved type.
        std::map<std::string, Type> arguments;
        const std::string instance = home->name + '.' + interface->name;
        // Resolved types compare structurally, so `I<i32?>` and `I<u8?>` stay apart.
        std::vector<Type> instance_arguments;
        bool local_argument = false;
        const size_t given = written.args ? written.args->size() : 0;
        // R4c c7: trailing parameters with a default (`Rhs = Self`) may be left out.
        size_t required = interface->generics.size();
        while (required > 0 && interface->generics[required - 1].default_type) {
            --required;
        }
        if (given < required || given > interface->generics.size()) {
            source.fail("E0102",
                        "interface " + path + " takes " +
                            std::to_string(interface->generics.size()) + " type argument(s), " +
                            std::to_string(given) + " given",
                        span);
        }
        for (size_t i = 0; i < given; ++i) {
            const auto& argument = (*written.args)[i];
            if (argument.value) {
                source.fail("E0102", "interface type arguments are types", span);
            }
            auto resolved = resolve_type(program, unit, argument.type, span);
            instance_arguments.push_back(resolved);
            if (auto s = program.structures->find(resolved.name); s != program.structures->end()) {
                local_argument = local_argument || s->second->module_name == module.name;
            }
            if (auto e = program.enumerations->find(resolved.name);
                e != program.enumerations->end()) {
                local_argument = local_argument || e->second->module_name == module.name;
            }
            arguments.emplace(interface->generics[i].name, std::move(resolved));
        }
        for (size_t i = given; i < interface->generics.size(); ++i) {
            const auto& fallback = *interface->generics[i].default_type;
            Type resolved;
            if (fallback.form == Type::Named && fallback.name == "Self" && !fallback.args) {
                if (!self_type) {
                    source.fail("E0102",
                                "interface " + path + " needs its type argument(s) written here",
                                span);
                }
                resolved = self_type();
            } else {
                // A concrete default resolves where the interface is declared.
                Unit* declaring = &unit;
                for (auto& u : program.units) {
                    if (&u->module == home) {
                        declaring = u.get();
                    }
                }
                resolved = resolve_type(program, *declaring, fallback, span);
            }
            instance_arguments.push_back(resolved);
            arguments.emplace(interface->generics[i].name, std::move(resolved));
        }
        if (home != &module && !interface->public_symbol) {
            source.fail("E0111", "interface '" + path + "' is private to module " + home->name,
                        span);
        }
        Unit* owner = nullptr;
        for (auto& u : program.units) {
            if (&u->module == home) {
                owner = u.get();
            }
        }
        return {interface,
                home,
                owner,
                instance,
                std::move(arguments),
                std::move(instance_arguments),
                local_argument};
    }
    // A method meets requirement r of conformance c: parameter count, `unsafe`, every
    // parameter / result type once Self / Self.Name / interface args are c's, and the
    // returned borrow's source (spec 11).
    // (interface module.name, target) -> the type argument lists declared in the unit being
    // checked, by its impls and its list conformances alike (one conformance each, E0418).
    std::map<std::pair<std::string, std::string>, std::vector<std::vector<Type>>> declared;
    // DF.3b (D124): a plain `type X;` is owned in every conformance (generic bodies store
    // `T.X` freely); only `ref type X;` admits a borrowed type (reference, view, ref struct).
    template <class Source>
    static void associated_capability_fails(Source& source, const Interface& interface,
                                            const std::string& name, const Type& resolved,
                                            Span span) {
        for (const auto& a : interface.types) {
            if (a.name == name && !a.ref &&
                (stores_borrow(resolved) || resolved.contains_ref_struct())) {
                std::string message = "associated type '";
                message += name;
                message += "' is owned (`type ";
                message += name;
                message += ";`), so it cannot be borrowed; declare `ref type ";
                message += name;
                message += ";` in the interface";
                source.fail("E0204", std::move(message), span);
            }
        }
    }
    // DF.3b (D124): whether `t` names `Self.X` for an associated type X declared `ref type`.
    static bool mentions_ref_associated(const Interface& interface, const Type& t) {
        if (t.form == Type::Named && t.name.starts_with("Self.")) {
            const auto name = t.name.str().substr(5);
            return std::ranges::any_of(interface.types,
                                       [&](const auto& a) { return a.name == name && a.ref; });
        }
        return (t.element && mentions_ref_associated(interface, *t.element)) ||
               (t.error && mentions_ref_associated(interface, *t.error));
    }
    // DF.3b (D124, K15): a result typed `Self.X` (X ref) depends on the loans the `self` value
    // holds, never on the call's receiver borrow: the impl must name a field (`from
    // self.rest`); `from self` (explicit or default) would lend the receiver (E0204).
    template <class Source>
    void lending_fails(Source& source, const Function& r, const Function& f, const Conformance& c) {
        if (!mentions_ref_associated(*c.interface, r.result) || !f.result.contains_borrow()) {
            return;
        }
        if (f.parameters.empty() || f.parameters[0].name != "self" || f.borrow_from != "self" ||
            f.borrow_from_fields.empty() || !f.borrow_from_more.empty()) {
            source.fail("E0204",
                        "a `ref type` result borrows only the loans `self` holds, not `self` "
                        "itself (a lending impl); write `from self.field` naming a borrowed field",
                        f.span);
        }
    }
    // DF.3b (D124): a generic body ties a bound call's `I.X` result (X ref) to the receiver, so the
    // requirement itself must name the receiver as the source (default or `from self`, no `from
    // a, b`); otherwise an impl `from self.m` would be called as if it borrowed a key (E0204).
    template <class Source>
    static void requirement_lends_fails(Source& source, const Interface& interface,
                                        const Function& r) {
        if (!mentions_ref_associated(interface, r.result)) {
            return;
        }
        const bool receiver = !r.parameters.empty() && r.parameters[0].name == "self";
        if (!receiver || (!r.borrow_from.empty() && r.borrow_from != "self") ||
            !r.borrow_from_more.empty()) {
            source.fail("E0204",
                        "a requirement whose result names a `ref type` borrows the receiver: "
                        "take `self` and write no `from` (or `from self`)",
                        r.span);
        }
    }
    bool signature_matches(const Function& r, const Function& f, Conformance& c) {
        // A method's own type parameters (past the owner's, D476) must match the
        // requirement's: a generic `fn S.get<T>` cannot meet a non-generic requirement
        // (is1-a4 review; a bound call would have no instance to link).
        bool same = r.parameters.size() == f.parameters.size() &&
                    f.generics.size() - std::min(f.owner_generics, f.generics.size()) ==
                        r.generics.size() &&
                    r.unsafe_function == f.unsafe_function &&
                    requirement_matches(r.result, f.result, c, r.span);
        for (size_t i = 0; same && i < f.parameters.size(); ++i) {
            same = requirement_matches(r.parameters[i].type, f.parameters[i].type, c,
                                       r.parameters[i].span);
        }
        // The returned borrow's source, explicit `from` or implicit (receiver, else
        // the one borrowed input), on the written types (Self never borrows). A requirement's
        // named parts borrow as resolved: a written `StringView` is a ref struct only once
        // resolved (SA.7: `fmt::Describe.description` returns one).
        const auto borrows = [&](const Function& g, const Type& t) {
            if (&g != &r || t.contains_borrow() || mentions_self(*c.interface, t)) {
                return t.contains_borrow();
            }
            const auto found = requirement_parts.find(&t);
            return (found != requirement_parts.end() ? found->second
                                                     : resolve_type(program, *c.owner, t, r.span))
                .contains_borrow();
        };
        auto from = [&](const Function& g) -> std::optional<size_t> {
            std::optional<size_t> found;
            for (size_t i = 0; i < g.parameters.size(); ++i) {
                const auto& p = g.parameters[i];
                if (!g.borrow_from.empty() ? p.name == g.borrow_from
                                           : borrows(g, p.type) && !found) {
                    found = i;
                }
                if (g.borrow_from.empty() && i == 0 && found && p.name == "self") {
                    break;
                }
            }
            return borrows(g, g.result) ? found : std::nullopt;
        };
        // R4-14 (D949): `from a, b` sets match in any order.
        auto more = [](const Function& g) {
            std::vector<size_t> listed;
            for (size_t i = 0; i < g.parameters.size(); ++i) {
                const auto& name = g.parameters[i].name;
                if (name == g.borrow_from ||
                    std::find(g.borrow_from_more.begin(), g.borrow_from_more.end(), name) !=
                        g.borrow_from_more.end()) {
                    listed.push_back(i);
                }
            }
            return listed;
        };
        if (mentions_ref_associated(*c.interface, r.result)) {
            return same; // lending_fails checked the impl's contract (D124)
        }
        if (!r.borrow_from_more.empty() || !f.borrow_from_more.empty()) {
            same = same && more(r) == more(f);
        } else {
            same = same && from(r) == from(f);
        }
        same = same && r.borrow_from_fields == f.borrow_from_fields;
        return same;
    }
    // IS1 A3 (spec 11, D700): a statement `T impl I<..>;` is checked like an impl: it becomes
    // one StatementRecord (statement = true) and the module's `fn T.m` / `fn q::Sq.m` /
    // `type T.Name` naming T join the statement whose interface declares that name (the first
    // statement for T when none does; check_statements then reports E0413). The decl
    // keeps its statement record index, so a recheck does not add it again.
    const Interface* written_interface(Unit& unit, const Type& written) {
        const std::string path = written.name;
        Module* home = &unit.module;
        std::string name = path;
        if (auto dot = path.rfind('.'); dot != std::string::npos) {
            std::tie(home, name) =
                exact_member(program, unit, path.substr(0, dot), path.substr(dot + 1));
        } else if (Module* imported = imported_interface(program, unit, name)) {
            home = imported;
        }
        if (home) {
            for (const auto& candidate : home->interfaces) {
                if (candidate.name == name) {
                    return &candidate;
                }
            }
        }
        return nullptr;
    }
    // E0418 across modules: at most one (I, args, T) conformance in the whole program.
    void claim_conformance(Source& source, const Interface* interface, const std::string& key,
                           const std::vector<Type>& arguments, const Module& module, Span span,
                           const std::string& path, const Type& target) {
        std::string text;
        for (const auto& a : arguments) {
            text += display_type(a) + ',';
        }
        auto [found, fresh] = program.conformance_homes.emplace(
            std::tuple<const Interface*, std::string, std::string>{interface, key, text}, &module);
        if (!fresh && found->second != &module) {
            source.fail("E0418",
                        "interface " + path + " is already declared for " + display_type(target) +
                            " in module " + found->second->name,
                        span);
        }
    }
    // IS1 A8 (D727, user 2026-11-22): one spelling for a generic owner's members, the owner's
    // params implicit (`fn Holder.I<A>.m`, D476); written args are no specialization (D725).
    void reject_explicit_owner_args(Unit& unit) {
        for (const auto& written : unit.module.explicit_owner_args) {
            // The owner's declaration read in its module's own lists (an imported module's
            // types may not be registered yet while this unit declares).
            std::string dotted = written.owner; // `q::Holder` -> `q.Holder` (module_member)
            for (auto at = dotted.find("::"); at != std::string::npos; at = dotted.find("::", at)) {
                dotted.replace(at, 2, ".");
            }
            const Module* home = &unit.module;
            std::string local = dotted;
            if (auto member = module_member(program, unit, dotted)) {
                home = member->first;
                local = member->second;
            }
            const std::vector<GenericParam>* generics = nullptr;
            const char* keyword = "enum ";
            for (const auto& st : home->structures) {
                if (st.name == local && !st.generics.empty()) {
                    generics = &st.generics;
                    keyword = "struct ";
                }
            }
            for (const auto& en : home->enumerations) {
                if (en.name == local && !en.generics.empty()) {
                    generics = &en.generics;
                }
            }
            // A generic alias owner (`type Twin<T> = Holder<T>`) names its own params; members on
            // it never get those params (hardening-debt), so the suggestion names the target.
            std::string suggestion = written.suggestion;
            for (const auto& al : home->aliases) {
                if (al.name == local && !al.generics.empty()) {
                    generics = &al.generics;
                    keyword = "type ";
                    const size_t head = suggestion.find(' ') + 1; // after `fn ` / `type `
                    if (al.target.form == Type::Named && head != 0 &&
                        suggestion.compare(head, written.owner.size(), written.owner) == 0) {
                        std::string target = al.target.name;
                        for (auto at = target.find('.'); at != std::string::npos;
                             at = target.find('.', at + 2)) {
                            target.replace(at, 1, "::");
                        }
                        const auto qualifier = written.owner.rfind("::");
                        if (target.find("::") == std::string::npos &&
                            qualifier != std::string::npos) {
                            target.insert(0, written.owner, 0, qualifier + 2);
                        }
                        suggestion.replace(head, written.owner.size(), target);
                    }
                }
            }
            std::string message;
            if (generics) {
                std::string params;
                for (const auto& g : *generics) {
                    params += (params.empty() ? "" : ", ") + g.name;
                }
                message = "parameters come from `" + std::string(keyword) + written.owner + '<' +
                          params + ">`; write `";
                message += suggestion;
                message += '`';
            } else {
                message = "`" + written.owner + "` takes no parameters here; write `" +
                          written.suggestion + '`';
            }
            unit.source->fail("E0419", message, written.span);
        }
    }
    // H4.1 (spec 12 rule 7, memory-model.md E): whether a `///` line sits directly above the
    // line holding `offset` (the declaration's first token).
    static bool doc_comment_above(std::string_view text, size_t offset) {
        const size_t line_start =
            offset == 0 ? std::string_view::npos : text.rfind('\n', offset - 1);
        if (line_start == std::string_view::npos || line_start == 0) {
            return false;
        }
        const size_t previous = text.rfind('\n', line_start - 1);
        const size_t from = previous == std::string_view::npos ? 0 : previous + 1;
        auto line = text.substr(from, line_start - from);
        const size_t first = line.find_first_not_of(" \t");
        return first != std::string_view::npos && line.substr(first).starts_with("///");
    }
    // H4.1: `struct T impl unsafe Share { .. }` / `impl unsafe Transfer` sets the declaration's
    // override before any bound reads it; the declaration needs a `///` invariant comment
    // (E0863). The safe spelling `impl Share` is E0863 too (the property is inferred). H4.1b
    // (D-H4.2): the statement form `Mutex<T: Transfer> impl unsafe Share;` (in the type's own
    // module only, the marker exception to E0415; `///` above the statement) grants the marker
    // to the instances whose arguments meet the head's bounds (marker_rule).
    void register_marker_overrides(Unit& unit) {
        auto& module = unit.module;
        auto& source = *unit.source;
        std::set<std::pair<std::string, bool>> seen; // (type, share) already opted in
        for (auto& decl : module.conformances) {
            const std::string path = decl.interface_type.name;
            if (!marker_override(unit, decl)) {
                if (!decl.statement_generics.empty() && !conditional_conformance(module, decl)) {
                    each(source, decl, [&] {
                        source.fail("E0102",
                                    "a bounded statement head (`Box<T: ops::Eq> impl ops::Eq;`) "
                                    "names a generic struct / enum of this module and all its "
                                    "parameters in order, or is `impl unsafe Share` / "
                                    "`impl unsafe Transfer`",
                                    decl.target_span);
                    });
                }
                continue;
            }
            each(source, decl, [&] {
                if (!decl.unsafe_marker) {
                    std::string message = "'";
                    message += path;
                    message += "' is inferred from the type's parts; a type whose invariant makes "
                               "it safe anyway writes `impl unsafe ";
                    message += path;
                    message += "` with a `///` comment stating that invariant";
                    source.fail("E0863", message, decl.interface_span);
                }
                const bool share = path == "Share";
                const std::string target = decl.target.name.str();
                Structure* structure = nullptr;
                Enumeration* enumeration = nullptr;
                Span owner_span;
                if (decl.statement || !decl.owner) {
                    for (auto& s : module.structures) {
                        if (s.name == target) {
                            structure = &s;
                        }
                    }
                    for (auto& e : module.enumerations) {
                        if (e.name == target) {
                            enumeration = &e;
                        }
                    }
                    if (decl.target.form != Type::Named || (!structure && !enumeration)) {
                        // D-H4.2: the marker-only exception to E0415 is the type's own module.
                        std::string message = "a marker statement `";
                        message += qualifier_text(decl.target);
                        message += " impl unsafe ";
                        message += path;
                        message += ";` belongs in the module that declares the type (D-H4.2)";
                        source.fail("E0415", message, decl.target_span);
                    }
                    owner_span = decl.target_span;
                } else if (decl.owner_enumeration) {
                    enumeration = &module.enumerations[*decl.owner];
                    owner_span = enumeration->span;
                } else {
                    structure = &module.structures[*decl.owner];
                    owner_span = structure->span;
                }
                if (!seen.insert({target, share}).second) {
                    std::string message = "'";
                    message += target;
                    message += "' already opts in to ";
                    message += path;
                    message += "; one `impl unsafe ";
                    message += path;
                    message += "` per type (list or statement)";
                    source.fail("E0418", message, decl.span);
                }
                if (!doc_comment_above(source.text, owner_span.start)) {
                    std::string message = "`impl unsafe ";
                    message += path;
                    message += "` on '";
                    message += target;
                    message += "' needs a `///` comment directly above the ";
                    message += decl.statement ? "statement" : "declaration";
                    message += " stating the invariant that makes it ";
                    message += path;
                    source.fail("E0863", message, decl.span);
                }
                const auto& generics = structure ? structure->generics : enumeration->generics;
                std::vector<uint8_t> needs;
                if (decl.statement) {
                    needs = marker_needs(unit, decl, generics);
                }
                if (structure) {
                    (share ? structure->unsafe_share : structure->unsafe_transfer) = true;
                    (share ? structure->share_needs : structure->transfer_needs) = std::move(needs);
                } else {
                    (share ? enumeration->unsafe_share : enumeration->unsafe_transfer) = true;
                    (share ? enumeration->share_needs : enumeration->transfer_needs) =
                        std::move(needs);
                }
            });
        }
    }
    // H4.1b (D-H4.2): the statement head's per-parameter marker needs (MarkerNeed bits), all
    // zero when no head parameter has a bound. The head names every type parameter of the type
    // by its declared name, in order (`Mutex<T: Transfer>` or plain `Wrap<T>`, D858), so a head
    // never reads as one instance (`Wrap<i32>`); bounds are Share / Transfer only.
    std::vector<uint8_t> marker_needs(Unit& unit, const ConformanceDecl& decl,
                                      const std::vector<GenericParam>& generics) {
        auto& source = *unit.source;
        std::vector<uint8_t> needs;
        std::vector<std::pair<std::string, Span>> names;
        bool any = false;
        if (!decl.statement_generics.empty()) {
            for (const auto& p : decl.statement_generics) {
                names.emplace_back(p.name, p.span);
                uint8_t need = 0;
                for (const auto& bound : p.bounds) {
                    if ((bound != "Share" && bound != "Transfer") || scope_item(unit, bound) ||
                        p.const_type) {
                        std::string message = "a marker statement bounds its parameters by "
                                              "`Share` / `Transfer` only; '";
                        message += p.name;
                        message += ": ";
                        message += bound;
                        message += "' is not a marker condition";
                        source.fail("E0863", message, p.span);
                    }
                    need |= bound == "Share" ? marker_need_share : marker_need_transfer;
                }
                any = any || need != 0;
                needs.push_back(need);
            }
        } else if (decl.target.args) {
            for (const auto& argument : *decl.target.args) {
                if (argument.value || argument.type.form != Type::Named || argument.type.args ||
                    argument.type.name.str().find("::") != std::string::npos) {
                    source.fail("E0863",
                                "a marker statement names the type's parameters "
                                "(`Wrap<T: Share> impl unsafe Share;`), not type arguments",
                                decl.target_span);
                }
                names.emplace_back(argument.type.name.str(), argument.span);
                needs.push_back(0);
            }
        }
        if (needs.size() != generics.size() && (!needs.empty() || !generics.empty())) {
            std::string message = "'";
            message += decl.target.name.str();
            message += "' has ";
            message += std::to_string(generics.size());
            message += " type parameter(s); the marker statement names ";
            message += std::to_string(needs.size());
            source.fail("E0102", message, decl.target_span);
        }
        for (size_t i = 0; i < names.size(); ++i) {
            if (names[i].first != generics[i].name) {
                std::string message = "a marker statement names the type's parameters as "
                                      "declared: '";
                message += generics[i].name;
                message += "', not '";
                message += names[i].first;
                message += "' (a head is every instance, not one type argument)";
                source.fail("E0863", message, names[i].second);
            }
        }
        return any ? needs : std::vector<uint8_t>{};
    }
    void desugar_statements(Unit& unit) {
        auto& module = unit.module;
        auto& source = *unit.source;
        const auto local_type = [&](const std::string& name) {
            return std::ranges::any_of(module.structures,
                                       [&](const auto& s) { return s.name == name; }) ||
                   std::ranges::any_of(module.enumerations,
                                       [&](const auto& e) { return e.name == name; });
        };
        // (target spelling, statement record index) of each checked statement; failed targets.
        std::vector<std::pair<std::string, size_t>> made;
        std::set<std::string> failed;
        for (auto& decl : module.conformances) {
            if (!decl.statement) {
                continue;
            }
            const std::string target = decl.target.name.str();
            if (decl.statement_record) {
                made.emplace_back(target, *decl.statement_record);
                continue;
            }
            each(source, decl, [&] {
                const std::string path = decl.interface_type.name;
                if (marker_override(unit, decl)) {
                    return; // H4.1: a marker override (register_marker_overrides)
                }
                if (path == "Plain" && !written_interface(unit, decl.interface_type)) {
                    // D575: the same refusal as the list form, before placement rules.
                    source.fail("E0832",
                                "'Plain' is inferred from the type's layout and cannot be "
                                "implemented",
                                decl.interface_span);
                }
                // is1-a7 review: hints print the interface with its args (`Mul<f32>`).
                const std::string written = qualifier_text(decl.interface_type);
                // The list form of a local type: `struct Holder<T> impl I { .. }` (D702).
                const auto list_form = [&](const std::string& name) {
                    const std::vector<GenericParam>* generics = nullptr;
                    std::string text = "struct ";
                    for (const auto& s : module.structures) {
                        if (s.name == name) {
                            generics = &s.generics;
                        }
                    }
                    for (const auto& en : module.enumerations) {
                        if (en.name == name) {
                            generics = &en.generics;
                            text = "enum ";
                        }
                    }
                    text += name;
                    if (generics && !generics->empty()) {
                        for (size_t i = 0; i < generics->size(); ++i) {
                            text += (i ? ", " : "<") + (*generics)[i].name;
                        }
                        text += '>';
                    }
                    text += " impl ";
                    text += written;
                    text += " { .. }";
                    return text;
                };
                if (decl.target.form == Type::Named && !decl.target.args && local_type(target)) {
                    // D702: one spelling per place.
                    std::string message = "conformance statement for " + target;
                    message += " in its own module; list it on the declaration: `";
                    message += list_form(target);
                    message += '`';
                    source.fail("E0415", message, decl.span);
                }
                if (decl.target.form == Type::Named && decl.target.args) {
                    // D725: a conformance covers every instance of a generic type (spec 11,
                    // D479); one instance cannot conform alone (no specialization). A local
                    // type lists it on its declaration (D702), a foreign one writes the
                    // statement for the bare template.
                    const std::string bare = decl.target.name.str();
                    const bool local = local_type(bare);
                    const bool generic =
                        !local ||
                        std::ranges::any_of(
                            module.structures,
                            [&](const auto& s) { return s.name == bare && !s.generics.empty(); }) ||
                        std::ranges::any_of(module.enumerations, [&](const auto& en) {
                            return en.name == bare && !en.generics.empty();
                        });
                    std::string message = "a conformance statement names one instance of ";
                    message += generic ? "generic type '" : "type '";
                    message += bare;
                    message += "'; a conformance covers every instance: ";
                    if (local) {
                        message += "list it on the declaration: `";
                        message += list_form(bare);
                        message += '`';
                    } else {
                        message += "write `";
                        message += bare;
                        message += " impl ";
                        message += written;
                        message += ";`";
                    }
                    message += " (conditional conformance is a later addition, D705)";
                    source.fail("E0102", message, decl.target_span);
                }
                if (decl.target.form != Type::Named) {
                    source.fail("E0901",
                                "a conformance statement for a compound type is not implemented; "
                                "name a primitive, struct or enum",
                                decl.target_span);
                }
                StatementRecord impl;
                impl.interface_type = decl.interface_type;
                impl.target = decl.target;
                impl.span = decl.span;
                impl.interface_span = decl.interface_span;
                impl.target_span = decl.target_span;
                impl.target_conditions = decl.target_conditions;
                impl.unsafe_marker = decl.unsafe_marker;
                decl.statement_record = module.statement_records.size();
                module.statement_records.push_back(std::move(impl));
                made.emplace_back(target, *decl.statement_record);
            });
            if (decl.poisoned) {
                failed.insert(target);
            }
        }
        if (made.empty() && failed.empty()) {
            return;
        }
        // The statements of T whose interface declares `name` (requirement or associated
        // type), in statement order; the first statement for T when none does (E0413 there).
        // One `fn T.m` meets every same-named requirement (spec 11, like the list form).
        const auto owners_of = [&](const std::string& target, const std::string& name,
                                   bool type) -> std::vector<size_t> {
            std::optional<size_t> first;
            std::vector<size_t> owners;
            for (const auto& [spelled, index] : made) {
                if (spelled != target) {
                    continue;
                }
                first = first ? first : index;
                const auto* interface =
                    written_interface(unit, module.statement_records[index].interface_type);
                if (interface &&
                    (type ? std::ranges::any_of(interface->types,
                                                [&](const auto& a) { return a.name == name; })
                          : std::ranges::any_of(interface->requirements,
                                                [&](const auto& r) { return r.name == name; }))) {
                    owners.push_back(index);
                }
            }
            if (owners.empty() && first) {
                owners.push_back(*first);
            }
            return owners;
        };
        const auto owner_of = [&](const std::string& target, const std::string& name,
                                  bool type) -> std::optional<size_t> {
            auto owners = owners_of(target, name, type);
            return owners.empty() ? std::nullopt : std::optional<size_t>(owners.front());
        };
        // IS1 A6 slice 3 (D721): a qualified member `fn u32.Mul<f32>.mul` belongs to the
        // statement of its target whose interface + args read the same as its qualifier
        // (written spelling, like D720); none -> left to the declare pass's E0413.
        std::set<std::pair<size_t, std::string>> claimed; // (statement, method)
        for (auto& f : module.functions) {
            if (f.conformance_statement || !f.conformance_qualifier) {
                continue;
            }
            const auto dot = f.name.rfind('.');
            const auto target = f.name.substr(0, dot);
            if (failed.contains(target)) {
                f.poisoned = true;
                continue;
            }
            const auto* wanted = written_interface(unit, *f.conformance_qualifier);
            const auto text = qualifier_text(*f.conformance_qualifier);
            // D726: else the same type + interface + args read through any alias / path.
            const auto canonical_target = spelling_key(program, unit, Type{target});
            const auto canonical_qualifier = spelling_key(program, unit, *f.conformance_qualifier);
            for (const auto& [spelled, index] : made) {
                const auto& written = module.statement_records[index].interface_type;
                const bool same_target =
                    spelled == target ||
                    (canonical_target &&
                     spelling_key(program, unit, Type{spelled}) == canonical_target);
                const bool same_qualifier =
                    (wanted && written_interface(unit, written) == wanted &&
                     qualifier_text(written) == text) ||
                    (canonical_qualifier &&
                     spelling_key(program, unit, written) == canonical_qualifier);
                if (same_target && same_qualifier) {
                    f.conformance_statement = index;
                    claimed.emplace(index, f.name.substr(dot + 1));
                    break;
                }
            }
        }
        for (auto& f : module.functions) {
            if (f.conformance_statement || f.conformance_qualifier) {
                continue;
            }
            const auto dot = f.name.rfind('.');
            if (dot == std::string::npos) {
                continue;
            }
            const auto target = f.name.substr(0, dot);
            if (failed.contains(target)) {
                f.poisoned = true; // the statement's own error is reported
                continue;
            }
            const auto method = f.name.substr(dot + 1);
            auto owners = owners_of(target, method, false);
            // A requirement a qualified member meets is not met twice (D721).
            const auto before = owners.size();
            std::erase_if(owners, [&](size_t i) { return claimed.contains({i, method}); });
            if (before && owners.empty()) {
                enter(source, f, [&] {
                    source.fail("E0416",
                                "method '" + f.name +
                                    "' is already met by a qualified member of the same "
                                    "conformance; keep one",
                                f.span);
                });
                continue;
            }
            if (!owners.empty()) {
                f.conformance_statement = owners.front();
                f.also_implements.assign(owners.begin() + 1, owners.end());
            }
        }
        for (auto& d : module.associated_definitions) {
            const auto target = d.owner.name.str();
            if (failed.contains(target)) {
                d.poisoned = true;
                continue;
            }
            if (d.statement || d.poisoned) {
                continue;
            }
            std::optional<size_t> index;
            if (d.interface) {
                for (const auto& [spelled, made_index] : made) {
                    if (spelled == target &&
                        module.statement_records[made_index].interface_type.name ==
                            d.interface->name) {
                        index = made_index;
                    }
                }
            } else {
                index = owner_of(target, d.name, true);
            }
            if (index) {
                d.statement = true;
                module.statement_records[*index].types.push_back(
                    AssociatedType{d.name, d.type, d.span});
            }
        }
    }
    void check_statements(Unit& unit) {
        auto& module = unit.module;
        auto& source = *unit.source;
        declared.clear();
        for (size_t index = 0; index < module.statement_records.size(); ++index) {
            auto& impl = module.statement_records[index];
            each(source, impl, [&] {
                const std::string path = impl.interface_type.name;
                auto resolved = resolve_interface(unit, impl.interface_type, impl.interface_span,
                                                  [&] { return *impl.resolved_target; });
                Interface* interface = resolved.interface;
                check_conformance_safety(source, impl.unsafe_marker, *interface, impl.span);
                Module* home = resolved.home;
                Unit* owner = resolved.owner;
                const std::string& instance = resolved.instance;
                auto& arguments = resolved.arguments;
                auto& instance_arguments = resolved.instance_arguments;
                const bool local_argument = resolved.local_argument;
                const auto& target = *impl.resolved_target;
                // A statement reads in its own spelling (`u32 impl Hash`, D715).
                const std::string what = display_type(target) + " impl " + path;
                auto structure = program.structures->find(target.name);
                auto enumeration = program.enumerations->find(target.name);
                const bool primitive = structure == program.structures->end() &&
                                       impl_target(program, target) &&
                                       enumeration == program.enumerations->end();
                if (structure == program.structures->end() && !impl_target(program, target)) {
                    source.fail("E0901", "impls for this kind of type are not implemented",
                                impl.target_span);
                }
                // A primitive has no defining module: only the interface's module may impl
                // for it (D570; spec 11 coherence).
                std::string type_module, type_name = target.name;
                bool type_public = true;
                if (structure != program.structures->end()) {
                    type_module = structure->second->module_name;
                    type_name = structure->second->name;
                    type_public = structure->second->public_symbol;
                } else if (!primitive) {
                    type_module = enumeration->second->module_name;
                    type_name = enumeration->second->name;
                    type_public = enumeration->second->public_symbol;
                }
                const bool foreign = type_module != module.name;
                // Spec 11 coherence, one rule (D700): the module defines T, I or a type in
                // I's arguments (`f32 impl Mul<Vec3>;` lives in Vec3's module).
                if (foreign && home != &module && !local_argument) {
                    source.fail("E0415",
                                "conformance " + what +
                                    " must be in the module defining one of its parts: "
                                    "the interface (" +
                                    home->name + ")" +
                                    (primitive ? "" : ", the type (" + type_module + ")") +
                                    " or a type in the interface's arguments" +
                                    (primitive ? "; a primitive has no module" : ""),
                                impl.span);
                }
                // The parser names each method after the written target; only the bare local
                // type name, or a module path to a foreign type, finds its type in the
                // signature pass (an alias or a path through the module's own name poisons the
                // methods quietly).
                if (primitive && impl.target.name != target.name) {
                    source.fail("E0111",
                                "conformance through an alias is not supported; name the "
                                "primitive '" +
                                    display_type(target) + "'",
                                impl.target_span);
                }
                if (foreign && !primitive &&
                    !names_type(unit, impl.target.name, type_name, type_module)) {
                    source.fail("E0111",
                                "conformance through an alias is not supported; name the type "
                                "by its module path",
                                impl.target_span);
                }
                const auto key = conformance_key(program, target); // D479: template's name
                if (!foreign && module.name + '.' + impl.target.name != key) {
                    source.fail("E0111",
                                std::string(impl.target.name.find('.') != std::string::npos
                                                ? "conformance through a qualified path"
                                                : "conformance through an alias") +
                                    " is not supported; name the struct '" +
                                    target.name.substr(module.name.size() + 1) + "'",
                                impl.target_span);
                }
                auto& lists = declared[{instance, target.name.str()}];
                if (std::ranges::find(lists, instance_arguments) != lists.end()) {
                    source.fail("E0418",
                                "interface " + path + " is already implemented for " +
                                    display_type(target),
                                impl.span);
                }
                claim_conformance(source, interface, conformance_key(program, target),
                                  instance_arguments, module, impl.span, path, target);
                // IS1 A6 slice 3: the conformance_methods args text (check_conformances').
                std::string arguments_text;
                for (const auto& a : instance_arguments) {
                    arguments_text += display_type(a) + ',';
                }
                lists.push_back(std::move(instance_arguments));
                // Bound satisfaction (c3 slice 2) trusts the declaration; its body errors are
                // reported here, not again at every generic call. Bounds never name a generic
                // interface, so this key is (interface, type) only; the `declared` lists above
                // compare the interface's arguments structurally (E0418), so `Into<A>` and
                // `Into<B>` for one type are two impls sharing this one conformance entry.
                if (program.conformances.emplace(interface, key).second &&
                    &unit == program.units[0].get()) {
                    program.root_conformances.emplace(interface, key);
                }
                Conformance c{owner, &target, {}, interface, std::move(arguments)};
                for (auto& a : impl.types) {
                    bool required = false;
                    for (const auto& r : interface->types) {
                        required = required || r.name == a.name;
                    }
                    if (!required) {
                        source.fail("E0413",
                                    "'" + a.name + "' is not an associated type of " + path,
                                    a.span);
                    }
                    auto assoc_type = resolve_type(program, unit, *a.type, a.span);
                    a.resolved = assoc_type;
                    if (!c.types.emplace(a.name, assoc_type).second) {
                        source.fail("E0101", "duplicate associated type '" + a.name + "'", a.span);
                    }
                    associated_capability_fails(source, *interface, a.name, assoc_type, a.span);
                }
                for (const auto& r : interface->types) {
                    if (!c.types.contains(r.name)) {
                        source.fail("E0412", what + " is missing associated type '" + r.name + "'",
                                    impl.span);
                    }
                }
                // D475: `T.Name` maps through this once a generic instance binds T.
                if (&unit == program.units[0].get() &&
                    !program.associated_types.contains({interface, target.name.str()})) {
                    program.root_associated_types.emplace(interface, target.name.str());
                }
                program.associated_types[{interface, target.name.str()}] = c.types;
                if (!interface->generics.empty()) { // D737: also keyed with the args
                    const std::string with_args = target.name.str() + '|' + arguments_text;
                    if (&unit == program.units[0].get() &&
                        !program.associated_types.contains({interface, with_args})) {
                        program.root_associated_types.emplace(interface, with_args);
                    }
                    program.associated_types[{interface, with_args}] = c.types;
                }
                const bool exposed = interface->public_symbol && type_public;
                std::set<std::string> implemented;
                for (auto& f : module.functions) {
                    if (f.conformance_statement != index &&
                        std::ranges::find(f.also_implements, index) == f.also_implements.end()) {
                        continue;
                    }
                    const auto method = f.name.substr(f.name.rfind('.') + 1);
                    implemented.insert(method);
                    if (f.poisoned) {
                        continue; // its own error is reported
                    }
                    const Function* r = nullptr;
                    for (const auto& candidate : interface->requirements) {
                        if (candidate.name == method) {
                            r = &candidate;
                        }
                    }
                    if (!r) {
                        std::string message = "'" + method;
                        message += "' is not a requirement of ";
                        message += path;
                        source.fail("E0413", std::move(message), f.span);
                    }
                    operator_method_fails(source, *interface, f);
                    lending_fails(source, *r, f, c);
                    bool same = signature_matches(*r, f, c);
                    if (!same) {
                        std::string message = "'" + method;
                        message += "' does not match the signature ";
                        message += path;
                        message += " requires (after Self = ";
                        message += display_type(target);
                        message += ')';
                        source.fail("E0413", std::move(message), f.span);
                    }
                    if (exposed && !f.public_symbol) {
                        std::string message = "'" + method;
                        message += "' implements public interface ";
                        message += path;
                        message += " for a public type, so it must be 'pub'";
                        source.fail("E0417", std::move(message), f.span);
                    }
                    // IS1 A6 slice 3: bound dispatch reaches a statement's method by key
                    // (a qualified member has no `T.m` link name).
                    program.conformance_methods[{interface, key, arguments_text, method}] = {
                        &f, &module};
                }
                for (const auto& r : interface->requirements) {
                    if (!implemented.contains(r.name)) {
                        source.fail("E0412", what + " is missing method '" + r.name + "'",
                                    impl.span);
                    }
                }
            });
        }
    }
    // R5c.1 slice 3 (D-C294): resolve a conditional conformance's head bounds and record them
    // per template parameter; interface bounds only (a marker / closure condition is E0901).
    void register_conditions(Unit& unit, ConformanceDecl& decl, const Interface* interface,
                             const std::string& key) {
        const std::pair<const Interface*, std::string> slot{interface, key};
        if (decl.statement_generics.empty()) {
            program.conformance_conditions.erase(slot);
            return;
        }
        resolve_bounds(unit, decl.statement_generics);
        std::vector<std::vector<const Interface*>> conditions;
        conditions.reserve(decl.statement_generics.size());
        for (const auto& p : decl.statement_generics) {
            if (p.copy_bound || p.plain_bound || p.share_bound || p.transfer_bound ||
                p.fn_signature || (p.linear_bound && !p.linear)) {
                unit.source->fail("E0901",
                                  "a conditional conformance bound is an interface; marker and "
                                  "closure bounds are not implemented here",
                                  p.span);
            }
            std::vector<const Interface*> bounds;
            bounds.reserve(p.interfaces.size());
            for (const auto& [_, b] : p.interfaces) {
                bounds.push_back(b);
            }
            conditions.push_back(std::move(bounds));
        }
        program.conformance_conditions[slot] = std::move(conditions);
    }
    // R5c.1 slice 2 review: a bounded member `fn Owner<T: B>.m` answers only instances meeting
    // its bounds, but a conformance's method serves every instance of the owner and a bound
    // dispatch skips the added bounds. Slice 3 (D-C294): it may serve a conditional conformance
    // whose head names each of its bounds (`Box<T: ops::Eq> impl ops::Eq;`), as then only
    // instances meeting them conform; otherwise E0419 with that spelling.
    static void bounded_requirement_fails(Source& source, const std::string& path,
                                          const Function& f, const ConformanceDecl& decl) {
        for (size_t i = 0; i < f.owner_bounds.size() && i < f.generics.size(); ++i) {
            if (f.owner_bounds[i].bounds.empty()) {
                continue;
            }
            const auto& condition = i < decl.statement_generics.size()
                                        ? decl.statement_generics[i].interfaces
                                        : std::vector<std::pair<Unit*, const Interface*>>{};
            // merge_owner_bounds appends the member's bounds after the template's own; a builtin
            // marker / closure bound is never a condition (register_conditions).
            size_t added = 0;
            bool covered = true;
            for (const auto& b : f.owner_bounds[i].bounds) {
                if (b == "Copy" || b == "Linear" || b == "Plain" || b == "Share" ||
                    b == "Transfer" || b == "Fn" || b == "FnMut" || b == "FnOnce") {
                    covered = false;
                } else {
                    ++added;
                }
            }
            const auto& all = f.generics[i].interfaces;
            added = std::min(all.size(), added);
            covered = covered &&
                      std::all_of(all.end() - static_cast<std::ptrdiff_t>(added), all.end(),
                                  [&](const auto& b) {
                                      return std::ranges::any_of(condition, [&](const auto& c) {
                                          return c.second == b.second;
                                      });
                                  });
            if (covered) {
                continue;
            }
            const auto dot = f.name.rfind('.');
            std::string message = "a bounded member cannot implement ";
            message += path;
            message += '.';
            message += f.name.substr(dot + 1);
            message += " for every instance; make the conformance conditional: `";
            message += f.name.substr(0, dot);
            message += '<';
            for (size_t k = 0; k < f.owner_bounds.size(); ++k) {
                message += k ? ", " : "";
                message += f.owner_bounds[k].name;
                for (size_t b = 0; b < f.owner_bounds[k].bounds.size(); ++b) {
                    message += b ? " + " : ": ";
                    message += f.owner_bounds[k].bounds[b];
                }
            }
            message += "> impl ";
            message += path;
            message += ";`";
            source.fail("E0419", std::move(message), f.span);
        }
    }
    // c7 slice 5 (spec 11 Operators, D737): an operator method cannot declare `fails` (it may
    // trap like built-in arithmetic); E0413 with that reason instead of the bare signature
    // mismatch. `async` fns are not parsed yet (E0901 at the declaration).
    static void operator_method_fails(Source& source, const Interface& interface,
                                      const Function& f) {
        if (interface.module_name == "std.ops" && f.result.form == Type::Result) {
            source.fail("E0413",
                        "operator method '" + f.name.substr(f.name.rfind('.') + 1) +
                            "' cannot declare `fails` (spec 11 Operators: operator methods "
                            "may trap like built-in arithmetic, not fail)",
                        f.span);
        }
    }
    // IS1 A2 (spec 11): list conformances `struct T impl I, J` / `enum E impl I` (T's module by
    // construction, so coherence holds) and module-scope `type T.Name = X;`. Requirement `m`
    // of (I, T) is the inherent `fn T.m`; one method may meet several interfaces. Runs after
    // the unit's signature pass, before instance bounds are checked (D478).
    // NOLINTNEXTLINE(bugprone-exception-escape): std::map move allocates on MSVC (Conformance)
    struct ListConformance {
        ConformanceDecl* decl;
        ResolvedInterface interface;
        Conformance c;
        std::string key, arguments;
    };
    void check_conformances(Unit& unit) {
        auto& module = unit.module;
        auto& source = *unit.source;
        // Owner -> its module-scope methods, built once (no impls x fns scan).
        std::map<std::string, std::map<std::string, Function*>> methods;
        for (auto& f : module.functions) {
            const auto dot = f.name.find('.');
            if (!f.conformance_statement && !f.receiver_path && dot != std::string::npos) {
                methods[f.name.substr(0, dot)].emplace(f.name.substr(dot + 1), &f);
            }
        }
        // IS1 A6: (owner, interface, resolved args, method) -> the qualified member.
        std::map<std::tuple<std::string, const Interface*, std::string, std::string>, Function*>
            qualified;
        std::set<const Function*> qualified_used;
        for (auto& f : module.functions) {
            if (!f.conformance_qualifier || f.poisoned || f.conformance_statement ||
                f.receiver_path->name.str().find('.') != std::string::npos) {
                continue;
            }
            enter(source, f, [&] {
                auto resolved = resolve_interface(unit, *f.conformance_qualifier, f.span, [&] {
                    return conformance_target(unit, *f.receiver_path, f.span);
                });
                std::string arguments;
                for (const auto& a : resolved.instance_arguments) {
                    arguments += display_type(a) + ',';
                }
                const auto dot = f.name.rfind('.');
                qualified[{f.name.substr(0, dot), resolved.interface, arguments,
                           f.name.substr(dot + 1)}] = &f;
            });
        }
        std::vector<ListConformance> list;
        list.reserve(module.conformances.size());
        // Targets with a conformance whose interface failed to resolve: their `type T.Name`
        // cannot be matched, so it stays silent (one diagnostic per mistake).
        std::set<std::string> failed_targets;
        for (auto& decl : module.conformances) {
            if (decl.statement) {
                continue; // IS1 A3
            }
            bool resolving = false;
            const auto note_failure = [&] {
                if (decl.poisoned && resolving) {
                    failed_targets.insert(decl.target.name.str());
                }
            };
            each(source, decl, [&] {
                const std::string path = decl.interface_type.name;
                if (marker_override(unit, decl)) {
                    return; // H4.1: a marker override (register_marker_overrides)
                }
                resolving = true;
                // is1-c3b: `struct Wrap<T> impl Tag<T>` / `enum E<T> impl I<T>` -> the
                // declaration's own generic parameters are in scope in the item's arguments.
                // The decl names its declaration (no name scan); the opaque parameter types
                // are keyed by the declaration's own GenericParam addresses.
                const std::vector<GenericParam>* generics = nullptr;
                if (decl.owner) {
                    assert(decl.owner_enumeration
                               ? module.enumerations[*decl.owner].name == decl.target.name
                               : module.structures[*decl.owner].name == decl.target.name);
                    generics = decl.owner_enumeration ? &module.enumerations[*decl.owner].generics
                                                      : &module.structures[*decl.owner].generics;
                }
                auto resolved = [&] {
                    std::optional<TypeParameters> scope;
                    if (generics && !generics->empty()) {
                        scope.emplace(program, *generics);
                    }
                    return resolve_interface(unit, decl.interface_type, decl.interface_span, [&] {
                        return conformance_target(unit, decl.target, decl.target_span);
                    });
                }();
                resolving = false;
                check_conformance_safety(source, decl.unsafe_marker, *resolved.interface,
                                         decl.span);
                decl.resolved_target = conformance_target(unit, decl.target, decl.target_span);
                const auto& target = *decl.resolved_target;
                auto& lists = declared[{resolved.instance, target.name.str()}];
                if (std::ranges::find(lists, resolved.instance_arguments) != lists.end()) {
                    source.fail("E0418",
                                "interface " + path + " is already declared for " +
                                    display_type(target),
                                decl.span);
                }
                const auto key = conformance_key(program, target); // D479: template's name
                claim_conformance(source, resolved.interface, key, resolved.instance_arguments,
                                  module, decl.span, path, target);
                lists.push_back(resolved.instance_arguments);
                if (program.conformances.emplace(resolved.interface, key).second &&
                    &unit == program.units[0].get()) {
                    program.root_conformances.emplace(resolved.interface, key);
                }
                register_conditions(unit, decl, resolved.interface, key);
                std::string arguments;
                for (const auto& a : resolved.instance_arguments) {
                    arguments += display_type(a) + ',';
                }
                Conformance c{resolved.owner, &target, {}, resolved.interface, resolved.arguments};
                list.push_back({&decl, std::move(resolved), std::move(c), key, arguments});
            });
            note_failure();
        }
        // `type T.Name = X;` / `type T.I<A>.Name = X;`: the short form belongs to the one
        // conformance of T whose interface declares Name (E0416 when several do).
        // One diagnostic per mistake: an unresolved interface silences T's unmatched
        // `type T.Name`, a failed `type T.Name` the missing-type report (is1-a2 review).
        std::set<std::pair<std::string, std::string>> failed_definitions;
        for (auto& d : module.associated_definitions) {
            if (d.statement) {
                continue; // a statement's (check_statements)
            }
            each(source, d, [&] {
                std::optional<ResolvedInterface> qualifier;
                if (d.interface) {
                    qualifier = resolve_interface(unit, *d.interface, d.span, [&] {
                        return conformance_target(unit, d.owner, d.span);
                    });
                }
                std::vector<ListConformance*> found;
                for (auto& entry : list) {
                    if (entry.decl->poisoned || entry.decl->target.name != d.owner.name) {
                        continue;
                    }
                    if (qualifier ? entry.interface.interface == qualifier->interface &&
                                        entry.interface.instance_arguments ==
                                            qualifier->instance_arguments
                                  : std::ranges::any_of(
                                        entry.interface.interface->types,
                                        [&](const auto& a) { return a.name == d.name; })) {
                        found.push_back(&entry);
                    }
                }
                if (found.empty() && failed_targets.contains(d.owner.name.str())) {
                    throw Poisoned{};
                }
                if (found.empty()) {
                    source.fail("E0413",
                                "'" + d.name + "' is not an associated type of " +
                                    (qualifier
                                         ? "interface " + d.interface->name.str() +
                                               " as declared for " + d.owner.name.str()
                                         : "any interface " + d.owner.name.str() + " declares"),
                                d.span);
                }
                // c7 slice 4 (D736): `std::ops` Index + IndexMut with the same `Idx` share one
                // `type T.Output = X;` (IndexMut's place is the Index one, so the two agree).
                const auto index_pair = [&] {
                    if (qualifier || found.size() != 2) {
                        return false;
                    }
                    const Interface* a = found[0]->interface.interface;
                    const Interface* b = found[1]->interface.interface;
                    if (a->module_name != "std.ops" || b->module_name != "std.ops" ||
                        found[0]->interface.instance_arguments !=
                            found[1]->interface.instance_arguments) {
                        return false;
                    }
                    return (a->name == "Index" && b->name == "IndexMut") ||
                           (a->name == "IndexMut" && b->name == "Index");
                };
                ListConformance* partner = index_pair() ? found[1] : nullptr;
                if (partner) {
                    found.resize(1); // the partner gets the same type below
                }
                if (found.size() > 1) {
                    source.fail("E0416",
                                "associated type '" + d.name +
                                    "' is declared by several "
                                    "conformances of " +
                                    d.owner.name.str() + "; qualify: type " + d.owner.name.str() +
                                    ".I<A>." + d.name,
                                d.span);
                }
                auto& entry = *found.front();
                if (!entry.interface.interface->types.empty() &&
                    !std::ranges::any_of(entry.interface.interface->types,
                                         [&](const auto& a) { return a.name == d.name; })) {
                    source.fail("E0413",
                                "'" + d.name + "' is not an associated type of " +
                                    entry.decl->interface_type.name.str(),
                                d.span);
                }
                Module* home = nullptr;
                auto [structure, enumeration] =
                    find_template(program, unit, d.owner.name.str(), &home);
                const std::vector<GenericParam> none;
                const auto& scope_generics =
                    structure ? structure->generics : (enumeration ? enumeration->generics : none);
                const TypeParameters scope(program, scope_generics);
                d.resolved = resolve_type(program, unit, d.type, d.span);
                // A bound's `T.Name` maps the template's parameters (bare `T` or compound
                // `Pair<T>`) to the instance's arguments (project_associated, is1-a7).
                if (!entry.c.types.emplace(d.name, *d.resolved).second ||
                    (partner && !partner->c.types.emplace(d.name, *d.resolved).second)) {
                    source.fail("E0101", "duplicate associated type '" + d.name + "'", d.span);
                }
                // After the emplace: a refused type still answers `Self.Name` (no cascade).
                associated_capability_fails(source, *entry.interface.interface, d.name, *d.resolved,
                                            d.span);
            });
            if (d.poisoned) {
                failed_definitions.emplace(d.owner.name.str(), d.name);
            }
        }
        for (auto& entry : list) {
            auto& decl = *entry.decl;
            if (decl.poisoned) {
                continue;
            }
            each(source, decl, [&] {
                const Interface& interface = *entry.interface.interface;
                const auto& target = *decl.resolved_target;
                const std::string path = decl.interface_type.name;
                auto requirement_site = [&](Diagnostic d, Span span, const char* what) {
                    if (entry.interface.owner) {
                        d.related.push_back({entry.interface.owner->source->locate(span), what});
                    }
                    source.fail(std::move(d));
                };
                // This conformance owns its qualified members even when a check below fails
                // first: no follow-on "not a requirement" E0413 for them (cascade).
                for (const auto& r : interface.requirements) {
                    if (auto q = qualified.find(
                            {decl.target.name.str(), &interface, entry.arguments, r.name});
                        q != qualified.end()) {
                        qualified_used.insert(q->second);
                    }
                }
                for (const auto& r : interface.types) {
                    if (!entry.c.types.contains(r.name) &&
                        !failed_definitions.contains({decl.target.name.str(), r.name})) {
                        requirement_site({"E0412",
                                          display_type(target) + " impl " + path +
                                              " is missing associated type '" + r.name +
                                              "'; add `type " + decl.target.name.str() + '.' +
                                              r.name + " = ..;`",
                                          decl.span, source.locate(decl.span)},
                                         r.span, "associated type declared here");
                    }
                }
                // Keyed by the template for a generic target (project_associated maps it).
                if (&unit == program.units[0].get() &&
                    !program.associated_types.contains({&interface, entry.key})) {
                    program.root_associated_types.emplace(&interface, entry.key);
                }
                program.associated_types[{&interface, entry.key}] = entry.c.types;
                // c7 slice 5 (D737): also keyed with the args, so a bound with args
                // (`T: ops::Mul<f32>`) projects its own conformance's `T.Output`.
                if (!interface.generics.empty()) {
                    const std::string with_args = entry.key + '|' + entry.arguments;
                    if (&unit == program.units[0].get() &&
                        !program.associated_types.contains({&interface, with_args})) {
                        program.root_associated_types.emplace(&interface, with_args);
                    }
                    program.associated_types[{&interface, with_args}] = entry.c.types;
                }
                bool type_public = true;
                if (auto s = program.structures->find(target.name);
                    s != program.structures->end()) {
                    type_public = s->second->public_symbol;
                } else if (auto e = program.enumerations->find(target.name);
                           e != program.enumerations->end()) {
                    type_public = e->second->public_symbol;
                }
                const bool exposed = interface.public_symbol && type_public;
                const auto owned = methods.find(decl.target.name.str());
                for (const auto& r : interface.requirements) {
                    Function* f = nullptr;
                    // IS1 A6 (D701): the qualified `fn T.I<A>.m` first, then `fn T.m`.
                    if (auto q = qualified.find(
                            {decl.target.name.str(), &interface, entry.arguments, r.name});
                        q != qualified.end()) {
                        f = q->second;
                        qualified_used.insert(f);
                    } else if (owned != methods.end()) {
                        if (auto m = owned->second.find(r.name); m != owned->second.end()) {
                            f = m->second;
                        }
                    }
                    if (!f) {
                        requirement_site({"E0412",
                                          display_type(target) + " impl " + path +
                                              " is missing method '" + r.name + "'; define `fn " +
                                              decl.target.name.str() + '.' + r.name + "`",
                                          decl.span, source.locate(decl.span)},
                                         r.span, "requirement declared here");
                    }
                    if (f->poisoned) {
                        throw Poisoned{}; // its own error is reported
                    }
                    operator_method_fails(source, interface, *f);
                    bounded_requirement_fails(source, path, *f, decl);
                    lending_fails(source, r, *f, entry.c);
                    if (!signature_matches(r, *f, entry.c)) {
                        // Another conformance of T requiring the same name: one method can
                        // not meet both (spec 11, E0416).
                        for (const auto& other : list) {
                            // A qualified member answers only its own conformance (E0413).
                            if (f->conformance_qualifier) {
                                break;
                            }
                            if (&other == &entry || other.decl->target.name != decl.target.name ||
                                !other.interface.interface) {
                                continue;
                            }
                            for (const auto& o : other.interface.interface->requirements) {
                                if (o.name == r.name) {
                                    source.fail(
                                        "E0416",
                                        "'" + r.name + "' is required by " + path + " and " +
                                            other.decl->interface_type.name.str() +
                                            " with incompatible signatures for " +
                                            display_type(target) + "; one method cannot meet both",
                                        f->span);
                                }
                            }
                        }
                        requirement_site({"E0413",
                                          "'" + r.name + "' does not match the signature " + path +
                                              " requires (after Self = " + display_type(target) +
                                              ')',
                                          f->span, source.locate(f->span)},
                                         r.span, "requirement declared here");
                    }
                    if (exposed && !f->public_symbol) {
                        source.fail("E0417",
                                    "'" + r.name + "' implements public interface " + path +
                                        " for a public type, so it must be 'pub'",
                                    f->span);
                    }
                    program.conformance_methods[{&interface, entry.key, entry.arguments, r.name}] =
                        {f, &module};
                }
            });
        }
        for (const auto& [key, f] : qualified) {
            if (!qualified_used.contains(f) && !failed_targets.contains(std::get<0>(key))) {
                enter(source, *f, [&] {
                    source.fail("E0413",
                                "'" + qualified_member_name(*f) +
                                    "' is not a requirement of a conformance of " +
                                    std::get<0>(key) + " (qualifier names no listed conformance)",
                                f->span);
                });
            }
        }
    }
    // Every nominal still being measured holds the failed one by value, so the whole chain
    // fails with it: a later declaration on the chain stays silent instead of reporting the
    // same cycle again (D224).
    void poison_active() {
        for (const auto& name : active) {
            bool* poisoned = nullptr;
            if (auto found = program.enumerations->find(name);
                found != program.enumerations->end()) {
                poisoned = &found->second->poisoned;
            } else if (auto record = program.structures->find(name);
                       record != program.structures->end()) {
                poisoned = &record->second->poisoned;
            }
            if (poisoned && !*poisoned) {
                *poisoned = true;
                ++poisonings;
            }
        }
    }
    void layouts() {
        program.checking_phase = Program::phase_other;
        if (!root_only || !program.nominal_layouts || !program.nominal_depths) {
            program.nominal_layouts = std::make_unique<std::map<std::string, StorageLayout>>();
            program.nominal_depths = std::make_unique<std::map<std::string, size_t>>();
        }
        const auto measure = [&](Source& source, auto& declaration) {
            if (!declaration.generics.empty()) {
                return; // a template has no layout; its instances do (measure_instances)
            }
            each(source, declaration, [&] {
                active.clear();
                try {
                    layout(declaration.type, source, declaration.span);
                } catch (...) {
                    poison_active();
                    throw;
                }
            });
        };
        for (size_t index : units_in_order()) {
            const Visiting visiting(program, program.units[index].get());
            auto& unit = *program.units[index];
            for (auto& structure : unit.module.structures) {
                measure(*unit.source, structure);
            }
            for (auto& enumeration : unit.module.enumerations) {
                measure(*unit.source, enumeration);
            }
        }
        // H3.4a: `@layout::gpu` checks the measured layout (E0841, src/layout.cpp gpu_check).
        for (size_t index : units_in_order()) {
            const Visiting visiting(program, program.units[index].get());
            auto& unit = *program.units[index];
            for (auto& structure : unit.module.structures) {
                if (structure.c_layout && !structure.poisoned) {
                    each(*unit.source, structure,
                         [&] { layout::gpu_check(program, *unit.source, structure); });
                }
            }
        }
        // R4c c5: instances the signatures made (fields resolved, traits settle next).
        const auto instance = [&](const auto& made) {
            auto& source = *made->instance_of->generic_unit->source;
            recover(source, [&] {
                active.clear();
                layout(made->type, source, made->span);
            });
        };
        for (const auto& made : program.structure_instances) {
            instance(made);
        }
        for (const auto& made : program.enumeration_instances) {
            instance(made);
        }
    }
    // Nominal traits are shared by every resolved use, including forward signatures.
    void traits() {
        bool changed;
        do {
            changed = false;
            for (size_t index : units_in_index_order()) {
                const Visiting visiting(program, program.units[index].get());
                auto& unit = program.units[index];
                for (auto& structure : unit->module.structures) {
                    if (structure.poisoned) {
                        continue;
                    }
                    // DF.4a: a `linear struct` is never copyable.
                    bool copyable = !structure.type.traits->destructor && !structure.linear;
                    bool cleanup = structure.type.traits->destructor;
                    bool results = false;
                    bool linear = structure.linear;
                    bool interior =
                        is_memory_module(structure.module_name) && structure.name == "InteriorMut";
                    bool mutable_borrows = false, loan_drop = false;
                    for (const auto& field : structure.fields) {
                        copyable = copyable && field.type.copyable();
                        cleanup = cleanup || field.type.needs_cleanup();
                        results = results || field.type.contains_result();
                        linear = linear || field.type.contains_linear();
                        interior = interior || field.type.contains_interior_mut();
                        mutable_borrows = mutable_borrows || field.type.contains_mutable_borrow();
                        loan_drop = loan_drop || field.type.drop_reads_loans();
                    }
                    auto& traits = *structure.type.traits;
                    changed = changed || traits.copyable != copyable || traits.cleanup != cleanup ||
                              traits.results != results || traits.interior != interior ||
                              traits.mutable_borrows != mutable_borrows ||
                              traits.loan_drop != loan_drop || traits.linear != linear;
                    traits.mutable_borrows = mutable_borrows;
                    traits.loan_drop = loan_drop;
                    traits.copyable = copyable;
                    traits.cleanup = cleanup;
                    traits.results = results;
                    traits.linear_root = structure.linear;
                    traits.linear = linear;
                    traits.interior = interior;
                }
                for (auto& enumeration : unit->module.enumerations) {
                    if (enumeration.poisoned) {
                        continue;
                    }
                    bool copyable = !enumeration.type.traits->destructor && !enumeration.linear;
                    bool cleanup = enumeration.type.traits->destructor, results = false;
                    bool interior = false, loan_drop = false, linear = enumeration.linear;
                    bool mutable_borrows = false;
                    for (const auto& variant : enumeration.variants) {
                        for (const auto& field : variant.fields) {
                            mutable_borrows =
                                mutable_borrows || field.type.contains_mutable_borrow();
                            copyable = copyable && field.type.copyable();
                            cleanup = cleanup || field.type.needs_cleanup();
                            results = results || field.type.contains_result();
                            linear = linear || field.type.contains_linear();
                            interior = interior || field.type.contains_interior_mut();
                            loan_drop = loan_drop || field.type.drop_reads_loans();
                        }
                    }
                    auto& traits = *enumeration.type.traits;
                    changed = changed || traits.copyable != copyable || traits.cleanup != cleanup ||
                              traits.results != results || traits.interior != interior ||
                              traits.loan_drop != loan_drop || traits.linear != linear ||
                              traits.mutable_borrows != mutable_borrows;
                    traits.mutable_borrows = mutable_borrows;
                    traits.loan_drop = loan_drop;
                    traits.copyable = copyable;
                    traits.cleanup = cleanup;
                    traits.results = results;
                    traits.linear_root = enumeration.linear;
                    traits.linear = linear;
                    traits.interior = interior;
                }
            }
            // R4c c5: instances made while signatures resolved (fields concrete).
            for (auto& instance : program.structure_instances) {
                const auto before = *instance->type.traits;
                // Instances made before the template's destructor was declared.
                instance->type.traits->destructor = instance->instance_of->destructor != nullptr;
                instance->type.traits->linear_root =
                    instance_linear_root(*instance, instance->instance_of->linear);
                settle_traits(*instance->type.traits, [&](const auto& visit) {
                    for (const auto& f : instance->fields) {
                        visit(f.type);
                    }
                });
                const auto& after = *instance->type.traits;
                // linear_root follows the `<linear T>` arguments, which settle in this loop too.
                changed = changed || before.copyable != after.copyable ||
                          before.cleanup != after.cleanup || before.results != after.results ||
                          before.interior != after.interior ||
                          before.loan_drop != after.loan_drop || before.linear != after.linear ||
                          before.linear_root != after.linear_root;
            }
            for (auto& instance : program.enumeration_instances) {
                const auto before = *instance->type.traits;
                instance->type.traits->destructor = instance->instance_of->destructor != nullptr;
                instance->type.traits->linear_root =
                    instance_linear_root(*instance, instance->instance_of->linear);
                settle_traits(*instance->type.traits, [&](const auto& visit) {
                    for (const auto& variant : instance->variants) {
                        for (const auto& f : variant.fields) {
                            visit(f.type);
                        }
                    }
                });
                instance->type.traits->enumeration = true;
                const auto& after = *instance->type.traits;
                // linear_root follows the `<linear T>` arguments, which settle in this loop too.
                changed = changed || before.copyable != after.copyable ||
                          before.cleanup != after.cleanup || before.results != after.results ||
                          before.interior != after.interior ||
                          before.loan_drop != after.loan_drop || before.linear != after.linear ||
                          before.linear_root != after.linear_root;
            }
        } while (changed);
        program.traits_final = true;
        // H3.2a (spec section 15 rule 2): packed fields are cleanup-free (dropping one would
        // need a reference to an under-aligned place).
        for (size_t index : units_in_index_order()) {
            auto& unit = program.units[index];
            for (auto& structure : unit->module.structures) {
                if (structure.c_union || layout::packed_cap(structure.annotations) == 0) {
                    continue;
                }
                each(*unit->source, structure, [&] {
                    if (structure.destructor) {
                        unit->source->fail("E0833",
                                           "packed struct '" + structure.name +
                                               "' cannot have a destructor (packed fields are "
                                               "cleanup-free)",
                                           structure.span);
                    }
                    for (const auto& field : structure.fields) {
                        if (field.type.needs_cleanup()) {
                            unit->source->fail(
                                "E0833",
                                "packed field '" + field.name + "' has type " +
                                    display_type(field.type) +
                                    ", which needs cleanup (packed fields are cleanup-free); "
                                    "keep owning values outside the packed record",
                                field.span);
                        }
                    }
                });
            }
        }
        // H3.1c slice 1: a distinct carries a Copy representation (handles, ids, scalars);
        // moves / drops through `from_repr` / `repr` land later (hardening-debt.md H3.1c).
        for (size_t index : units_in_index_order()) {
            auto& unit = program.units[index];
            for (auto& structure : unit->module.structures) {
                if (!structure.distinct) {
                    continue;
                }
                each(*unit->source, structure, [&] {
                    if (structure.c_enum) {
                        // R6a.7 slice 3 (spec 14): an integer representation, each constant
                        // in its range (E0501 from the literal check).
                        const auto& repr = structure.fields[0].type;
                        if (repr.form != Type::Named || !repr.integer() || repr.bits() > 64) {
                            unit->source->fail("E0609",
                                               "c enum '" + structure.name +
                                                   "' needs an integer representation of at "
                                                   "most 64 bits, not " +
                                                   display_type(repr),
                                               structure.fields[0].span);
                        }
                        std::set<std::string> names;
                        for (const auto& member : structure.c_enum_members) {
                            if (!names.insert(member.name).second) {
                                unit->source->fail(
                                    "E0101", "duplicate c enum constant '" + member.name + "'",
                                    member.span);
                            }
                        }
                    }
                    if (structure.destructor) {
                        unit->source->fail("E0901",
                                           "a destructor on distinct type '" + structure.name +
                                               "' is not implemented",
                                           structure.span);
                    }
                    if (!structure.type.traits->copyable) {
                        unit->source->fail("E0901",
                                           "distinct type '" + structure.name + "' over " +
                                               display_type(structure.fields[0].type) +
                                               ": a non-Copy representation is not implemented",
                                           structure.fields[0].span);
                    }
                });
            }
        }
    }
    void bodies() {
        program.checking_phase = Program::phase_bodies;
        program.nominal_contains_array = std::make_unique<std::map<std::string, bool>>();
        for (size_t index : units_in_order()) {
            const Visiting visiting(program, program.units[index].get());
            auto& unit = *program.units[index];
            for (auto& structure : unit.module.structures) {
                if (!structure.generics.empty()) {
                    // R4c c5: templates have no storage; instances are checked by use. A
                    // `<linear T>` held in an array field is rejected here (D-DF8).
                    each(*unit.source, structure, [&] {
                        const auto* outer = program.type_parameters;
                        program.type_parameters = &structure.generics;
                        try {
                            for (const auto& field : structure.fields) {
                                reject_linear_arrays(program, *unit.source, field.type, field.span);
                            }
                        } catch (...) {
                            program.type_parameters = outer;
                            throw;
                        }
                        program.type_parameters = outer;
                    });
                    continue;
                }
                each(*unit.source, structure, [&] {
                    for (const auto& field : structure.fields) {
                        validate_array_storage(program, *unit.source, field.type, field.span);
                    }
                    validate_array_storage(program, *unit.source, structure.type, structure.span);
                });
            }
            for (auto& enumeration : unit.module.enumerations) {
                if (!enumeration.generics.empty()) {
                    each(*unit.source, enumeration, [&] {
                        const auto* outer = program.type_parameters;
                        program.type_parameters = &enumeration.generics;
                        try {
                            for (const auto& variant : enumeration.variants) {
                                for (const auto& field : variant.fields) {
                                    reject_linear_arrays(program, *unit.source, field.type,
                                                         field.span);
                                }
                            }
                        } catch (...) {
                            program.type_parameters = outer;
                            throw;
                        }
                        program.type_parameters = outer;
                    });
                    continue;
                }
                each(*unit.source, enumeration, [&] {
                    for (const auto& variant : enumeration.variants) {
                        for (const auto& field : variant.fields) {
                            validate_array_storage(program, *unit.source, field.type, field.span);
                        }
                    }
                    validate_array_storage(program, *unit.source, enumeration.type,
                                           enumeration.span);
                });
            }
            for (auto& function : unit.module.functions) {
                each(*unit.source, function, [&] {
                    // DF.1b: the fn's own `<linear T>` names a linear element in a view.
                    const TypeParameters scope(program, function);
                    validate_array_storage(program, *unit.source, function.result, function.span);
                    for (const auto& parameter : function.parameters) {
                        validate_array_storage(program, *unit.source, parameter.type,
                                               parameter.span);
                    }
                });
            }
            // Signatures resolved before traits were final; charge their nominal result
            // positions now (later uses are charged by resolve_type).
            for (auto& function : unit.module.functions) {
                each(*unit.source, function, [&] {
                    charge_nominal_results(program, *unit.source, function.result, function.span);
                    for (const auto& parameter : function.parameters) {
                        charge_nominal_results(program, *unit.source, parameter.type,
                                               parameter.span);
                    }
                });
            }
            propagate();
            checkers[index]->run(executable && index == 0);
            for (const auto& shape : program.result_shapes) {
                recover(*unit.source, [&] {
                    active.clear();
                    if (shape->module_name == unit.module.name) {
                        layout(shape->type, *unit.source, shape->span);
                    }
                });
            }
        }
    }
};
} // namespace
namespace {
bool path_char(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}
struct ItemPaths {
    std::unordered_set<std::string> items, modules, aliases;
    explicit ItemPaths(const Program& program) {
        if (program.structures) {
            for (const auto& [name, _] : *program.structures) {
                items.insert(name);
            }
        }
        if (program.enumerations) {
            for (const auto& [name, _] : *program.enumerations) {
                items.insert(name);
            }
        }
        for (const auto& unit : program.units) {
            const auto& module = unit->module;
            modules.insert(module.name);
            auto add = [&](const std::string& name) { items.insert(module.name + '.' + name); };
            for (const auto& function : module.functions) {
                add(function.name);
            }
            for (const auto& constant : module.constants) {
                add(constant.name);
            }
            for (const auto& alias : module.aliases) {
                add(alias.name);
            }
            for (const auto& import : module.imports) {
                if (!import.alias.empty()) {
                    aliases.insert(import.alias);
                }
            }
        }
    }
    // `run` = `seg(.seg)+`: how many leading dots become `::` (0 = leave it).
    size_t qualifier_dots(std::string_view run) const {
        std::vector<size_t> dots;
        for (size_t i = 0; i < run.size(); ++i) {
            if (run[i] == '.') {
                dots.push_back(i);
            }
        }
        for (size_t k = 0; k < dots.size(); ++k) { // shortest item prefix: `main.Point`.create
            const auto prefix =
                std::string(run.substr(0, k + 1 < dots.size() ? dots[k + 1] : run.size()));
            if (items.contains(prefix)) {
                return k + 1;
            }
        }
        if (modules.contains(std::string(run))) {
            return dots.size();
        }
        if (aliases.contains(std::string(run.substr(0, dots[0])))) {
            return 1;
        }
        return 0;
    }
    std::string respell(const std::string& text) const {
        std::string out;
        size_t copied = 0;
        for (size_t at = 0; at < text.size();) {
            if (!path_char(text[at]) ||
                (at > 0 && (path_char(text[at - 1]) || text[at - 1] == '.' || text[at - 1] == '/' ||
                            text[at - 1] == '\\'))) {
                ++at;
                continue;
            }
            auto end = at;
            bool dotted = false;
            while (end < text.size()) {
                while (end < text.size() && path_char(text[end])) {
                    ++end;
                }
                if (end + 1 < text.size() && text[end] == '.' && path_char(text[end + 1])) {
                    dotted = true;
                    ++end;
                    continue;
                }
                break;
            }
            if (dotted) {
                if (auto dots = qualifier_dots(std::string_view(text).substr(at, end - at))) {
                    out.append(text, copied, at - copied);
                    for (auto i = at; i < end; ++i) {
                        if (text[i] == '.' && dots > 0) {
                            out += "::";
                            --dots;
                        } else {
                            out += text[i];
                        }
                    }
                    copied = end;
                }
            }
            at = end;
        }
        if (copied == 0) {
            return text;
        }
        out.append(text, copied);
        return out;
    }
};
} // namespace
namespace {
// A dotted run (`seg.seg`) is the only text respell can change; most diagnostics have none.
bool has_dotted_run(const std::string& text) {
    for (size_t i = 1; i + 1 < text.size(); ++i) {
        if (text[i] == '.' && path_char(text[i - 1]) && path_char(text[i + 1])) {
            return true;
        }
    }
    return false;
}
} // namespace
void spell_item_paths(const Program& program, Source& root, size_t start) {
    if (start >= root.diagnostics.size()) {
        return;
    }
    // The name sets copy every item of the program: built once, on the first dotted text only.
    std::optional<ItemPaths> paths;
    const auto respell = [&](const std::string& text) {
        if (!has_dotted_run(text)) {
            return text;
        }
        if (!paths) {
            paths.emplace(program);
        }
        return paths->respell(text);
    };
    for (auto i = start; i < root.diagnostics.size(); ++i) {
        auto& diagnostic = root.diagnostics[i];
        diagnostic.message = respell(diagnostic.message);
        for (auto& [where, note] : diagnostic.related) {
            note = respell(note);
        }
    }
}
namespace {
void run_phases(Program& program, bool executable, bool root_only) {
    // Every unit keeps checking after an error (D201); its diagnostics reach the entry source
    // once, in report order, so the first is the one a stop-at-first checker would report (D202).
    auto& root = *program.units[0]->source;
    const size_t root_start = root.diagnostics.size();
    std::vector<std::pair<const Source*, size_t>> starts;
    starts.reserve(program.units.size());
    for (const auto& unit : program.units) {
        starts.emplace_back(unit->source, unit->source->diagnostics.size());
    }
    program.phases_complete = false;
    Phases phases(program, executable, root_only);
    // Whatever stops the check, the type names it spelled count (a full check's for every
    // recheck after it, D243),
    // and later resolutions (navigation, borrows) belong to no phase (D242).
    struct Spent {
        Program& program;
        bool counting = false;
        bool root_only = false;
        ~Spent() {
            if (counting) {
                program.type_name_bytes_spent = type_names_spent(program);
                if (!root_only) {
                    program.type_name_bytes_full = program.type_name_bytes_spent;
                }
            }
            program.checking_phase = Program::phase_other;
            program.root_rechecking = false;
        }
    } spent{program, false, root_only};
    try {
        phases.prepare();
        spent.counting = true;
        phases.declare();
        phases.constants();
        phases.signatures();
        phases.layout_constants();
        phases.layouts();
        phases.propagate();
        phases.traits();
        phases.bodies();
        program.phases_complete = true;
    } catch (const Stop&) {
        merge_diagnostics(root, root_start, starts);
        spell_item_paths(program, root, root_start);
        throw;
    }
    merge_diagnostics(root, root_start, starts);
    spell_item_paths(program, root, root_start);
    if (root.diagnostics.size() > root_start) {
        throw Stop{};
    }
}
} // namespace
void check(Program& program, bool executable) {
    program.borrows_checked = false;
    run_phases(program, executable, false);
}
void forget_root_checking(Program& program) {
    if (program.units.empty() || !program.structures || !program.enumerations) {
        return;
    }
    const auto& name = program.units[0]->module.name;
    std::vector<std::string> dropped;
    std::set<const Enumeration*> kept;
    // R4c c5: an instance the root made may name root templates or root argument types. When
    // any instance is the root's (or names the root module), drop them all and let the recheck
    // fall back to a full check. Otherwise every instance is one the other units made (their
    // templates and arguments; a full check makes them alike): they stay, so a root importing
    // a module with generic code (std::memory's Uninit<T>) keeps its rechecks. A root lookup
    // of a kept parametric one forces the full check (make_instance: its parameter leaves are
    // another unit's).
    const auto names_root = [&](std::string_view text) {
        const std::string prefix = name + ".";
        for (size_t at = text.find(prefix); at != std::string_view::npos;
             at = text.find(prefix, at + 1)) {
            const char before = at ? text[at - 1] : ' ';
            if (!(std::isalnum(static_cast<unsigned char>(before)) || before == '_' ||
                  before == '.')) {
                return true;
            }
        }
        return false;
    };
    // R4d d3: the root's closure environments are remade when their literal checks again; the
    // other units keep theirs (their checked ASTs still name them).
    std::erase_if(program.closure_environments, [&](const auto& env) {
        if (env->module_name != name) {
            return false;
        }
        program.structures->erase(env->type.name.str());
        return true;
    });
    const auto rooted = [&](const auto& instance) {
        return instance->root_made || names_root(instance->type.name.str());
    };
    if (std::any_of(program.structure_instances.begin(), program.structure_instances.end(),
                    rooted) ||
        std::any_of(program.enumeration_instances.begin(), program.enumeration_instances.end(),
                    rooted)) {
        program.instances_forgotten = true;
        for (const auto& instance : program.structure_instances) {
            dropped.push_back(instance->type.name.str());
            program.structures->erase(instance->type.name.str());
        }
        for (const auto& instance : program.enumeration_instances) {
            dropped.push_back(instance->type.name.str());
            program.enumerations->erase(instance->type.name.str());
        }
        program.structure_instances.clear();
        program.enumeration_instances.clear();
    }
    // The kept instances' names stay spent; the recheck's new ones add to them.
    program.instance_name_bytes = 0;
    for (const auto& instance : program.structure_instances) {
        program.instance_name_bytes += instance->type.name.str().size();
    }
    for (const auto& instance : program.enumeration_instances) {
        program.instance_name_bytes += instance->type.name.str().size();
    }
    program.checking_unit = nullptr;
    // The root's impls registered methods on other units' structs and conformances naming
    // them (or its own interfaces): the new root registers its impls again.
    const Module* root_module = &program.units[0]->module;
    for (const auto& [_, structure] : *program.structures) {
        if (structure->interface_methods) {
            std::erase_if(*structure->interface_methods,
                          [&](const auto& entry) { return entry.second.second == root_module; });
        }
    }
    for (const auto& key : program.root_conformances) {
        program.conformances.erase(key);
        program.conformance_conditions.erase(key);
    }
    program.root_conformances.clear();
    for (const auto& key : program.root_associated_types) {
        program.associated_types.erase(key);
    }
    program.root_associated_types.clear();
    // IS1 A2 (debt :555): entries naming a root interface (its address dies with the old
    // root), a root target, or made by the root's conformances go too, whoever added them.
    std::set<const Interface*> root_interfaces;
    for (const auto& interface : root_module->interfaces) {
        root_interfaces.insert(&interface);
    }
    const auto root_key = [&](const Interface* interface, std::string_view target) {
        const auto dot = target.rfind('.');
        return root_interfaces.contains(interface) ||
               (dot != std::string_view::npos && target.substr(0, dot) == name);
    };
    std::erase_if(program.conformances,
                  [&](const auto& key) { return root_key(key.first, key.second); });
    std::erase_if(program.associated_types, [&](const auto& entry) {
        return root_key(entry.first.first, entry.first.second);
    });
    std::erase_if(program.conformance_methods, [&](const auto& entry) {
        return root_key(std::get<0>(entry.first), std::get<1>(entry.first)) ||
               entry.second.second == root_module;
    });
    // IS1 A3: statement / list homes the root declared (or naming root parts).
    std::erase_if(program.conformance_homes, [&](const auto& entry) {
        return root_key(std::get<0>(entry.first), std::get<1>(entry.first)) ||
               entry.second == root_module;
    });
    std::erase_if(program.result_shapes, [&](const std::unique_ptr<Enumeration>& shape) {
        shape->root_seen = false;
        if (shape->module_name != name) {
            return false;
        }
        if (shape->import_phase != Program::phase_never) {
            shape->reclaim = true; // D242: the new root must create it again, alike
            kept.insert(shape.get());
            return false;
        }
        dropped.push_back(shape->name);
        program.enumerations->erase(shape->name);
        return true;
    });
    std::erase_if(*program.structures, [&](const auto& entry) {
        if (entry.second->module_name != name) {
            return false;
        }
        dropped.push_back(entry.first);
        return true;
    });
    std::erase_if(*program.enumerations, [&](const auto& entry) {
        if (entry.second->module_name != name || kept.contains(entry.second)) {
            return false;
        }
        dropped.push_back(entry.first);
        return true;
    });
    for (const auto& key : dropped) {
        if (program.nominal_layouts) {
            program.nominal_layouts->erase(key);
        }
        if (program.nominal_depths) {
            program.nominal_depths->erase(key);
        }
    }
    program.nominal_contains_array.reset();
    program.result_position_memo.reset();
    program.type_facts.reset();
    program.deep_interface_hashes.reset();
    program.alias_result_positions -=
        std::min(program.alias_result_positions, program.root_result_positions);
    program.root_result_positions = 0;
    program.traits_final = false;
    program.phases_complete = false;
    program.checking_phase = Program::phase_other;
    program.type_nesting = 0;
    program.alias_level = 0;
    program.alias_targets_resolving = 0;
    program.navigating = false;
}
void recheck_root(Program& program, bool executable, bool& needs_full) {
    needs_full = false;
    const auto reclaimed = [&] {
        if (program.reclaim_failed) {
            return false;
        }
        return std::none_of(program.result_shapes.begin(), program.result_shapes.end(),
                            [](const auto& shape) { return shape->reclaim; });
    };
    const bool forgot = std::exchange(program.instances_forgotten, false);
    try {
        run_phases(program, executable, true);
    } catch (const Stop&) {
        needs_full = forgot || !reclaimed();
        throw;
    }
    needs_full = forgot || !reclaimed();
}
// R4c c5: a template's parameter list (its instances' layouts depend on the order).
std::string generic_names(const std::vector<GenericParam>& generics) {
    std::string text;
    for (const auto& g : generics) {
        // DF.3a: the `linear` / `ref` prefixes change which instances exist (crux-deep-9).
        text += text.empty() ? "<" : ",";
        text += g.linear ? "linear " : "";
        text += g.ref ? "ref " : "";
        text += g.name;
    }
    return text.empty() ? text : text + ">";
}
std::string interface_text(const Module& module) {
    std::ostringstream out;
    out << module.name << '\n';
    for (const auto& enumeration : module.enumerations) {
        out << "enum " << enumeration.name << generic_names(enumeration.generics)
            << " public=" << enumeration.public_symbol
            << " copyable=" << enumeration.type.copyable()
            << " cleanup=" << enumeration.type.needs_cleanup()
            << " results=" << enumeration.type.contains_result() << " {";
        for (const auto& variant : enumeration.variants) {
            out << variant.name << (variant.wraps ? " wraps{" : "{");
            for (const auto& field : variant.fields) {
                out << field.name << ':' << field.type.name << " public=" << field.public_symbol
                    << ';';
            }
            out << '}';
        }
        out << "}\n";
    }
    for (const auto& structure : module.structures) {
        // Private layout dependencies also affect the representation of public aggregates.
        out << "struct " << structure.name << generic_names(structure.generics)
            << " public=" << structure.public_symbol << " copyable=" << structure.type.copyable()
            << " cleanup=" << structure.type.needs_cleanup()
            << " results=" << structure.type.contains_result()
            << " destructor=" << (structure.destructor != nullptr)
            << " c=" << structure.c_layout // H3.1b2: C layout is part of the ABI
            << " u=" << structure.c_union
            << " linear=" << structure.linear; // DF.4a: must-consume (crux-deep-12)
        if (structure.distinct) {
            out << " distinct"; // H3.1c: D is T's ABI, and no fields / initializer (D705)
        }
        // H3.1b (D693, L30): built-in directives change layout, private fields included.
        const auto directives = [&](const std::vector<BuiltinAnnotation>& list) {
            for (const auto& a : list) {
                out << " @" << a.space << "::" << a.name;
                if (a.number) {
                    out << '(' << *a.number << ')';
                } else if (a.text) {
                    out << "(\"" << a.text->size() << ':' << *a.text << "\")";
                }
            }
        };
        directives(structure.annotations);
        out << " {";
        for (const auto& field : structure.fields) {
            out << field.name << ':' << field.type.name << " public=" << field.public_symbol;
            directives(field.annotations);
            out << ';';
        }
        out << "}\n";
    }
    for (const auto& c : module.constants) {
        if (c.public_symbol) {
            if (c.expr->floating_constant) {
                out << "const " << c.name << ':' << c.type.name << '='
                    << floating_bits(*c.expr->floating_constant) << '\n';
                continue;
            }
            Wide value = *c.expr->constant;
            bool negative = value < 0;
            if (negative) {
                value = -value;
            }
            std::string digits;
            do {
                digits += static_cast<char>('0' + value % 10);
                value /= 10;
            } while (value);
            if (negative) {
                digits += '-';
            }
            std::reverse(digits.begin(), digits.end());
            out << "const " << c.name << ':' << c.type.name << '=' << digits << '\n';
        }
    }
    for (const auto& alias : module.aliases) {
        if (alias.public_symbol && alias.resolved) {
            // A generic alias spells its parameters: `type V<A,B>=Pair<A, B>` and
            // `type V<B,A>=Pair<A, B>` expand differently (D474).
            out << "type " << alias.name << generic_names(alias.generics) << '='
                << alias.resolved->name << '\n';
        }
    }
    // R4c c2: an impl elsewhere checks against these (unresolved spellings, Self kept); a
    // module without interfaces / impls keeps its text byte for byte (D567).
    for (const auto& interface : module.interfaces) {
        if (!interface.public_symbol) {
            continue;
        }
        out << (interface.unsafe_interface ? "unsafe " : "") << "interface " << interface.name;
        for (const auto& g : interface.generics) {
            out << (&g == &interface.generics.front() ? '<' : ',') << g.name;
        }
        out << (interface.generics.empty() ? "" : ">") << " {";
        for (const auto& a : interface.types) {
            out << (a.ref ? "ref type " : "type ") << a.name << ';'; // DF.3b, crux-deep-9
        }
        for (const auto& r : interface.requirements) {
            out << "fn " << r.name << '(';
            for (const auto& p : r.parameters) {
                out << p.type.name << ',';
            }
            out << "):" << r.result.name << " from=" << r.borrow_from
                << " unsafe=" << r.unsafe_function << ';';
        }
        out << "}\n";
    }
    // IS1 A2: list conformances WITH interface args (`Into<A>` vs `Into<B>` differ) and the
    // module-scope associated types they map through (D475).
    const auto spell = [](const auto& self, std::ostringstream& to, const Type& t) -> void {
        to << t.name << '/' << static_cast<int>(t.form);
        if (t.element) {
            to << '[';
            self(self, to, *t.element);
            to << ']';
        }
        if (t.args) {
            to << '<';
            for (const auto& a : *t.args) {
                self(self, to, a.type);
                to << ',';
            }
            to << '>';
        }
    };
    const auto written = [&](std::ostringstream& to, const Type& t) { spell(spell, to, t); };
    for (const auto& c : module.conformances) {
        out << "conform " << (c.unsafe_marker ? "unsafe " : "");
        written(out, c.interface_type);
        out << " for ";
        written(out, c.target);
        // H4.1b: a conditional marker head's bounds decide which instances opt in.
        for (const auto& p : c.statement_generics) {
            out << ' ' << p.name << ':';
            for (const auto& b : p.bounds) {
                out << b << '+';
            }
        }
        if (c.statement) {
            out << " stmt";
            // D475: a generic instance elsewhere maps `T.Name` through a statement's resolved
            // associated types, so a changed one must change the key (IS1 A5: was the
            // legacy `impl` line).
            if (c.statement_record && *c.statement_record < module.statement_records.size()) {
                for (const auto& a : module.statement_records[*c.statement_record].types) {
                    out << " type " << a.name << '=' << (a.resolved ? a.resolved->name.str() : "?")
                        << ';';
                }
            }
        }
        out << '\n';
    }
    for (const auto& d : module.associated_definitions) {
        out << "assoc " << d.owner.name << '.';
        if (d.interface) {
            written(out, *d.interface);
            out << '.';
        }
        out << d.name << '=' << (d.resolved ? d.resolved->name.str() : "?") << '\n';
    }
    for (const auto& f : module.functions) {
        if (f.public_symbol) {
            // IS1 A6: a qualified member under its key (its link name changes with it).
            out << "fn " << (f.conformance_qualifier ? qualified_member_name(f) : f.name)
                << generic_names(f.generics);
            // R5c.1 (D-R5c.11, crux-deep-10): a bound edit (a bounded member's added `T: Eq`)
            // changes which calls an importer may make, so it rekeys the importer.
            for (const auto& g : f.generics) {
                for (const auto& b : g.bounds) {
                    out << ' ' << g.name << ':' << b;
                }
            }
            out << '(';
            for (const auto& p : f.parameters) {
                out << p.type.name << ',';
            }
            if (f.c_variadic) {
                out << "...,";
            }
            out << "):" << f.result.name << " receiver=" << f.receiver << " references=";
            if (f.borrow_source) {
                out << "from:" << *f.borrow_source;
                for (const size_t field : f.borrow_field) {
                    out << '.' << field;
                }
            } else {
                out << "non_escaping";
            }
            out << " replace=";
            for (bool replaces : f.replaces_parameters) {
                out << replaces;
            }
            out << '\n';
            // D787 (crux-deep-11): an importer's lowering inlines a projection body, so the
            // body is interface: editing it rekeys every importer.
            if (const auto* body = inline_projection(f)) {
                out << "inline " << f.link_name << ' ' << projection_text(f, *body) << '\n';
            }
        }
    }
    return out.str();
}
namespace {
// D787: the whitelist of inline_projection: reads of parameters, fields, view lengths / data
// pointers, pointer casts and StringView bytes. None calls, allocates, checks or panics, so the
// value is the same wherever it is computed and lowering needs no source position for it.
bool projection_expr(const Function& f, const Expr& e) {
    if (e.constant || e.floating_constant) {
        return false;
    }
    const auto operand = [&](size_t count) {
        return e.args.size() == count && e.args[0] && projection_expr(f, *e.args[0]);
    };
    switch (e.kind) {
    case Expr::Name:
        return e.link_name.empty() && e.dyn_slot == -1 && e.args.empty() &&
               std::ranges::any_of(f.parameters,
                                   [&](const Parameter& p) { return p.symbol == e.symbol; });
    case Expr::Member:
        return !e.field_indices.empty() && operand(1);
    case Expr::Dereference:
        return e.args.size() == 1 && e.args[0] && !e.args[0]->type.pointer() && operand(1);
    case Expr::Length:
        return operand(1);
    case Expr::PointerMethod:
        return (e.text == "as_ptr" || e.text == "cast" || e.text == "cast_const") && operand(1);
    case Expr::Cast:
        return e.args.size() == 1 && e.args[0] && e.args[0]->type.string_view() && operand(1);
    default:
        return false;
    }
}
void projection_spell(const Function& f, const Expr& e, std::string& out) {
    out += std::to_string(static_cast<int>(e.kind));
    out += ':';
    // A parameter read spells its index (below), not its name: renaming a parameter is not an
    // interface change and must not rekey importers.
    if (e.kind != Expr::Name) {
        out += e.text;
    }
    out += ':';
    out += e.type.name.str();
    for (const size_t index : e.field_indices) {
        out += '.';
        out += std::to_string(index);
    }
    if (e.kind == Expr::Name) {
        for (size_t i = 0; i < f.parameters.size(); ++i) {
            if (f.parameters[i].symbol == e.symbol) {
                out += "#" + std::to_string(i);
            }
        }
    }
    out += '(';
    for (const auto& arg : e.args) {
        projection_spell(f, *arg, out);
        out += ',';
    }
    out += ')';
}
} // namespace
const Expr* inline_projection(const Function& f) {
    if (f.test || f.builtin || f.placeholder || f.poisoned || f.partial_body || f.closure ||
        f.instance || f.never_result || f.unsafe_function || f.c_abi != Function::CAbi::None ||
        !f.generics.empty() || f.owner_generics != 0 || f.inline_hint == "noinline" || !f.body ||
        f.body->kind != Stmt::Block || f.body->statements.size() != 1 || f.result.needs_cleanup() ||
        f.result.name == "void") {
        return nullptr;
    }
    const auto& only = *f.body->statements[0];
    if (only.kind != Stmt::Return || !only.expr) {
        return nullptr;
    }
    for (const auto& p : f.parameters) {
        if (p.symbol < 0 || p.raw_address || p.params || p.type.needs_cleanup()) {
            return nullptr;
        }
    }
    return projection_expr(f, *only.expr) ? only.expr.get() : nullptr;
}
std::string projection_text(const Function& f, const Expr& body) {
    std::string text;
    projection_spell(f, body, text);
    return text;
}
std::string imported_symbol_identities(const Program& program, size_t unit, bool reexported_only) {
    if (unit >= program.units.size()) {
        throw std::logic_error("imported_symbol_identities: unit index out of range");
    }
    std::string text;
    for (const auto& [alias, symbol] : program.units[unit]->imported_symbols) {
        if (reexported_only && !symbol.reexported) {
            continue;
        }
        if (symbol.unit >= program.units.size()) {
            throw std::logic_error("imported_symbol_identities: import index out of range");
        }
        const auto& defining = *program.units[symbol.unit];
        text += alias + '=' + std::to_string(static_cast<int>(symbol.kind)) + ':' +
                defining.package_id + ':' + defining.module.name + ':' + symbol.name + '\n';
    }
    return text;
}
const std::string& deep_interface_hash(const Program& program, size_t unit) {
    if (unit >= program.units.size()) {
        throw std::logic_error("deep_interface_hash: unit index out of range");
    }
    if (!program.deep_interface_hashes) {
        program.deep_interface_hashes =
            std::make_unique<std::vector<std::string>>(program.units.size());
    }
    auto& memo = *program.deep_interface_hashes;
    memo.resize(program.units.size());
    // Iterative post-order walk: import chains may be arbitrarily deep (no recursion limit). A
    // unit is `open` from its first visit until hashed: meeting an open unit again before it is
    // hashed means a cycle (load_program rejects them; the check keeps the walk finite anyway).
    std::vector<bool> open(program.units.size(), false);
    std::vector<std::pair<size_t, bool>> pending{{unit, false}};
    while (!pending.empty()) {
        const auto [at, imports_done] = pending.back();
        pending.pop_back();
        if (!memo[at].empty()) {
            continue;
        }
        const auto imports = deep_import_order(program, at);
        if (!imports_done) {
            if (open[at]) {
                throw std::logic_error("deep_interface_hash: import cycle");
            }
            open[at] = true;
            pending.emplace_back(at, true);
            for (auto import : imports) {
                if (memo[import].empty()) {
                    if (open[import]) {
                        throw std::logic_error("deep_interface_hash: import cycle");
                    }
                    pending.emplace_back(import, false);
                }
            }
            continue;
        }
        // R5.3d: what each `pub import` resolves to is part of the facade's interface, so a
        // rebinding edit rekeys importers that name the item by qualification.
        const auto text = interface_text(program.units[at]->module) + "reexports\n" +
                          imported_symbol_identities(program, at, true);
        Hasher hasher;
        hasher.update("crux-deep-12\n").update(std::to_string(text.size()) + '\n').update(text);
        for (auto import : imports) {
            if (memo[import].empty()) {
                // Unreachable: every import was pushed above this unit, so it is hashed first.
                throw std::logic_error("deep_interface_hash: import cycle");
            }
            hasher.update(memo[import]);
        }
        memo[at] = hasher.hex_digest();
    }
    return memo[unit];
}
std::vector<size_t> deep_import_order(const Program& program, size_t unit) {
    if (unit >= program.units.size()) {
        throw std::logic_error("deep_import_order: unit index out of range");
    }
    std::vector<size_t> imports;
    for (const auto& [name, index] : program.units[unit]->imports) {
        (void)name;
        if (index >= program.units.size()) {
            throw std::logic_error("deep_import_order: import index out of range");
        }
        imports.push_back(index);
    }
    // Symbol imports key on their defining unit (also through `pub import` re-exports, R5.3d):
    // a facade's other items never enter an importer's key.
    for (const auto& [name, symbol] : program.units[unit]->imported_symbols) {
        (void)name;
        if (symbol.unit >= program.units.size()) {
            throw std::logic_error("deep_import_order: import index out of range");
        }
        if (symbol.unit != unit) {
            imports.push_back(symbol.unit);
        }
    }
    std::sort(imports.begin(), imports.end());
    imports.erase(std::unique(imports.begin(), imports.end()), imports.end());
    const auto order = [&](size_t a, size_t b) {
        const auto& left = *program.units[a];
        const auto& right = *program.units[b];
        return std::tie(left.module.name, left.package_id, left.source->path) <
               std::tie(right.module.name, right.package_id, right.source->path);
    };
    std::sort(imports.begin(), imports.end(), order);
    return imports;
}
} // namespace crux
namespace crux {
std::optional<SymbolReference> resolve_type_reference(Program& program, size_t unit_index,
                                                      const std::string& name) {
    if (!program.structures || !program.enumerations || unit_index >= program.units.size()) {
        return {};
    }
    auto& unit = *program.units[unit_index];
    auto& diagnostics = unit.source->diagnostics;
    const auto preserved = diagnostics.size();
    // An editor query is not a spelled use: it must not spend the program's result budget, or
    // enough hovers would push later lookups over it.
    // A navigation lookup also reaches poisoned types (D224): poison gates checking only.
    struct BudgetRestore {
        Program& program;
        size_t spent, root_spent;
        ~BudgetRestore() {
            program.alias_result_positions = spent;
            program.root_result_positions = root_spent;
            program.navigating = false;
        }
    } restore{program, program.alias_result_positions, program.root_result_positions};
    program.navigating = true;
    try {
        // A name that spells a type alias navigates to the alias, not through it to its target
        // (R3b.4). Only an alias checking resolved: this never resolves one (see above).
        if (const auto found = visible_alias(program, unit, name); found && found->alias.resolved) {
            return describe(found->owner, found->alias);
        }
        const auto type = resolve_type(program, unit, Type{name}, {0, 0});
        if (type.form != Type::Named) {
            return {};
        }
        auto owner = [&](const std::string& module_name) -> const Unit* {
            for (const auto& candidate : program.units) {
                if (candidate->module.name == module_name) {
                    return candidate.get();
                }
            }
            return nullptr;
        };
        if (auto found = program.structures->find(type.name); found != program.structures->end()) {
            if (const auto* defining = owner(found->second->module_name)) {
                return describe(*defining, *found->second);
            }
        }
        if (auto found = program.enumerations->find(type.name);
            found != program.enumerations->end() && found->second->type.form == Type::Named) {
            if (const auto* defining = owner(found->second->module_name)) {
                return describe(*defining, *found->second);
            }
        }
    } catch (const Stop&) {
        diagnostics.erase(diagnostics.begin() + static_cast<std::ptrdiff_t>(preserved),
                          diagnostics.end());
    } catch (const Poisoned&) {
        // An alias that failed, or never ran, before it resolved has no target to describe
        // (D201).
        return {};
    }
    return {};
}
std::string linear_consume_hint(const Program& program, const Type& type) {
    return linear_hint_text(program, type);
}
} // namespace crux
