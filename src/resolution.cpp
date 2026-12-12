// Editor resolution support: precise identifier spans and declaration rendering.
// The checker records use sites through these helpers; diagnostics can also render generated types.
#include "crux.hpp"
#include "diagnostic_render.hpp"

namespace crux {
namespace {
bool identifier_start(char c) {
    const auto byte = static_cast<unsigned char>(c);
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || byte >= 0x80;
}
bool identifier_part(char c) {
    return identifier_start(c) || (c >= '0' && c <= '9');
}
// Skips whitespace and comments; returns the first significant byte position.
size_t skip_trivia(const std::string& text, size_t at, size_t end) {
    while (at < end) {
        const char c = text[at];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            ++at;
        } else if (c == '/' && at + 1 < end && text[at + 1] == '/') {
            while (at < end && text[at] != '\n') {
                ++at;
            }
        } else if (c == '/' && at + 1 < end && text[at + 1] == '*') {
            at += 2;
            while (at + 1 < end && !(text[at] == '*' && text[at + 1] == '/')) {
                ++at;
            }
            at = std::min(end, at + 2);
        } else {
            break;
        }
    }
    return at;
}
size_t identifier_end(const std::string& text, size_t at, size_t end) {
    while (at < end && identifier_part(text[at])) {
        ++at;
    }
    return at;
}
std::string display_field(const Field& field) {
    return std::string(field.public_symbol ? "pub " : "") + field.name + ": " +
           display_type(field.type);
}
std::string format_wide(Wide n) {
    if (n == 0) {
        return "0";
    }
    const bool negative = n < 0;
    if (negative) {
        n = -n;
    }
    std::string out;
    while (n > 0) {
        out += static_cast<char>('0' + static_cast<int>(n % 10));
        n /= 10;
    }
    if (negative) {
        out += '-';
    }
    std::reverse(out.begin(), out.end());
    return out;
}
std::string display_variant(const Enumeration& enumeration, const Variant& variant) {
    std::string result = enumeration.name + '.' + variant.name;
    if (!variant.fields.empty()) {
        result += " { ";
        for (size_t i = 0; i < variant.fields.size(); ++i) {
            result += (i ? ", " : "") + display_field(variant.fields[i]);
        }
        result += " }";
    } else if (enumeration.has_backing_int() && variant.has_discriminant) {
        result += " = " + format_wide(variant.discriminant_value);
    }
    return result;
}
std::string module_line(const Module& module) {
    return "module " + display_name(module.name) + '\n';
}
// Use the same spelling for pointers, slices, tuples and other wrappers in
// diagnostics and editor displays. Only generated nominal names need context.
std::string render_type(const Type& type, const auto& named) {
    const auto nested = [&](const Type& child) { return render_type(child, named); };
    switch (type.form) {
    case Type::Parameter:
        return type.name.str();
    case Type::Interface:
        if (type.fn_interface()) { // R4d d3 slice 3: `Fn(A): R`
            const std::string& spelled = type.name.str();
            std::string text = spelled.substr(0, spelled.find('(') + 1);
            for (size_t i = 0; i < type.params->size(); ++i) {
                text += (i ? ", " : "") + nested((*type.params)[i]);
            }
            text += ')';
            return type.element->name == "void" ? text : text + ": " + nested(*type.element);
        }
        return display_name(type.name.str());
    case Type::Tuple: {
        std::string text = "(";
        for (size_t i = 0; type.params && i < type.params->size(); ++i) {
            text += (i ? ", " : "") + nested((*type.params)[i]);
        }
        text += ')';
        return text;
    }
    case Type::Named:
        if (type.params) {
            std::string text = "(";
            for (size_t i = 0; i < type.params->size(); ++i) {
                text += (i ? ", " : "") + nested((*type.params)[i]);
            }
            text += ')';
            return text;
        }
        // String literals have type StringView without an import: show the short name.
        if (type.name == Type::string_view_name) {
            return "StringView";
        }
        if (type.name == Type::cstr_name) {
            return "CStr"; // SA.5: the lang item's short name, like StringView
        }
        if (type.name == Type::wstr_name) {
            return "WStr";
        }
        return named(type);
    case Type::Optional:
        return type.element->form == Type::Optional || type.element->form == Type::ConstPointer ||
                       type.element->fn_pointer()
                   ? '(' + nested(*type.element) + ")?"
                   : nested(*type.element) + '?';
    case Type::Pointer:
    case Type::ConstPointer: {
        const auto& element = *type.element;
        auto text = nested(element);
        if (element.form == Type::Optional || element.reference() || element.form == Type::Owner ||
            (type.form == Type::ConstPointer && element.pointer())) {
            text = '(' + text + ')';
        }
        return (type.form == Type::ConstPointer ? "const " : "") + text + '*';
    }
    case Type::SharedReference:
        if (type.slice()) {
            return "Slice<" + nested(*type.element->element) + '>';
        }
        return '&' + nested(*type.element);
    case Type::MutableReference:
        if (type.slice()) {
            return "SliceMut<" + nested(*type.element->element) + '>';
        }
        return "&mut " + nested(*type.element);
    case Type::Array: {
        // `T[N]`; a reference, optional or owner element is parenthesized, as in the source.
        const auto& element = *type.element;
        auto text = nested(element);
        if (element.form == Type::Optional || element.reference() || element.form == Type::Owner ||
            element.fn_pointer()) {
            text = '(' + text + ')';
        }
        if (type.length == Type::unsized) {
            return text + "[]";
        }
        return text + '[' +
               (type.length_text.empty() ? std::to_string(type.length) : type.length_text.str()) +
               ']';
    }
    case Type::Owner:
        return "own " + nested(*type.element);
    case Type::Result:
        return "Result<" + nested(*type.element) + ", " + nested(*type.error) + '>';
    case Type::FnPointer: {
        std::string text =
            type.c_fn_pointer() ? std::string("extern ") + abi_name(type.fn_abi()) + " fn(" : "fn(";
        for (size_t i = 0; i < type.params->size(); ++i) {
            text += (i ? ", " : "") + nested((*type.params)[i]);
        }
        text += ')';
        return type.element->name == "void" ? text : text + ": " + nested(*type.element);
    }
    }
    return display_name(type.name.str());
}
// A closure environment is a compiler-created struct. Point to the literal that
// created it, including when explaining a failing capture in a structural bound.
std::string diagnostic_name(const Program& program, const Type& type) {
    if (program.structures && type.name.str().find('$') != std::string::npos) {
        // The ordinary spelling of a generic embeds the internal names of its
        // arguments. Render those arguments from the checked types instead.
        const auto instance = [&](const auto& value) {
            std::string text = display_type(value.instance_of->type) + "<";
            for (size_t i = 0; i < value.instance_args.size(); ++i) {
                text += (i ? ", " : "") + display_diagnostic_type(program, value.instance_args[i]);
            }
            return text + ">";
        };
        const auto found = program.structures->find(type.name);
        if (found != program.structures->end()) {
            const auto& st = *found->second;
            const auto& root = st.instance_of ? *st.instance_of : st;
            if (root.closure) {
                for (const auto& unit : program.units) {
                    if (unit && unit->source && unit->module.name == root.module_name) {
                        const Source& source = *unit->source;
                        const auto [line, column] = source.position(root.span.start);
                        auto file = source.path.substr(source.path.find_last_of("/\\") + 1);
                        return "closure at " + file + ":" + std::to_string(line) + ":" +
                               std::to_string(column);
                    }
                }
                return "closure";
            }
            if (root.async_fn) {
                const auto& f = *root.async_fn;
                return std::string(f.generator ? "generator from " : "operation from ") +
                       display_name(root.module_name + "." + f.name);
            }
            if (st.instance_of) {
                return instance(st);
            }
        } else if (program.enumerations) {
            const auto e = program.enumerations->find(type.name);
            if (e != program.enumerations->end() && e->second->instance_of) {
                return instance(*e->second);
            }
        }
    }
    return display_name(type.name.str());
}
} // namespace
std::string display_type(const Type& type) {
    return render_type(type, [](const Type& named) { return display_name(named.name.str()); });
}
std::string display_diagnostic_type(const Program& program, const Type& type) {
    return render_type(type, [&](const Type& named) { return diagnostic_name(program, named); });
}
std::string display_function(const Function& function) {
    std::string result = function.public_symbol ? "pub " : "";
    result += function.unsafe_function ? "unsafe fn " : "fn ";
    result +=
        function.destructor_target.empty() ? function.name : "drop " + function.destructor_target;
    result += '(';
    for (size_t i = 0; i < function.parameters.size(); ++i) {
        const auto& parameter = function.parameters[i];
        result += (i ? ", " : "") + std::string(parameter.params ? "params " : "") +
                  std::string(parameter.mutable_binding ? "var " : "") + parameter.name + ": " +
                  display_type(parameter.type);
    }
    result += ')';
    if (function.never_result) {
        result += ": never"; // H2.1d rewrites the result to void; show the spelling
    } else if (function.result.form == Type::Result) {
        if (function.result.element->name != "void") {
            result += ": " + display_type(*function.result.element);
        }
        result += " fails " + display_type(*function.result.error);
    } else if (function.result.name != "void") {
        result += ": " + display_type(function.result);
    }
    if (!function.borrow_from.empty()) {
        result += " from " + function.borrow_from;
        for (const auto& field : function.borrow_from_fields) {
            result += '.' + field;
        }
        for (const auto& name : function.borrow_from_more) {
            result += ", ";
            result += name;
        }
    }
    return result;
}
std::vector<Span> path_spans(const std::string& text, size_t start, size_t end) {
    std::vector<Span> result;
    end = std::min(end, text.size());
    auto at = skip_trivia(text, start, end);
    if (at < end && text[at] == '.') {
        at = skip_trivia(text, at + 1, end);
    }
    while (at < end && identifier_start(text[at])) {
        const auto finish = identifier_end(text, at, end);
        result.push_back({at, finish});
        at = skip_trivia(text, finish, end);
        if (at + 1 < end && text[at] == ':' && text[at + 1] == ':') {
            at = skip_trivia(text, at + 2, end);
        } else if (at < end && text[at] == '.' && (at + 1 >= end || text[at + 1] != '.')) {
            at = skip_trivia(text, at + 1, end);
        } else {
            break;
        }
    }
    return result;
}
std::vector<Span> keyword_path(const std::string& text, Span within, const std::string& keyword) {
    const auto keyword_at = identifier_span(text, within, keyword);
    if (keyword_at.end == 0) {
        return {};
    }
    return path_spans(text, keyword_at.end, within.end);
}
std::vector<Span> module_declaration_path(const std::string& text) {
    const auto first = skip_trivia(text, 0, text.size());
    const auto keyword_at = identifier_span(text, {first, text.size()}, "module");
    if (keyword_at.end == 0 || keyword_at.start != first) {
        return {};
    }
    return path_spans(text, keyword_at.end, text.size());
}
Span identifier_span(const std::string& text, Span within, const std::string& name) {
    const auto end = std::min(within.end, text.size());
    auto at = within.start;
    while (at < end) {
        at = skip_trivia(text, at, end);
        if (at >= end) {
            break;
        }
        const char c = text[at];
        if (c == '"') {
            ++at;
            while (at < end && text[at] != '"') {
                at += text[at] == '\\' ? 2 : 1;
            }
            ++at;
        } else if (identifier_start(c)) {
            const auto finish = identifier_end(text, at, end);
            if (text.compare(at, finish - at, name) == 0 && finish - at == name.size()) {
                return {at, finish};
            }
            at = finish;
        } else if (c >= '0' && c <= '9') {
            at = identifier_end(text, at, end);
        } else {
            ++at;
        }
    }
    return {};
}
Span identifier_before(const std::string& text, size_t before, char separator) {
    auto at = std::min(before, text.size());
    auto back = [&] {
        while (at > 0 && (text[at - 1] == ' ' || text[at - 1] == '\t' || text[at - 1] == '\r' ||
                          text[at - 1] == '\n')) {
            --at;
        }
    };
    back();
    if (at == 0 || text[at - 1] != separator) {
        return {};
    }
    --at;
    back();
    const auto finish = at;
    while (at > 0 && identifier_part(text[at - 1])) {
        --at;
    }
    if (at == finish || !identifier_start(text[at])) {
        return {};
    }
    return {at, finish};
}
Span member_after(const std::string& text, size_t after) {
    auto at = skip_trivia(text, after, text.size());
    if (at >= text.size() || text[at] != '.') {
        return {};
    }
    at = skip_trivia(text, at + 1, text.size());
    if (at >= text.size() || !identifier_start(text[at])) {
        return {};
    }
    return {at, identifier_end(text, at, text.size())};
}
namespace {
SymbolReference described(const Unit& owner, SymbolReference::Kind kind, Span declaration,
                          std::string detail, bool public_symbol = false) {
    SymbolReference result;
    result.kind = kind;
    result.target = owner.source->path;
    result.declaration = declaration;
    result.detail = std::move(detail);
    result.public_symbol = public_symbol;
    return result;
}
Span first_or(const std::vector<Span>& names, Span fallback, bool last = false) {
    if (names.empty()) {
        return fallback;
    }
    return last ? names.back() : names.front();
}
} // namespace
SymbolReference describe(const Unit& owner, const Function& function) {
    const auto names = keyword_path(owner.source->text, function.span, "fn");
    const bool method = function.name.find('.') != std::string::npos;
    return described(owner, method ? SymbolReference::Method : SymbolReference::Function,
                     first_or(names, function.span, true),
                     module_line(owner.module) + display_function(function),
                     function.public_symbol);
}
SymbolReference describe(const Unit& owner, const Structure& structure) {
    const auto names = keyword_path(owner.source->text, structure.span, "struct");
    return described(owner, SymbolReference::Structure, first_or(names, structure.span),
                     module_line(owner.module) + (structure.public_symbol ? "pub " : "") +
                         (structure.linear ? "linear " : "") +
                         (structure.ref_struct ? "ref struct " : "struct ") + structure.name,
                     structure.public_symbol);
}
SymbolReference describe(const Unit& owner, const Structure& structure, const Field& field) {
    auto span = identifier_span(owner.source->text, field.span, field.name);
    return described(owner, SymbolReference::Field, span.end ? span : field.span,
                     structure.name + '.' + display_field(field), field.public_symbol);
}
SymbolReference describe(const Unit& owner, const Enumeration& enumeration) {
    const auto names = keyword_path(owner.source->text, enumeration.span, "enum");
    std::string detail = module_line(owner.module) + (enumeration.public_symbol ? "pub " : "") +
                         (enumeration.linear ? "linear " : "") +
                         (enumeration.ref_enum ? "ref enum " : "enum ") + enumeration.name;
    if (enumeration.has_backing_int()) {
        detail += ": " + display_type(*enumeration.repr_type);
    }
    return described(owner, SymbolReference::Enumeration, first_or(names, enumeration.span),
                     std::move(detail), enumeration.public_symbol);
}
SymbolReference describe(const Unit& owner, const Enumeration& enumeration, size_t variant) {
    const auto& selected = enumeration.variants.at(variant);
    auto span = identifier_span(owner.source->text, selected.span, selected.name);
    return described(owner, SymbolReference::Variant, span.end ? span : selected.span,
                     module_line(owner.module) + display_variant(enumeration, selected));
}
SymbolReference describe(const Unit& owner, const Constant& constant) {
    const auto names = keyword_path(owner.source->text, constant.span, "const");
    return described(owner, SymbolReference::Constant, first_or(names, constant.span),
                     module_line(owner.module) + (constant.public_symbol ? "pub " : "") + "const " +
                         constant.name + ": " + display_type(constant.type),
                     constant.public_symbol);
}
SymbolReference describe(const Unit& owner, const TypeAlias& alias) {
    const auto names = keyword_path(owner.source->text, alias.span, "type");
    auto detail =
        module_line(owner.module) + (alias.public_symbol ? "pub " : "") + "type " + alias.name;
    // A placeholder (D227) kept only the name: nothing was written to show.
    if (!alias.placeholder) {
        const auto written = display_type(alias.target);
        detail += " = " + written;
        if (alias.resolved) {
            const auto resolved = display_type(*alias.resolved);
            if (resolved != written) {
                detail += "\n// resolves to " + resolved;
            }
        }
    }
    return described(owner, SymbolReference::Alias, first_or(names, alias.span), std::move(detail),
                     alias.public_symbol);
}
SymbolReference describe_module(const Unit& owner) {
    const auto& text = owner.source->text;
    const auto names = keyword_path(text, {0, text.size()}, "module");
    const Span declared = names.empty() ? Span{} : Span{names.front().start, names.back().end};
    return described(owner, SymbolReference::Module, declared,
                     "module " + display_name(owner.module.name));
}
void index_declarations(const Program& program, size_t unit_index, ResolutionIndex& index) {
    const auto& unit = *program.units.at(unit_index);
    const auto& path = unit.source->path;
    const auto& module = unit.module;
    auto add = [&](SymbolReference reference) {
        if (reference.declaration.end > reference.declaration.start) {
            reference.file = path;
            reference.span = reference.declaration;
            index.references.push_back(std::move(reference));
        }
    };
    for (const auto& function : module.functions) {
        if (function.destructor_target.empty()) {
            add(describe(unit, function));
        }
        for (const auto& parameter : function.parameters) {
            add(described(unit, SymbolReference::Local, parameter.span,
                          std::string(parameter.mutable_binding ? "var " : "let ") +
                              parameter.name + ": " + display_type(parameter.type)));
        }
    }
    for (const auto& structure : module.structures) {
        add(describe(unit, structure));
        for (const auto& field : structure.fields) {
            add(describe(unit, structure, field));
        }
    }
    for (const auto& enumeration : module.enumerations) {
        add(describe(unit, enumeration));
        for (size_t i = 0; i < enumeration.variants.size(); ++i) {
            add(describe(unit, enumeration, i));
        }
    }
    for (const auto& constant : module.constants) {
        add(describe(unit, constant));
    }
    for (const auto& alias : module.aliases) {
        add(describe(unit, alias));
    }
    // Imports link each path segment to the identity selected by the module loader.
    const auto& text = unit.source->text;
    for (const auto& import : module.imports) {
        auto segments = keyword_path(text, import.span, "import");
        if (segments.empty()) {
            // D1104: a grouped item's span holds only its own path (`b::Y as Z` of
            // `import a::{X, b::Y as Z};`), no keyword.
            segments = path_spans(text, import.span.start, import.span.end);
        }
        if (segments.empty()) {
            continue;
        }
        std::optional<SymbolReference> target;
        if (auto found = unit.imported_symbols.find(import.alias);
            found != unit.imported_symbols.end()) {
            const auto& symbol = found->second;
            const auto& defining = *program.units.at(symbol.unit);
            for (const auto& function : defining.module.functions) {
                if (function.name == symbol.name) {
                    target = describe(defining, function);
                }
            }
            for (const auto& structure : defining.module.structures) {
                if (structure.name == symbol.name) {
                    target = describe(defining, structure);
                }
            }
            for (const auto& enumeration : defining.module.enumerations) {
                if (enumeration.name == symbol.name) {
                    target = describe(defining, enumeration);
                }
            }
            for (const auto& constant : defining.module.constants) {
                if (constant.name == symbol.name) {
                    target = describe(defining, constant);
                }
            }
            for (const auto& alias : defining.module.aliases) {
                if (alias.name == symbol.name) {
                    target = describe(defining, alias);
                }
            }
        } else if (auto module_found = unit.imports.find(import.alias);
                   module_found != unit.imports.end()) {
            target = describe_module(*program.units.at(module_found->second));
        } else if (auto builtin = unit.builtin_types.find(import.alias);
                   builtin != unit.builtin_types.end()) {
            // StringView slice 3: a type import the loader maps to a std lang item struct
            // (`std::string::StringView` -> std.string.view) links to its declaration.
            const auto& full = builtin->second;
            const auto dot = full.rfind('.');
            for (const auto& defining : program.units) {
                if (dot == std::string::npos || defining->module.name != full.substr(0, dot)) {
                    continue;
                }
                for (const auto& structure : defining->module.structures) {
                    if (structure.name == full.substr(dot + 1)) {
                        target = describe(*defining, structure);
                    }
                }
            }
        }
        if (!target) {
            continue;
        }
        target->file = path;
        target->span = segments.back();
        index.references.push_back(*target);
        const auto alias =
            identifier_span(text, {segments.back().end, import.span.end}, import.alias);
        if (alias.end > alias.start) {
            target->span = alias;
            target->detail = "import alias " + import.alias + " =\n" + target->detail;
            index.references.push_back(*target);
        }
    }
}
} // namespace crux
