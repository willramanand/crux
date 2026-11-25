// textDocument/documentSymbol (syntax only).
#include "server.hpp"

namespace crux::lsp {
Json Server::symbol(const std::string& name, int kind, const std::string& detail,
                    const LineIndex& lines, Span range, Span selection, bool utf8_positions) {
    if (selection.end <= selection.start || selection.start < range.start ||
        selection.end > range.end) {
        selection = {range.start, range.start};
    }
    auto result = Json::object()
                      .set("name", Json::string(name))
                      .set("kind", Json::number(kind))
                      .set("range", lines.range(range, utf8_positions))
                      .set("selectionRange", lines.range(selection, utf8_positions));
    if (!detail.empty()) {
        result.set("detail", Json::string(detail));
    }
    return result;
}
Json Server::document_symbols(Document& document) const {
    Source source{display_path(document.path), document.text, {}};
    Module module;
    try {
        source.validate();
        auto tokens = lex(source);
        module = parse(source, tokens);
    } catch (const Stop&) {
        // No syntax tree for this text: keep the outline of the last text that parsed, so
        // it does not flicker away mid-edit (D227; its ranges may trail the edit).
        return document.symbols ? *document.symbols : Json::array();
    }
    const auto& text = document.text;
    const LineIndex lines(text);
    std::map<std::string, Json> structures;
    std::vector<std::string> structure_order;
    auto symbols = Json::array();
    for (const auto& structure : module.structures) {
        const auto names = keyword_path(text, structure.span, "struct");
        auto item = symbol(structure.name, 23, "", lines, structure.span,
                           names.empty() ? Span{} : names.front(), utf8);
        auto children = Json::array();
        for (const auto& field : structure.fields) {
            children.push(symbol(field.name, 8, display_type(field.type), lines, field.span,
                                 identifier_span(text, field.span, field.name), utf8));
        }
        item.set("children", std::move(children));
        structure_order.push_back(structure.name);
        structures.emplace(structure.name, std::move(item));
    }
    // c-c5g-ed (D486, D-C101): enums are built before functions so `drop fn Opt(..)` nests
    // under its enum as `drop`, like a struct destructor.
    std::map<std::string, Json> enumerations;
    std::vector<std::string> enumeration_order;
    for (const auto& enumeration : module.enumerations) {
        const auto names = keyword_path(text, enumeration.span, "enum");
        auto item = symbol(enumeration.name, 10, "", lines, enumeration.span,
                           names.empty() ? Span{} : names.front(), utf8);
        auto children = Json::array();
        for (const auto& variant : enumeration.variants) {
            children.push(symbol(variant.name, 22, "", lines, variant.span,
                                 identifier_span(text, variant.span, variant.name), utf8));
        }
        item.set("children", std::move(children));
        enumeration_order.push_back(enumeration.name);
        enumerations.emplace(enumeration.name, std::move(item));
    }
    for (const auto& function : module.functions) {
        if (function.test) {
            // L3 (D637): the outline shows `test "name"`, selected at the `test` keyword.
            const Span keyword{function.span.start, function.span.start + 4};
            symbols.push(symbol(
                "test \"" + function.test_name + '"', 12,
                function.test_panics.empty() ? "test" : "test panics " + function.test_panics,
                lines, function.span, keyword, utf8));
            continue;
        }
        const auto names = keyword_path(text, function.span, "fn");
        if (!function.destructor_target.empty()) {
            // c-raw-mem-ed4: `drop fn Holder(..)` nests under its struct as `drop` (D480: a
            // generic struct's destructor runs per instance).
            auto owner = structures.find(function.destructor_target);
            if (owner == structures.end()) {
                owner = enumerations.find(function.destructor_target);
                if (owner == enumerations.end()) {
                    continue;
                }
            }
            auto rebuilt = Json::array();
            if (const auto* existing = owner->second.get("children")) {
                for (const auto& child : existing->items()) {
                    rebuilt.push(child);
                }
            }
            rebuilt.push(symbol("drop", 6, "drop fn " + function.destructor_target, lines,
                                function.span, names.empty() ? Span{} : names.back(), utf8));
            owner->second.set("children", std::move(rebuilt));
            continue;
        }
        const auto dot = function.name.find('.');
        // A placeholder's signature did not parse (D227): no detail to show.
        auto detail = function.placeholder ? std::string() : display_function(function);
        if (dot != std::string::npos) {
            auto owner = structures.find(function.name.substr(0, dot));
            auto item = symbol(function.name.substr(dot + 1), 6, detail, lines, function.span,
                               names.empty() ? Span{} : names.back(), utf8);
            if (owner != structures.end()) {
                // Children are rebuilt below; Json exposes no mutable element access.
                auto rebuilt = Json::array();
                if (const auto* existing = owner->second.get("children")) {
                    for (const auto& child : existing->items()) {
                        rebuilt.push(child);
                    }
                }
                rebuilt.push(std::move(item));
                owner->second.set("children", std::move(rebuilt));
            } else {
                item = symbol(function.name, 6, detail, lines, function.span,
                              names.empty() ? Span{} : names.back(), utf8);
                symbols.push(std::move(item));
            }
            continue;
        }
        symbols.push(symbol(function.name, 12, detail, lines, function.span,
                            names.empty() ? Span{} : names.back(), utf8));
    }
    for (const auto& name : enumeration_order) {
        symbols.push(std::move(enumerations.at(name)));
    }
    for (const auto& constant : module.constants) {
        if (constant.name.starts_with('$')) {
            continue; // RF1.a: a field default's hidden constant
        }
        const auto names = keyword_path(text, constant.span, "const");
        symbols.push(symbol(constant.name, 14, display_type(constant.type), lines, constant.span,
                            names.empty() ? Span{} : names.front(), utf8));
    }
    // Module storage (`static`, `thread_local static`, module / extern `let` / `var`): Variable.
    for (const auto& global : module.globals) {
        const char* keyword = global.is_static ? "static" : global.mutable_binding ? "var" : "let";
        const auto names = keyword_path(text, global.span, keyword);
        const auto& shown = global.annotation ? *global.annotation : global.type;
        symbols.push(symbol(global.name, 13, display_type(shown), lines, global.span,
                            names.empty() ? Span{} : names.front(), utf8));
    }
    // IS1 C3: conformance statements (`u32 impl Hash;`, kind Interface, named by the line) and
    // associated definitions (`type T.Name = X;`, kind TypeParameter, named `T.Name`).
    for (const auto& c : module.conformances) {
        if (!c.statement || c.target_span.end <= c.target_span.start) {
            continue;
        }
        const auto semicolon = text.find(';', c.span.end);
        const Span range{c.target_span.start,
                         semicolon == std::string::npos ? c.span.end : semicolon + 1};
        symbols.push(symbol(display_type(c.target) + " impl " + display_type(c.interface_type), 11,
                            "", lines, range, c.target_span, utf8));
    }
    for (const auto& definition : module.associated_definitions) {
        const auto equals = text.find('=', definition.span.start);
        Span name{};
        if (equals != std::string::npos && equals < definition.span.end) {
            auto stop = equals;
            while (stop > definition.span.start &&
                   std::isspace(static_cast<unsigned char>(text[stop - 1]))) {
                --stop;
            }
            name = {stop - std::min(stop - definition.span.start, definition.name.size()), stop};
        }
        symbols.push(symbol(display_type(definition.owner) + "." + definition.name, 26,
                            "= " + display_type(definition.type), lines, definition.span, name,
                            utf8));
    }
    // c-static-assert-ed3: module-level `static_assert(cond, "message");` items, named by their
    // message (the condition is often long), kind Constant like a const item.
    for (const auto& item : module.static_asserts) {
        const auto& assertion = item.expr;
        if (!assertion) {
            continue;
        }
        std::string detail;
        if (assertion->args.size() == 2 && assertion->args[1] &&
            assertion->args[1]->literal == Expr::Literal::Text) {
            detail = "\"" + assertion->args[1]->text + "\"";
        }
        const auto start = assertion->span.start;
        const Span keyword = text.compare(start, 13, "static_assert") == 0 ? Span{start, start + 13}
                                                                           : Span{start, start};
        symbols.push(symbol("static_assert", 14, detail, lines, assertion->span, keyword, utf8));
    }
    for (const auto& name : structure_order) {
        symbols.push(std::move(structures.at(name)));
    }
    const auto module_names = keyword_path(text, {0, text.size()}, "module");
    const Span module_name =
        module_names.empty() ? Span{} : Span{module_names.front().start, module_names.back().end};
    auto root =
        symbol(display_type(Type{module.name}), 2, "", lines, {0, text.size()}, module_name, utf8);
    root.set("children", std::move(symbols));
    document.symbols = Json::array().push(std::move(root));
    return *document.symbols;
}
} // namespace crux::lsp
