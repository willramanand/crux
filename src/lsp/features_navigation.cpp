// textDocument/hover and textDocument/definition.
#include "bind_c/bind_c.hpp"
#include "docs.hpp"
#include "server.hpp"
#include "systems.hpp"

namespace crux::lsp {
// Interval indexes over this document's references and type paths, built once per analysis.
void Server::index_positions(Analysis& analysis) {
    if (analysis.reference_spans) {
        return;
    }
    std::vector<IntervalIndex::Entry> references;
    for (size_t i = 0; i < analysis.index.references.size(); ++i) {
        const auto& reference = analysis.index.references[i];
        if (reference.file == analysis.source->path) {
            references.push_back({reference.span.start, reference.span.end, i});
        }
    }
    std::vector<IntervalIndex::Entry> type_paths;
    type_paths.reserve(analysis.layout.type_paths.size());
    for (size_t i = 0; i < analysis.layout.type_paths.size(); ++i) {
        type_paths.push_back(
            {analysis.layout.type_paths[i].start, analysis.layout.type_paths[i].end, i});
    }
    analysis.reference_spans.emplace(std::move(references));
    analysis.type_path_spans.emplace(std::move(type_paths));
    ++stats.position_indexes;
}
namespace {
// c-raw-mem-ed4: a `Self` / `drop fn` target word and the struct / enum it names.
struct OwnerWord {
    Span span;
    std::string owner;
    bool self = false;
};
std::optional<OwnerWord> owner_word(const Analysis& analysis, size_t offset);
std::string owner_word_note(const OwnerWord& word, const std::string& params);
std::optional<std::pair<Span, std::string>> user_annotation_site(const Analysis& analysis,
                                                                 size_t offset, bool full_span) {
    if (!analysis.program || analysis.program->units.empty()) {
        return std::nullopt;
    }
    const auto scan = [&](const std::vector<UserAnnotation>& list)
        -> std::optional<std::pair<Span, std::string>> {
        for (const auto& ua : list) {
            const Span span = full_span ? ua.span : ua.path_span;
            if (!ua.display_value.empty() && span.start <= offset && offset < span.end) {
                return std::pair{span, ua.display_value};
            }
        }
        return std::nullopt;
    };
    const auto& mod = analysis.program->units[0]->module;
    for (const auto& s : mod.structures) {
        if (auto v = scan(s.user_annotations)) {
            return v;
        }
        for (const auto& f : s.fields) {
            if (auto v = scan(f.user_annotations)) {
                return v;
            }
        }
    }
    for (const auto& e : mod.enumerations) {
        if (auto v = scan(e.user_annotations)) {
            return v;
        }
        for (const auto& var : e.variants) {
            if (auto v = scan(var.user_annotations)) {
                return v;
            }
            for (const auto& f : var.fields) {
                if (auto v = scan(f.user_annotations)) {
                    return v;
                }
            }
        }
    }
    for (const auto& fn : mod.functions) {
        if (auto v = scan(fn.user_annotations)) {
            return v;
        }
    }
    return std::nullopt;
}
std::optional<std::string> user_annotation_value(const Analysis& analysis, size_t offset) {
    if (auto hit = user_annotation_site(analysis, offset, false)) {
        return std::move(hit->second);
    }
    return std::nullopt;
}
} // namespace
// The checker-recorded link under `offset` (the innermost; ties -> the first recorded), else a
// type path resolved by the checker.
std::optional<SymbolReference> Server::resolve_at(Analysis& analysis, size_t offset) {
    index_positions(analysis);
    const SymbolReference* best = nullptr;
    for (const auto i : analysis.reference_spans->containing(offset)) {
        const auto& reference = analysis.index.references[i];
        if (!best ||
            reference.span.end - reference.span.start < best->span.end - best->span.start) {
            best = &reference;
        }
    }
    if (best) {
        return *best;
    }
    if (!analysis.program || analysis.program->units.empty()) {
        return {};
    }
    const auto& text = analysis.source->text;
    for (const auto path : analysis.type_path_spans->containing(offset)) {
        const auto& type_path = analysis.layout.type_paths[path];
        const auto segments = path_spans(text, type_path.start, type_path.end);
        std::string name;
        for (size_t i = 0; i < segments.size(); ++i) {
            name += (i ? "." : "") +
                    text.substr(segments[i].start, segments[i].end - segments[i].start);
            if (offset < segments[i].start || offset > segments[i].end) {
                continue;
            }
            std::optional<SymbolReference> found;
            const auto& unit = *analysis.program->units[0];
            if (i + 1 == segments.size()) {
                found = resolve_type_reference(*analysis.program, 0, name);
            } else if (auto module = unit.imports.find(name); module != unit.imports.end()) {
                found = describe_module(*analysis.program->units.at(module->second));
            }
            if (found) {
                found->file = analysis.source->path;
                found->span = segments[i];
            } else if (name == "Self") {
                break; // the method's owner, below
            }
            return found;
        }
    }
    const auto word = owner_word(analysis, offset);
    if (!word) {
        return {};
    }
    auto found = resolve_type_reference(*analysis.program, 0, word->owner);
    if (found) {
        found->file = analysis.source->path;
        found->span = word->span;
    }
    return found;
}
namespace {
// c-raw-mem-ed4: `Self` inside a method (D482) and the target of `drop fn Holder(..)` (D480)
// name the owning struct / enum; the checker records no link for either spelling.
std::optional<OwnerWord> owner_word(const Analysis& analysis, size_t offset) {
    if (!analysis.program || analysis.program->units.empty()) {
        return std::nullopt;
    }
    const auto& tokens = analysis.layout.tokens;
    const auto at = std::partition_point(
        tokens.begin(), tokens.end(), [&](const Token& token) { return token.span.end < offset; });
    if (at == tokens.end() || at->span.start > offset || at->kind != Token::Word) {
        return std::nullopt;
    }
    OwnerWord word{at->span, "", at->text == "Self"};
    if (word.self) {
        for (const auto& function : analysis.program->units[0]->module.functions) {
            if (function.span.start <= offset && offset < function.span.end) {
                const auto dot = function.name.find('.');
                word.owner = !function.destructor_target.empty() ? function.destructor_target
                             : dot != std::string::npos          ? function.name.substr(0, dot)
                                                                 : std::string();
                break;
            }
        }
    } else if (at - tokens.begin() >= 2 && at[-1].text == "fn" && at[-2].text == "drop") {
        word.owner = at->text;
    }
    if (word.owner.empty()) {
        return std::nullopt;
    }
    return word;
}
// The note for an OwnerWord hover: what `Self` stands for / that the destructor runs per
// instance of a generic struct. `params` = the owner's written `<A, B>` (empty: not generic).
std::string owner_word_note(const OwnerWord& word, const std::string& params) {
    const auto shown = "`" + word.owner + params + "`";
    if (word.self) {
        return "`Self` here is " + shown +
               (params.empty() ? "." : " (the parametric instance of this method).");
    }
    return params.empty()
               ? "Destructor of " + shown + "."
               : "Destructor of generic " + shown + ": runs per instance (each concrete `" +
                     word.owner + "<..>` drops through its own copy).";
}
} // namespace
// D262: `new T`: the cursor on the `new` keyword answers with what the allocation owns.
std::optional<std::pair<Span, std::string>> Server::new_site(Analysis& analysis, size_t offset) {
    // Parser tokens, not a text scan: `new` inside a comment or string is no allocation.
    const auto& tokens = analysis.layout.tokens;
    // The token holding the offset; a token ending exactly there (`take(` before `new`) is only
    // the neighbour, so it counts when no token starts at or after the offset.
    auto at = std::partition_point(tokens.begin(), tokens.end(),
                                   [&](const Token& token) { return token.span.end <= offset; });
    if ((at == tokens.end() || at->span.start > offset) && at != tokens.begin()) {
        --at;
    }
    if (at == tokens.end() || at->kind != Token::Word || at->text != "new" ||
        at->span.start > offset || at->span.end < offset) {
        return std::nullopt;
    }
    const auto start = at->span.start, end = at->span.end;
    // The checker records no link for the type of a `new`: resolve the spelled path from the root.
    std::string name, spelled; // spelled: as written (`mod::T`, c-debt-batch10)
    // Words joined by `::`: step over each `::` to the next word.
    for (++at; at != tokens.end() && at->kind == Token::Word; at += 2) {
        name += at->text;
        spelled += at->text;
        if (at + 1 == tokens.end() || at[1].text != "::") {
            break;
        }
        name += '.';
        spelled += "::";
    }
    if (name.empty() || !analysis.program || analysis.program->units.empty()) {
        return std::nullopt;
    }
    const auto found = resolve_type_reference(*analysis.program, 0, name);
    if (!found) {
        return std::nullopt;
    }
    auto note = new_allocation(analysis, *found, spelled);
    if (note.empty()) {
        return std::nullopt;
    }
    return std::make_pair(Span{start, end}, std::move(note));
}
// R2 literals (no symbol, so no checker link): a char / byte literal answers with its type and
// scalar (`U+0041`), a text literal with `StringView` and its decoded byte length. The token is
// decoded by the lexer's own helpers on a scratch Source, so escapes read exactly as compiled; a
// malformed literal (E0008 / E0007) has no hover beyond its diagnostic.
namespace {
// The checker folds a constant `$"..."` in place to one text literal (D607) keeping the literal's
// span; nullptr when it did not (runtime hole: E0901) or the literal sits inside an outer
// interpolation that folded first (its operands are gone). Iterative: bodies nest deeply.
const Expr* folded_text(const Module& module, Span span) {
    std::vector<const Expr*> exprs;
    std::vector<const Stmt*> stmts;
    for (const auto& function : module.functions) {
        if (function.body) {
            stmts.push_back(function.body.get());
        }
    }
    for (const auto& constant : module.constants) {
        if (constant.expr) {
            exprs.push_back(constant.expr.get());
        }
    }
    for (const auto& global : module.globals) {
        if (global.initializer) {
            exprs.push_back(global.initializer.get());
        }
    }
    while (!exprs.empty() || !stmts.empty()) {
        if (!stmts.empty()) {
            const auto* stmt = stmts.back();
            stmts.pop_back();
            for (const auto* e : {&stmt->expr, &stmt->condition, &stmt->place}) {
                if (*e) {
                    exprs.push_back(e->get());
                }
            }
            for (const auto& child : stmt->statements) {
                if (child) {
                    stmts.push_back(child.get());
                }
            }
            for (const auto* s : {&stmt->body, &stmt->otherwise, &stmt->init, &stmt->increment}) {
                if (*s) {
                    stmts.push_back(s->get());
                }
            }
            continue;
        }
        const auto* e = exprs.back();
        exprs.pop_back();
        // The text segments and joins of one literal all carry its span: the outermost node
        // (seen first) decides; an unfolded join means a runtime hole.
        if (e->span.start == span.start && e->span.end == span.end) {
            if (e->kind == Expr::Integer && e->literal == Expr::Literal::Text) {
                return e;
            }
            if (e->kind == Expr::Binary && e->interpolation) {
                return nullptr;
            }
        }
        for (const auto& arg : e->args) {
            if (arg) {
                exprs.push_back(arg.get());
            }
        }
        for (const auto& arm : e->arms) {
            if (arm && arm->guard) {
                exprs.push_back(arm->guard.get());
            }
            if (arm && arm->expr) {
                exprs.push_back(arm->expr.get());
            }
            if (arm && arm->body) {
                stmts.push_back(arm->body.get());
            }
        }
    }
    return nullptr;
}
// Every checked expression of `module` (bodies, constants, globals, module static_asserts),
// outer before inner. Iterative: bodies nest deeply.
void each_expr(const Module& module, const std::function<void(const Expr&)>& visit) {
    std::vector<const Expr*> exprs;
    std::vector<const Stmt*> stmts;
    for (const auto& function : module.functions) {
        if (function.body) {
            stmts.push_back(function.body.get());
        }
    }
    for (const auto& constant : module.constants) {
        if (constant.expr) {
            exprs.push_back(constant.expr.get());
        }
    }
    for (const auto& global : module.globals) {
        if (global.initializer) {
            exprs.push_back(global.initializer.get());
        }
    }
    for (const auto& assertion : module.static_asserts) {
        if (assertion.expr) {
            exprs.push_back(assertion.expr.get());
        }
    }
    while (!exprs.empty() || !stmts.empty()) {
        if (!stmts.empty()) {
            const auto* stmt = stmts.back();
            stmts.pop_back();
            for (const auto* e : {&stmt->expr, &stmt->condition, &stmt->place}) {
                if (*e) {
                    exprs.push_back(e->get());
                }
            }
            for (const auto& child : stmt->statements) {
                if (child) {
                    stmts.push_back(child.get());
                }
            }
            for (const auto* s : {&stmt->body, &stmt->otherwise, &stmt->init, &stmt->increment}) {
                if (*s) {
                    stmts.push_back(s->get());
                }
            }
            continue;
        }
        const auto* e = exprs.back();
        exprs.pop_back();
        visit(*e);
        for (const auto& arg : e->args) {
            if (arg) {
                exprs.push_back(arg.get());
            }
        }
        for (const auto& arm : e->arms) {
            if (arm && arm->guard) {
                exprs.push_back(arm->guard.get());
            }
            if (arm && arm->expr) {
                exprs.push_back(arm->expr.get());
            }
            if (arm && arm->body) {
                stmts.push_back(arm->body.get());
            }
        }
    }
}
// A folded value as one short quoted line: escapes for quotes / backslashes / controls, cut
// on a UTF-8 boundary past 77 bytes.
std::string quoted_value(const std::string& value) {
    std::string out = "\"";
    size_t i = 0;
    for (; i < value.size() && out.size() < 78; ++i) {
        const auto c = static_cast<unsigned char>(value[i]);
        if (c == '"' || c == '\\') {
            out += '\\';
            out += static_cast<char>(c);
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\r') {
            out += "\\r";
        } else if (c == '\t') {
            out += "\\t";
        } else if (c < 0x20 || c == 0x7f) {
            char hex[16];
            std::snprintf(hex, sizeof hex, "\\u{%X}", static_cast<unsigned>(c));
            out += hex;
        } else {
            out += static_cast<char>(c);
        }
    }
    while (i < value.size() && (static_cast<unsigned char>(value[i]) & 0xc0) == 0x80) {
        out += value[i++]; // finish the scalar the cut stopped inside
    }
    return out + (i < value.size() ? "...\"" : "\"");
}
} // namespace
std::optional<std::pair<Span, std::string>> Server::literal_site(Analysis& analysis,
                                                                 size_t offset) {
    const auto& tokens = analysis.layout.tokens;
    auto found = std::partition_point(tokens.begin(), tokens.end(),
                                      [&](const Token& token) { return token.span.end <= offset; });
    if (found == tokens.end() || found->span.start > offset ||
        (found->kind != Token::Char && found->kind != Token::Text)) {
        return std::nullopt;
    }
    // Inside a `$"` hole (c-lsp-interp): the literal under the cursor in the hole expression,
    // nested `$"` read by span (its token keeps only the opener, r2-7-end); hole code that is
    // no literal and no symbol has no hover. The braces belong to the outer literal.
    Token chosen = *found;
    if (chosen.kind == Token::Text && chosen.text.starts_with('$')) {
        Source scan;
        scan.text = analysis.source->text;
        try {
            for (;;) {
                const auto holes = interpolation_holes(scan, chosen.span.start);
                const auto hole = std::find_if(holes.begin(), holes.end(), [&](const auto& h) {
                    return h.open < offset && offset < h.close;
                });
                if (hole == holes.end()) {
                    break;
                }
                const auto inner = lex_interpolation_hole(scan, hole->open + 1, hole->split);
                const auto part = std::find_if(inner.begin(), inner.end(), [&](const Token& t) {
                    return t.kind != Token::End && t.span.start <= offset && offset < t.span.end;
                });
                if (part == inner.end() ||
                    (part->kind != Token::Text && part->kind != Token::Char)) {
                    return std::nullopt;
                }
                chosen =
                    Token{scan.text.substr(part->span.start, part->span.end - part->span.start),
                          part->span, part->kind};
                if (!chosen.text.starts_with('$')) {
                    break;
                }
            }
        } catch (...) {
            return std::nullopt;
        }
    }
    const Token* at = &chosen;
    Source scratch;
    scratch.text = at->text;
    std::string code, note;
    try {
        if (at->kind == Token::Char) {
            size_t cursor = 0;
            const auto scalar = scan_char_literal(scratch, cursor);
            char hex[16];
            if (at->text.front() == 'b') {
                std::snprintf(hex, sizeof hex, "0x%02X", static_cast<unsigned>(scalar));
                code = at->text + ": u8";
                note = "Byte value " + std::to_string(scalar) + " (" + hex + ").";
            } else {
                std::snprintf(hex, sizeof hex, "U+%04X", static_cast<unsigned>(scalar));
                code = at->text + ": char";
                note = std::string("Unicode scalar ") + hex + " (" + std::to_string(scalar) + ").";
            }
        } else {
            // `$"` / `$"""` interpolated text: decode_text does not read holes, so no byte
            // count; constant holes fold to one static literal (D607), runtime ones are E0901.
            const bool interpolated = at->text.front() == '$';
            // R6a.9g: `b"..."` byte strings hover as `Slice<u8>` with their byte count.
            const bool byte_string = at->text.starts_with("b\"");
            const size_t prefix = interpolated || byte_string ? 1 : 0;
            const Token whole{at->text, {0, at->text.size()}, Token::Text};
            const auto bytes = interpolated  ? std::string()
                               : byte_string ? decode_byte_text(scratch, whole)
                                             : decode_text(scratch, whole);
            // Long literals are cut (on a UTF-8 boundary, never inside an escape such as
            // `\u{1F600}`) so the hover stays one short line.
            // Raw `"""` text (D561) has no escapes: a `\` there is one plain byte
            // (c-debt-batch2).
            const bool raw = at->text.compare(prefix, 3, "\"\"\"") == 0;
            size_t cut = at->text.size();
            if (cut > 80) {
                cut = 77;
                while (cut > 0 && (static_cast<unsigned char>(at->text[cut]) & 0xc0) == 0x80) {
                    --cut;
                }
                for (size_t i = 0; i < cut && !raw; ++i) {
                    if (at->text[i] != '\\') {
                        continue;
                    }
                    size_t end = i + 2; // `\n`, `\\`, `\"` ...
                    if (i + 1 < at->text.size() && at->text[i + 1] == 'x') {
                        end = i + 4; // `\xNN`
                    }
                    if (i + 1 < at->text.size() && at->text[i + 1] == 'u') {
                        const auto close = at->text.find('}', i);
                        end = close == std::string::npos ? at->text.size() : close + 1;
                    }
                    if (end > cut) {
                        cut = i;
                        break;
                    }
                    i = end - 1;
                }
            }
            // Raw `"""` text (D561): its opening run + first line, so a multi-line literal
            // stays one short line too.
            if (raw) {
                const auto run = std::min(at->text.find_first_not_of('"', prefix) - prefix,
                                          (at->text.size() - prefix) / 2);
                const auto newline = at->text.find('\n');
                cut = std::min({cut, newline == std::string::npos ? at->text.size() : newline});
                while (cut > 0 && (at->text[cut - 1] == '\r' || at->text[cut - 1] == ' ')) {
                    --cut;
                }
                code = cut < at->text.size()
                           ? at->text.substr(0, cut) + "..." + std::string(run, '"')
                           : at->text;
            } else {
                code = cut < at->text.size() ? at->text.substr(0, cut) + "...\"" : at->text;
            }
            code += byte_string ? ": Slice<u8>" : ": StringView";
            const Expr* folded =
                interpolated && analysis.program && !analysis.program->units.empty()
                    ? folded_text(analysis.program->units[0]->module, at->span)
                    : nullptr;
            if (folded) {
                // In a code block: the value may hold backticks (a fence closes only at a line
                // start, and the quoted line starts with `"`).
                note = std::string("Interpolated text") + (raw ? " (raw)" : "") +
                       ", folded: byte_len " + std::to_string(folded->text.size()) +
                       " (UTF-8, static).\n\n```crux\n" + quoted_value(folded->text) + "\n```";
            } else if (interpolated) {
                note = std::string("Interpolated text") + (raw ? " (raw)" : "") +
                       ": constant holes fold to one static literal; runtime holes need a handler "
                       "target such as "
                       "`buf.try_write`.";
            } else if (byte_string) {
                note = "len " + std::to_string(bytes.size()) + " (bytes, static).";
            } else {
                note = "byte_len " + std::to_string(bytes.size()) +
                       (raw ? " (UTF-8, static, raw)." : " (UTF-8, static).");
            }
        }
    } catch (...) {
        return std::nullopt;
    }
    return std::make_pair(at->span, "```crux\n" + code + "\n```\n\n" + note);
}
namespace {
// End of the declaration whose generic parameters start at `from`: the `}` closing its first
// `{` (struct / enum, `braced`) or its first `;` outside brackets (alias). 0 = not found
// (recovered source): the parameters then stay unchecked for hover / tokens.
size_t declaration_end(const std::vector<Token>& tokens, size_t from, bool braced) {
    auto at = std::lower_bound(tokens.begin(), tokens.end(), from,
                               [](const Token& t, size_t offset) { return t.span.start < offset; });
    int depth = 0;
    for (; at != tokens.end() && at->kind != Token::End; ++at) {
        if (at->kind != Token::Symbol) {
            continue;
        }
        const auto& s = at->text;
        if (s == "{" || s == "(" || s == "[") {
            ++depth;
        } else if (s == "}" || s == ")" || s == "]") {
            if (--depth <= 0 && braced && s == "}") {
                return at->span.end;
            }
        } else if (!braced && s == ";" && depth == 0) {
            return at->span.end;
        }
    }
    return 0;
}
} // namespace
std::vector<GenericSite> generic_sites(const Module& module, const std::vector<Token>& tokens) {
    std::vector<GenericSite> sites;
    const auto add = [&](const std::vector<GenericParam>& params, std::string_view owner,
                         size_t scope_end, bool const_checked = false) {
        for (const auto& param : params) {
            sites.push_back({&param, owner, scope_end, const_checked});
        }
    };
    // The real end, found once per declaration, so hovers past it prune the site (no rescan).
    const auto end_of = [&](const std::vector<GenericParam>& params, bool braced) {
        return params.empty() ? 0 : declaration_end(tokens, params.back().span.end, braced);
    };
    for (const auto& function : module.functions) {
        add(function.generics, function.name, function.body ? function.body->span.end : 0, true);
    }
    for (const auto& structure : module.structures) {
        if (!structure.instance_of) {
            add(structure.generics, structure.name, end_of(structure.generics, true), true);
        }
    }
    for (const auto& enumeration : module.enumerations) {
        if (!enumeration.instance_of) {
            add(enumeration.generics, enumeration.name, end_of(enumeration.generics, true), true);
        }
    }
    // Generic aliases are checked (c5 slice 2, D474): the uses run to the alias's `;`.
    for (const auto& alias : module.aliases) {
        add(alias.generics, alias.name, end_of(alias.generics, false));
    }
    return sites;
}
// Word tokens spelling the parameter after its declaration and up to the fn body's end, not
// after a `.` (a member of that name). Shadowing is impossible: a local cannot be named like
// a type parameter in type position, and value names are lowercase by convention only, so a
// value named `T` would also match (rare; accepted).
std::vector<Span> generic_uses(const std::vector<Token>& tokens, const GenericSite& site) {
    std::vector<Span> uses;
    const auto& param = *site.param;
    if (site.scope_end == 0 || (param.const_type && !site.const_checked)) {
        return uses;
    }
    auto at = std::lower_bound(tokens.begin(), tokens.end(), param.span.end,
                               [](const Token& t, size_t offset) { return t.span.start < offset; });
    for (; at != tokens.end() && at->span.end <= site.scope_end; ++at) {
        if (at->kind == Token::Word && at->text == param.name &&
            (at == tokens.begin() || std::prev(at)->text != ".")) {
            uses.push_back(at->span);
        }
    }
    return uses;
}
namespace {
// A generic struct / enum name written with arguments (`Pair<u8, u64>`, c5 D471): the
// instance's text (args as written, `, `-joined) and its layout when the checker made it. The
// instance is found by its key suffix `<args>` among the instances of the hovered template;
// args naming a nominal type are written unqualified but keyed qualified, so both sides are
// compared with module prefixes dropped (c-fmt-generics2).
struct InstanceHover {
    std::string text, facts;
};
std::optional<InstanceHover> instance_hover(const Analysis& analysis, size_t offset,
                                            const SymbolReference& found) {
    if ((found.kind != SymbolReference::Structure && found.kind != SymbolReference::Enumeration) ||
        !analysis.program) {
        return std::nullopt;
    }
    const auto& tokens = analysis.layout.tokens;
    auto at = std::partition_point(tokens.begin(), tokens.end(),
                                   [&](const Token& t) { return t.span.end <= offset; });
    if (at == tokens.end() || at->kind != Token::Word || at + 1 == tokens.end() ||
        at[1].text != "<") {
        return std::nullopt;
    }
    std::string args;
    int depth = 0;
    for (auto t = at + 1; t != tokens.end() && t->kind != Token::End; ++t) {
        const int closes = t->text == ">" ? 1 : t->text == ">>" ? 2 : 0;
        if (t->text == "<") {
            if (depth++ == 0) {
                continue;
            }
        } else if (closes) {
            depth -= closes;
            if (depth < 0) {
                return std::nullopt;
            }
            if (depth == 0) {
                args += std::string(static_cast<size_t>(closes - 1), '>');
                break;
            }
        } else if (t->text == ";" || t->text == "{" || t->text == "(") {
            return std::nullopt; // a comparison, not type arguments
        }
        args += t->text == "," ? ", " : t->text;
    }
    if (depth != 0 || args.empty()) {
        return std::nullopt;
    }
    InstanceHover out{at->text + "<" + args + ">", {}};
    if (at != tokens.begin() &&
        (at[-1].text == "struct" || at[-1].text == "enum" || at[-1].text == "union")) {
        return out; // the template's own header `struct Pair<A, B>`: no instance
    }
    // Nominal args are keyed qualified (`main.Pair<main.Opt<u8>, u32>`) but written bare or as
    // `dep::Opt`: qualify the written args the way the checker keys them (current module's
    // nominal -> `main.Opt`, imported symbol / `alias::Name` -> its unit's module), so `a.Opt`
    // and `b.Opt` instances stay distinct (c-generic-methods; was prefixes dropped both sides).
    const auto& program = *analysis.program;
    const auto& unit = *program.units[0];
    const auto module_of = [&](size_t index) -> const std::string* {
        return index < program.units.size() ? &program.units[index]->module.name : nullptr;
    };
    const auto local_nominal = [&](std::string_view name) {
        const auto named = [&](const auto& d) { return d.name == name && !d.instance_of; };
        return std::ranges::any_of(unit.module.structures, named) ||
               std::ranges::any_of(unit.module.enumerations, named);
    };
    const auto qualified = [&](std::string_view text) {
        std::string out;
        const auto word_char = [](char c) {
            return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
        };
        for (size_t i = 0; i < text.size();) {
            if (!word_char(text[i])) {
                out += text[i++];
                continue;
            }
            size_t end = i;
            while (end < text.size() && word_char(text[end])) {
                ++end;
            }
            const std::string word(text.substr(i, end - i));
            if (text.substr(end, 2) == "::") { // `dep::Opt`: the import alias's module
                const auto alias = unit.imports.find(word);
                const auto* name = alias != unit.imports.end() ? module_of(alias->second) : nullptr;
                out += (name ? *name : word) + ".";
                i = end + 2;
                continue;
            }
            const bool member = !out.empty() && out.back() == '.';
            if (const auto symbol = unit.imported_symbols.find(word);
                !member && symbol != unit.imported_symbols.end() &&
                (symbol->second.kind == Unit::ImportedSymbol::Structure ||
                 symbol->second.kind == Unit::ImportedSymbol::Enumeration)) {
                const auto* name = module_of(symbol->second.unit);
                out += (name ? *name + "." : std::string()) + symbol->second.name;
            } else if (!member && local_nominal(word)) {
                out += unit.module.name + "." + word;
            } else {
                out += word;
            }
            i = end;
        }
        return out;
    };
    const auto suffix = qualified("<" + args + ">");
    const auto matches = [&](const std::string& key, Span template_span) {
        const auto open = key.find('<');
        return template_span.start <= found.declaration.start &&
               found.declaration.end <= template_span.end && open != std::string::npos &&
               open > 0 && std::string_view(key).substr(open) == suffix;
    };
    std::optional<std::string> key;
    if (found.kind == SymbolReference::Structure && program.structures) {
        for (const auto& [name, structure] : *program.structures) {
            if (structure->instance_of && matches(name, structure->instance_of->span)) {
                key = name;
                break;
            }
        }
    } else if (program.enumerations) {
        for (const auto& [name, enumeration] : *program.enumerations) {
            if (enumeration->instance_of && matches(name, enumeration->instance_of->span)) {
                key = name;
                break;
            }
        }
    }
    if (key && program.nominal_layouts) {
        if (const auto layout = program.nominal_layouts->find(*key);
            layout != program.nominal_layouts->end()) {
            out.facts = "Instance `" + out.text + "`: size " + std::to_string(layout->second.size) +
                        ", align " + std::to_string(layout->second.align) + " (" + analysis.target +
                        ")";
        }
    }
    if (out.facts.empty()) {
        out.facts = "Instance `" + out.text + "`.";
    }
    return out;
}
// The generic parameter under `offset`: its declaration or a use (`at`), or the `Name` of a use
// `T.Name` (c-fmt-generics2: `projection` = that word's span, `at` = the `T`).
struct GenericHit {
    GenericSite site;
    const Unit* unit; // declares site.param
    Span at;
    std::optional<Span> projection;
};
std::optional<GenericHit> generic_at(const Analysis& analysis, size_t offset) {
    if (!analysis.program || analysis.program->units.empty()) {
        return std::nullopt;
    }
    const auto& tokens = analysis.layout.tokens;
    const auto inside = [&](Span span) { return span.start <= offset && offset < span.end; };
    const auto& unit = *analysis.program->units[0];
    for (const auto& site : generic_sites(unit.module, tokens)) {
        const auto& param = *site.param;
        if (inside(param.span)) {
            return GenericHit{site, &unit, param.span, std::nullopt};
        }
        if (offset < param.span.end || offset >= site.scope_end) {
            continue;
        }
        for (const auto& use : generic_uses(tokens, site)) {
            if (inside(use)) {
                return GenericHit{site, &unit, use, std::nullopt};
            }
            auto next = std::partition_point(tokens.begin(), tokens.end(), [&](const Token& t) {
                return t.span.start < use.end;
            });
            if (next != tokens.end() && next->text == "." && next + 1 != tokens.end() &&
                next[1].kind == Token::Word && inside(next[1].span)) {
                return GenericHit{site, &unit, use, next[1].span};
            }
        }
    }
    return std::nullopt;
}
// The bound interface of `param` declaring associated type `name`, that `type Name;`
// declaration and the file declaring it; interface null = no bound declares it. This module
// first (bare `Show`), then imported units (`shapes::Show`) (c-static-assert-ed; was units[0]
// only).
struct BoundHit {
    const Interface* interface = nullptr;
    const AssociatedType* type = nullptr;
    std::string file;
};
// The interface a bound / impl path names from `unit`, as the checker resolves it (shared
// exact_unit, c-static-assert-ed3: was a copy): the parser stores `a::b::Show` as `a.b.Show`;
// the prefix is this module's logical name, an import alias or an import path; a bare name =
// this module's. Interfaces are not importable by symbol (E0110), so no imported_symbol step.
std::pair<const Interface*, const Unit*> interface_named(const Program& program, const Unit& unit,
                                                         const std::string& path) {
    const Unit* home = &unit;
    std::string name = path;
    if (const auto dot = path.rfind('.'); dot != std::string::npos) {
        name = path.substr(dot + 1);
        home = exact_unit(program, unit, path.substr(0, dot));
        if (!home) {
            return {nullptr, nullptr};
        }
    }
    for (const auto& interface : home->module.interfaces) {
        if (interface.name == name) {
            return {&interface, home};
        }
    }
    return {nullptr, nullptr};
}
// `declaring` = the unit whose source declares `param` (c-static-assert-ed2 nit: was units[0]).
BoundHit bound_declaring(const Program& program, const Unit& declaring, const GenericParam& param,
                         std::string_view name) {
    for (const auto& bound : param.bounds) {
        const auto [interface, home] = interface_named(program, declaring, bound);
        if (!interface) {
            continue;
        }
        for (const auto& type : interface->types) {
            if (type.name == name) {
                return {interface, &type, home->source->path};
            }
        }
    }
    return {};
}
// IS1 C3: the bytes of the word `name` that follows `keyword` from `from` in `text` (an
// interface's name after `interface`), or an empty span.
Span word_after(const std::string& text, size_t from, std::string_view keyword,
                std::string_view name) {
    const auto word = [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
    };
    for (auto at = text.find(keyword, from); at != std::string::npos;
         at = text.find(keyword, at + 1)) {
        if ((at > 0 && word(text[at - 1])) ||
            word(text[std::min(at + keyword.size(), text.size() - 1)])) {
            continue;
        }
        auto start = at + keyword.size();
        while (start < text.size() && !word(text[start])) {
            ++start;
        }
        if (text.compare(start, name.size(), name) == 0) {
            return {start, start + name.size()};
        }
        return {};
    }
    return {};
}
// The unit whose module holds `interface` (pointer into its interfaces), or null.
const Unit* unit_declaring(const Program& program, const Interface* interface) {
    for (const auto& unit : program.units) {
        const auto& all = unit->module.interfaces;
        if (!all.empty() && &all.front() <= interface && interface <= &all.back()) {
            return unit.get();
        }
    }
    return nullptr;
}
// IS1 C3: `type T.I<A>.Name = X;` -> the `Name` bytes (the word before the first `=`).
Span associated_name_span(const std::string& text, const AssociatedDefinition& definition) {
    const auto end = std::min(definition.span.end, text.size());
    const auto equals = text.find('=', definition.span.start);
    if (equals == std::string::npos || equals >= end) {
        return {};
    }
    auto stop = equals;
    while (stop > definition.span.start &&
           std::isspace(static_cast<unsigned char>(text[stop - 1]))) {
        --stop;
    }
    return {stop - std::min(stop, definition.name.size()), stop};
}
// The interface an associated definition belongs to: its qualifier, else the one conformance
// of its owner in `unit` whose interface declares the name (the checker's short-form rule).
const Interface* associated_interface(const Program& program, const Unit& unit,
                                      const AssociatedDefinition& definition) {
    if (definition.interface) {
        return interface_named(program, unit, definition.interface->name).first;
    }
    const std::string owner = definition.owner.name;
    for (const auto& c : unit.module.conformances) {
        if (std::string(c.target.name) != owner) {
            continue;
        }
        const auto* interface = interface_named(program, unit, c.interface_type.name).first;
        if (interface &&
            std::any_of(interface->types.begin(), interface->types.end(),
                        [&](const AssociatedType& t) { return t.name == definition.name; })) {
            return interface;
        }
    }
    return nullptr;
}
// The `fn T.m` methods meeting requirement `requirement` of `owner` in every unit: statement
// (`u32 impl I;`, D715) methods through Function::conformance_statement,
// list conformances (`struct S impl I`) through Program::conformance_methods (IS1 C3).
std::vector<Location> requirement_methods(const Program& program, const Interface& owner,
                                          const Function& requirement) {
    std::vector<Location> out;
    std::set<std::pair<std::string, size_t>> seen;
    const auto add = [&](const Unit& unit, const Function& function) {
        const auto described = describe(unit, function);
        if (!seen.emplace(described.target, described.declaration.start).second) {
            return;
        }
        Location where;
        where.file = described.target;
        where.bytes = described.declaration;
        out.push_back(std::move(where));
    };
    const auto suffix = "." + requirement.name;
    for (const auto& unit : program.units) {
        for (const auto& function : unit->module.functions) {
            if (!function.conformance_statement || !function.name.ends_with(suffix) ||
                *function.conformance_statement >= unit->module.statement_records.size()) {
                continue;
            }
            const auto& record = unit->module.statement_records[*function.conformance_statement];
            if (interface_named(program, *unit, record.interface_type.name).first == &owner) {
                add(*unit, function);
            }
        }
    }
    for (const auto& [key, value] : program.conformance_methods) {
        if (std::get<0>(key) != &owner || std::get<3>(key) != requirement.name || !value.first) {
            continue;
        }
        for (const auto& unit : program.units) {
            const auto& functions = unit->module.functions;
            if (!functions.empty() && value.first >= &functions.front() &&
                value.first <= &functions.back()) {
                add(*unit, *value.first);
                break;
            }
        }
    }
    return out;
}
// IS1 C3: the requirement(s) `function` meets, as `Drawable.draw` texts: a list conformance's
// method (Program::conformance_methods) or a statement method.
std::vector<std::string> satisfied_requirements(const Program& program, const Unit& unit,
                                                const Function& function) {
    std::vector<std::string> out;
    if (function.conformance_statement &&
        *function.conformance_statement < unit.module.statement_records.size()) {
        const auto& record = unit.module.statement_records[*function.conformance_statement];
        if (const auto* interface =
                interface_named(program, unit, record.interface_type.name).first) {
            out.push_back(interface->name + "." +
                          function.name.substr(function.name.rfind('.') + 1));
        }
    }
    for (const auto& [key, value] : program.conformance_methods) {
        if (value.first == &function && std::get<0>(key)) {
            auto text = std::get<0>(key)->name + "." + std::get<3>(key);
            if (std::find(out.begin(), out.end(), text) == out.end()) {
                out.push_back(std::move(text));
            }
        }
    }
    return out;
}
// IS1 C3 sites with no SymbolReference: a conformance list item / statement interface
// (`struct S impl Drawable`, `u32 impl Hash;`), the name of `type T[.I<A>].Name = X;` and an
// interface requirement's name. `targets` = what go-to-definition offers (declaration first).
struct ConformanceSite {
    Span at;
    std::string note;
    std::vector<Location> targets;
    bool requirement = false; // targets = the requirement, then every method meeting it
};
std::string interface_summary(const Interface& interface) {
    // R5.7b (D840): an `unsafe interface` says so (implementing it is the unsafe act).
    std::string text = std::string("```crux\n") + (interface.unsafe_interface ? "unsafe " : "") +
                       "interface " + interface.name + "\n```";
    std::string needs;
    for (const auto& type : interface.types) {
        needs += (needs.empty() ? "" : ", ") + std::string("`type ") + type.name + "`";
    }
    for (const auto& requirement : interface.requirements) {
        needs += (needs.empty() ? "" : ", ") + std::string("`fn ") + requirement.name + "`";
    }
    return needs.empty() ? text : text + "\n\nRequires " + needs + ".";
}
std::optional<ConformanceSite> conformance_site(const Analysis& analysis, size_t offset) {
    if (!analysis.program || analysis.program->units.empty()) {
        return std::nullopt;
    }
    const auto& program = *analysis.program;
    const auto& unit = *program.units[0];
    const auto& text = analysis.source->text;
    const auto contains = [&](Span span) { return span.start <= offset && offset < span.end; };
    const auto interface_location = [&](const Interface& interface, const Unit& home) {
        Location where;
        where.file = home.source->path;
        where.bytes =
            word_after(home.source->text, interface.span.start, "interface", interface.name);
        if (where.bytes.end == 0) {
            where.bytes = interface.span;
        }
        return where;
    };
    for (const auto& c : unit.module.conformances) {
        // The interface path only (is1-c3 review): a type argument (`T` in `impl Into<T>`)
        // is the generic site's / a type reference's, not the interface's.
        Span path = c.interface_span;
        if (const auto open = text.find('<', path.start);
            open != std::string::npos && open < path.end) {
            path.end = open;
        }
        if (!contains(path)) {
            continue;
        }
        const auto [interface, home] = interface_named(program, unit, c.interface_type.name);
        if (!interface) {
            return std::nullopt;
        }
        ConformanceSite site{path, interface_summary(*interface), {}};
        site.note += "\n\n`" + display_type(c.target) + "` conforms to `" +
                     display_type(c.interface_type) + "`" +
                     (c.statement ? " (statement)." : " (declaration list).");
        site.targets.push_back(interface_location(*interface, *home));
        return site;
    }
    for (const auto& definition : unit.module.associated_definitions) {
        const auto name = associated_name_span(text, definition);
        if (!contains(name)) {
            continue;
        }
        const auto* interface = associated_interface(program, unit, definition);
        const auto resolved = definition.resolved ? definition.resolved : definition.type;
        // The head as spelled (is1-c3 review): `Holder.Item`, `u32.Show.Item`, not the
        // internal `main.Holder` nor a dropped `.I<A>` qualifier.
        std::string head = definition.name;
        if (const auto keyword = text.find("type", definition.span.start);
            keyword != std::string::npos && keyword + 4 < name.start) {
            auto from = keyword + 4;
            while (from < name.start && std::isspace(static_cast<unsigned char>(text[from]))) {
                ++from;
            }
            head = text.substr(from, name.end - from);
        }
        ConformanceSite site{
            name, "```crux\ntype " + head + " = " + display_type(*resolved) + "\n```", {}};
        if (!interface) {
            site.note += "\n\nNo conformance of `" + display_type(definition.owner) +
                         "` declares `" + definition.name + "`.";
            return site;
        }
        site.note += "\n\nAssociated type `" + definition.name + "` of `" +
                     display_type(definition.owner) + "` for `" + interface->name + "`.";
        const auto* home = unit_declaring(program, interface);
        for (const auto& type : interface->types) {
            if (type.name == definition.name && home) {
                Location where;
                where.file = home->source->path;
                where.bytes = type.span;
                site.targets.push_back(std::move(where));
            }
        }
        return site;
    }
    for (const auto& interface : unit.module.interfaces) {
        for (const auto& requirement : interface.requirements) {
            const auto at = describe(unit, requirement).declaration;
            if (!contains(at)) {
                continue;
            }
            const auto methods = requirement_methods(program, interface, requirement);
            ConformanceSite site{at,
                                 "```crux\n" + interface.name + "." + requirement.name +
                                     "\n```\n\nRequirement `" + requirement.name +
                                     "` of interface `" + interface.name + "`, met by " +
                                     std::to_string(methods.size()) +
                                     (methods.size() == 1 ? " method." : " methods."),
                                 {}};
            Location self;
            self.file = unit.source->path;
            self.bytes = at;
            site.targets.push_back(std::move(self));
            site.targets.insert(site.targets.end(), methods.begin(), methods.end());
            site.requirement = true;
            return site;
        }
    }
    return std::nullopt;
}
// `T.Name` hover (c-fmt-generics2): the projection, the bound interface declaring `Name` and,
// per conformance to it in this module, the type the checker resolved `Name` to. A name no bound
// declares (a typo `T.Itme`, a method) says so instead (c-generic-methods).
std::string projection_hover(const Program& program, const Unit& declaring,
                             const GenericParam& param, std::string_view owner,
                             const std::string& name) {
    const std::string code = "```crux\n" + param.name + "." + name + "\n```\n\n";
    const auto bound = bound_declaring(program, declaring, param, name).interface;
    if (!bound) {
        return code + "Unknown associated type `" + name + "`: no bound of type parameter `" +
               param.name + "` of `" + std::string(owner) + "` declares it" +
               (param.bounds.empty() ? " (no bound)." : ".");
    }
    std::string text = code + "Associated type `" + name + "` of type parameter `" + param.name +
                       "` of `" + std::string(owner) + "`, declared by bound `" + bound->name +
                       "`.";
    std::string instances;
    for (const auto& unit : program.units) {
        for (const auto& record : unit->module.statement_records) {
            // Same interface, not just the same last name (c-static-assert-ed review nit).
            if (interface_named(program, *unit, record.interface_type.name).first != bound) {
                continue;
            }
            for (const auto& type : record.types) {
                const auto& resolved = type.resolved ? type.resolved : type.type;
                if (type.name == name && resolved) {
                    instances += "\n- `" + display_type(record.target) + "`: `" +
                                 display_type(*resolved) + "`";
                }
            }
        }
    }
    // IS1 C3: list conformances' `type T.Name = X;` (statement ones are conformance types above).
    for (const auto& unit : program.units) {
        for (const auto& definition : unit->module.associated_definitions) {
            if (definition.statement || definition.name != name ||
                associated_interface(program, *unit, definition) != bound) {
                continue;
            }
            const auto& resolved = definition.resolved ? definition.resolved : definition.type;
            instances +=
                "\n- `" + display_type(definition.owner) + "`: `" + display_type(*resolved) + "`";
        }
    }
    return instances.empty() ? text : text + "\n\nPer conformance:" + instances;
}
} // namespace
// A generic parameter's name (D559): `T: Hash + Eq` / `const N: usize` and its status; a use
// inside its fn hovers the same (D468); `T.Name` hovers the projection (c-fmt-generics2).
std::optional<std::pair<Span, std::string>> Server::generic_site(Analysis& analysis,
                                                                 size_t offset) {
    const auto hit = generic_at(analysis, offset);
    if (!hit) {
        return std::nullopt;
    }
    const auto& site = hit->site;
    const auto& param = *site.param;
    const Span at = hit->at;
    if (hit->projection) {
        const auto& source = analysis.source->text;
        const auto name =
            source.substr(hit->projection->start, hit->projection->end - hit->projection->start);
        return std::make_pair(
            *hit->projection,
            projection_hover(*analysis.program, *hit->unit, param, site.owner, std::string(name)));
    }
    {
        std::string code;
        if (param.const_type) {
            code = "const " + param.name + ": " + display_type(*param.const_type);
        } else {
            code = (param.linear ? "linear " : "") + param.name; // D-C216 prefix
            for (size_t i = 0; i < param.bounds.size(); ++i) {
                code += (i ? " + " : ": ") + param.bounds[i];
            }
        }
        const bool checked = site.scope_end != 0 && (!param.const_type || site.const_checked);
        return std::make_pair(at, "```crux\n" + code + "\n```\n\n" +
                                      (param.const_type ? "Const parameter" : "Type parameter") +
                                      " of `" + std::string(site.owner) +
                                      (checked ? "`." : "`. Not checked yet (E0901)."));
    }
}
namespace {
// The text between `<` at `open` and its matching `>` split at top-level commas (`u8, u64` ->
// {"u8", "u64"}); empty when unbalanced.
std::vector<std::string> split_type_args(std::string_view text, size_t open) {
    std::vector<std::string> args;
    std::string current;
    int depth = 0;
    for (size_t i = open; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '<' && depth++ == 0) {
            continue;
        }
        if (c == '>' && --depth == 0) {
            args.push_back(current);
            return args;
        }
        if (c == ',' && depth == 1) {
            args.push_back(current);
            current.clear();
            continue;
        }
        if (!(c == ' ' && current.empty())) {
            current += c;
        }
    }
    return {};
}
// `p.swap(..)` / `Pair<u8, u64>.make(..)` on a method of a generic struct (c5 slice 3, D476):
// the signature with the receiver instance's args substituted for the template's params, as
// `Pair<u8, u64>.swap(self: main::Pair<u8, u64>, x: u64): ...` (c-generic-methods). The args
// come from the written `<..>` before `.m` or from the receiver local's / field's type.
template <typename Resolve>
std::optional<std::string> method_instance_note(const Analysis& analysis,
                                                const SymbolReference& found, Resolve&& resolve) {
    if ((found.kind != SymbolReference::Function && found.kind != SymbolReference::Method) ||
        !analysis.program) {
        return std::nullopt;
    }
    const auto line = found.detail.substr(found.detail.rfind('\n') + 1);
    if (!line.starts_with("fn ")) {
        return std::nullopt;
    }
    // `fn Pair.map<U>(..)` -> `Pair.map` (the method's own generic list is no part of the name).
    auto name = line.substr(3, line.find('(') - 3);
    name = name.substr(0, name.find('<'));
    const Function* method = nullptr;
    for (const auto& unit : analysis.program->units) {
        if (unit->source->path != found.target) {
            continue;
        }
        for (const auto& function : unit->module.functions) {
            if (function.owner_generics > 0 && function.name == name &&
                function.span.start <= found.declaration.start &&
                found.declaration.end <= function.span.end) {
                method = &function;
            }
        }
    }
    if (!method || method->generics.size() < method->owner_generics) {
        return std::nullopt;
    }
    const auto& tokens = analysis.layout.tokens;
    auto at = std::partition_point(tokens.begin(), tokens.end(),
                                   [&](const Token& t) { return t.span.end <= found.span.start; });
    if (at == tokens.end() || at - tokens.begin() < 2 || at[-1].text != ".") {
        return std::nullopt;
    }
    const auto& text = analysis.source->text;
    std::vector<std::string> args;
    if (at[-2].text == ">" || at[-2].text == ">>") {
        int depth = 0; // walk back to the `<` matching the `>` before `.m`
        for (auto t = at - 2;; --t) {
            depth += t->text == ">" ? 1 : t->text == ">>" ? 2 : t->text == "<" ? -1 : 0;
            if (depth == 0) {
                args = split_type_args(text, t->span.start);
                break;
            }
            if (t == tokens.begin() || t->text == ";" || t->text == "{") {
                return std::nullopt;
            }
        }
    } else if (at[-2].kind == Token::Word) {
        const auto receiver = resolve(at[-2].span.start);
        if (!receiver || (receiver->kind != SymbolReference::Local &&
                          receiver->kind != SymbolReference::Field)) {
            return std::nullopt;
        }
        const auto type_line = receiver->detail.substr(receiver->detail.rfind('\n') + 1);
        const auto colon = type_line.find(": ");
        const auto open = colon == std::string::npos ? colon : type_line.find('<', colon);
        if (open != std::string::npos) {
            args = split_type_args(type_line, open);
        }
    }
    if (args.size() != method->owner_generics) {
        return std::nullopt;
    }
    const auto is_word = [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
    };
    std::string signature;
    const auto rest = line.substr(line.find('('));
    for (size_t i = 0; i < rest.size();) {
        if (!is_word(rest[i])) {
            signature += rest[i++];
            continue;
        }
        size_t end = i;
        while (end < rest.size() && is_word(rest[end])) {
            ++end;
        }
        const auto word = rest.substr(i, end - i);
        const bool member = i > 0 && (rest[i - 1] == '.' || rest[i - 1] == ':');
        std::string replaced = word;
        for (size_t g = 0; g < method->owner_generics && !member; ++g) {
            if (method->generics[g].name == word) {
                replaced = args[g];
            }
        }
        signature += replaced;
        i = end;
    }
    const auto dot = name.rfind('.');
    std::string owner = name.substr(0, dot) + "<";
    for (size_t g = 0; g < args.size(); ++g) {
        owner += (g ? ", " : "") + args[g];
    }
    return "At this call: `" + owner + ">" + name.substr(dot) + signature + "`";
}
} // namespace
// c-static-assert-ed3: `memory::size_of<T>()` / `align_of<T>()` / `offset_of<T>(.f)` hover the
// usize the checker folded for the current target (one layout walker, D666); `static_assert`
// hovers that its condition held (a failing one shows its E0835 diagnostic instead).
std::optional<std::pair<Span, std::string>> Server::layout_site(Analysis& analysis, size_t offset) {
    if (!analysis.program || analysis.program->units.empty()) {
        return std::nullopt;
    }
    const auto& tokens = analysis.layout.tokens;
    const auto at = std::partition_point(
        tokens.begin(), tokens.end(), [&](const Token& token) { return token.span.end <= offset; });
    if (at == tokens.end() || at->span.start > offset || at->kind != Token::Word) {
        return std::nullopt;
    }
    const auto& word = at->text;
    const bool assertion = word == "static_assert";
    if (!assertion && word != "size_of" && word != "align_of" && word != "offset_of") {
        return std::nullopt;
    }
    const Expr* best = nullptr;
    each_expr(analysis.program->units[0]->module, [&](const Expr& e) {
        if (e.span.start > at->span.start || e.span.end < at->span.end ||
            (best && best->span.end - best->span.start <= e.span.end - e.span.start)) {
            return;
        }
        // The checker tags each folded query (layout_query): offset_of becomes an Integer
        // (args gone); size_of / align_of stay a PointerMethod (a generic `T` is answered per
        // instance, no constant); a held assertion = `true`.
        const bool match = assertion ? e.kind == Expr::Boolean && e.span.start == at->span.start
                           : word == "offset_of"
                               ? e.layout_query && e.kind == Expr::Integer
                               : e.layout_query && e.kind == Expr::PointerMethod && e.text == word;
        if (match) {
            best = &e;
        }
    });
    if (!best) {
        return std::nullopt;
    }
    const auto& text = analysis.source->text;
    auto code = text.substr(best->span.start, best->span.end - best->span.start);
    if (const auto newline = code.find('\n'); newline != std::string::npos || code.size() > 80) {
        size_t cut = std::min<size_t>(newline, 77);
        // Never inside a UTF-8 scalar (an identifier or message with multi-byte characters).
        while (cut > 0 && cut < code.size() &&
               (static_cast<unsigned char>(code[cut]) & 0xc0) == 0x80) {
            --cut;
        }
        code = code.substr(0, cut) + "...";
    }
    std::string note;
    if (assertion) {
        note = "Static assertion: the condition holds for target '" + analysis.target +
               "' (checked at compile time, no code).";
    } else if (best->constant) {
        note = "`usize` constant **" + std::to_string(static_cast<uint64_t>(*best->constant)) +
               "** for target '" + analysis.target + "' (" +
               (word == "size_of"    ? "alloc size"
                : word == "align_of" ? "ABI alignment"
                                     : "byte offset of the field path") +
               ").";
    } else {
        note = "`usize`: answered per instance (the type is a generic parameter; each "
               "instance is laid out when lowered).";
    }
    return std::make_pair(best->span, "```crux\n" + code + "\n```\n\n" + note);
}
Json Server::hover(Document& document, const Json& params) {
    auto* analysis = current(document);
    if (!analysis) {
        return {};
    }
    const LineIndex lines(analysis->source->text);
    const auto offset = lines.offset(params.get("position"), utf8);
    if (!offset) {
        return {};
    }
    auto found = resolve_at(*analysis, *offset);
    const auto explained = diagnostic_hover(*analysis, *offset); // D264
    if (!found) {
        // No symbol here: a diagnostic's explain text (D264), else the systems notes (D262): the
        // heap size a `new` allocates, or an item compiled out for the target.
        Span at;
        std::string note;
        if (const auto conformed = conformance_site(*analysis, *offset); conformed) {
            // IS1 C3: list item / statement interface, `type T.Name`, requirement name.
            at = conformed->at;
            note = conformed->note + (explained ? "\n\n---\n\n" + explained->second : "");
        } else if (const auto generic = generic_site(*analysis, *offset); generic) {
            // The parameter first; the E0901 explain text (first parameter) after it.
            at = generic->first;
            note = generic->second + (explained ? "\n\n---\n\n" + explained->second : "");
        } else if (const auto flagged = explained ? builtin_site(*analysis, *offset) : std::nullopt;
                   flagged) {
            // A builtin under a diagnostic (e.g. `i32` in a runtime `$"` hole, E0901): its doc
            // first, the explain text after it (like a generic parameter).
            at = flagged->first;
            note = flagged->second + "\n\n---\n\n" + explained->second;
        } else if (explained) {
            at = explained->first;
            note = explained->second;
        } else if (const auto layout = layout_site(*analysis, *offset); layout) {
            at = layout->first;
            note = layout->second;
        } else if (const auto site = new_site(*analysis, *offset); site) {
            at = site->first;
            note = site->second;
        } else if (const auto builtin = builtin_site(*analysis, *offset); builtin) {
            at = builtin->first;
            note = builtin->second;
        } else if (const auto literal = literal_site(*analysis, *offset); literal) {
            at = literal->first;
            note = literal->second;
        } else if (const auto ua = user_annotation_site(*analysis, *offset, true); ua) {
            at = ua->first;
            note = "Evaluated annotation: `" + ua->second + "`" +
                   (explained ? "\n\n---\n\n" + explained->second : "");
        } else {
            for (const auto& span : analysis->inactive) {
                if (span.start <= *offset && *offset < span.end) {
                    at = span;
                    note = "Inactive: compiled out for target '" + analysis->target + "'.";
                    break;
                }
            }
        }
        if (note.empty()) {
            return {};
        }
        return Json::object()
            .set("contents", Json::object()
                                 .set("kind", Json::string("markdown"))
                                 .set("value", Json::string(note)))
            .set("range", lines.range(at, utf8));
    }
    // A method of a generic struct at a call site: the instance's signature (c-generic-methods).
    const auto instance_call = method_instance_note(
        *analysis, *found, [&](size_t at) { return resolve_at(*analysis, at); });
    auto detail = std::move(found->detail);
    // `///` lines above the declaration (D234), after the code block; not for a local.
    std::string documentation;
    if (found->kind != SymbolReference::Local &&
        found->declaration.end > found->declaration.start) {
        if (const auto* owner = unit_text(*analysis, found->target)) {
            Docs docs;
            documentation = docs(*owner, found->declaration);
        }
    }
    // Systems block (D262): layout / constant value / `@target` state, between code and docs.
    if (auto systems = systems_block(*analysis, *found); !systems.empty()) {
        documentation = systems + (documentation.empty() ? "" : "\n\n" + documentation);
    }
    if (const auto evaluated = user_annotation_value(*analysis, *offset)) {
        const std::string line = "Evaluated annotation: `" + *evaluated + "`";
        documentation = line + (documentation.empty() ? "" : "\n\n" + documentation);
    }
    // `Pair<u8, u64>` (c5): the instance's text in the code block, its layout first.
    if (const auto instance = instance_hover(*analysis, *offset, *found)) {
        const auto name = instance->text.substr(0, instance->text.find('<'));
        if (detail.ends_with(name)) {
            detail += instance->text.substr(name.size());
        }
        if (!instance->facts.empty()) {
            documentation = instance->facts + (documentation.empty() ? "" : "\n\n" + documentation);
        }
    }
    // c-raw-mem-ed4: `Self` (D482) / `drop fn Holder` (D480): what the owner word stands for.
    if (const auto word = owner_word(*analysis, *offset);
        word && found->span.start == word->span.start &&
        (found->kind == SymbolReference::Structure ||
         found->kind == SymbolReference::Enumeration)) {
        std::string owner_params;
        const auto& text = analysis->source->text;
        if (found->target == analysis->source->path && found->declaration.end < text.size() &&
            text[found->declaration.end] == '<') {
            // The `>` matching the list's `<`: a nested bound (`<T: Show<u8>>`) keeps its
            // own `>` (c-debt-batch2). Parser tokens (c-debt-batch3): comments are no tokens; a
            // declaration list keeps a nested `>>` joined, so each leading `>` closes one level.
            auto close = std::string::npos;
            const auto limit = std::min(text.size(), found->declaration.end + 201);
            const auto& lexed = analysis->layout.tokens;
            size_t depth = 0;
            for (auto t = std::partition_point(lexed.begin(), lexed.end(),
                                               [&](const crux::Token& token) {
                                                   return token.span.start < found->declaration.end;
                                               });
                 t != lexed.end() && t->span.start < limit && close == std::string::npos; ++t) {
                if (t->kind != crux::Token::Symbol) {
                    continue;
                }
                if (t->text == "<") {
                    ++depth;
                }
                // `>=` / `>>=` in a default (`<N: usize = A >= B>`) compare, never close.
                if (t->text.find_first_not_of('>') != std::string::npos) {
                    continue;
                }
                for (size_t i = 0; i < t->text.size() && t->text[i] == '>' && depth > 0; ++i) {
                    if (--depth == 0) {
                        close = t->span.start + i;
                        break;
                    }
                }
            }
            if (close != std::string::npos) {
                owner_params =
                    text.substr(found->declaration.end, close + 1 - found->declaration.end);
            }
        }
        const auto note = owner_word_note(*word, owner_params);
        documentation = note + (documentation.empty() ? "" : "\n\n" + documentation);
    }
    // IS1 C3: `fn T.m` meeting a requirement says which (`satisfies Drawable.draw`).
    if (analysis->program &&
        (found->kind == SymbolReference::Method || found->kind == SymbolReference::Function)) {
        std::string met;
        for (const auto& unit : analysis->program->units) {
            if (unit->source->path != found->target) {
                continue;
            }
            for (const auto& function : unit->module.functions) {
                const auto at = describe(*unit, function).declaration;
                if (at.start != found->declaration.start || at.end != found->declaration.end) {
                    continue;
                }
                for (const auto& text :
                     satisfied_requirements(*analysis->program, *unit, function)) {
                    met += (met.empty() ? "" : ", ") + ("`" + text + "`");
                }
            }
        }
        if (!met.empty()) {
            documentation =
                "Satisfies " + met + "." + (documentation.empty() ? "" : "\n\n" + documentation);
        }
    }
    // R6a.9e slice 2 (D790): an item of a `[c-import.*]` synthetic package (id `c_import_<root>`)
    // says it is a C binding and from which header (bind-c's banner line names it).
    if (analysis->program) {
        for (const auto& unit : analysis->program->units) {
            if (unit->source->path != found->target || !unit->package_id.starts_with("c_import_")) {
                continue;
            }
            const auto& text = unit->source->text;
            std::string marker = "C import (crux bind-c).";
            const auto start = bind_c::banner.size() + bind_c::banner_from.size();
            if (text.starts_with(bind_c::banner) &&
                text.compare(bind_c::banner.size(), bind_c::banner_from.size(),
                             bind_c::banner_from) == 0) {
                const auto end = text.find(bind_c::banner_end, start);
                if (end != std::string::npos && end - start <= 256) {
                    marker =
                        "C import from `" + text.substr(start, end - start) + "` (crux bind-c).";
                }
            }
            if (!documentation.empty()) {
                marker += "\n\n";
                marker += documentation;
            }
            documentation = std::move(marker);
            break;
        }
    }
    if (instance_call) {
        documentation = *instance_call + (documentation.empty() ? "" : "\n\n" + documentation);
    }
    // The 64 KiB response cap covers the documentation too, so the code block gives way.
    if (explained) { // the error under the name: explain text after the symbol's own docs
        documentation +=
            (documentation.empty() ? "" : "\n\n") + std::string("---\n\n") + explained->second;
    }
    const auto budget = max_hover_bytes - std::min(documentation.size(), max_hover_bytes);
    if (detail.size() > budget) {
        // Response cap: cut on a UTF-8 boundary and say so inside the block.
        size_t cut = budget;
        while (cut > 0 && (static_cast<unsigned char>(detail[cut]) & 0xc0) == 0x80) {
            --cut;
        }
        detail.resize(cut);
        detail += "\n// ... hover truncated at " + std::to_string(max_hover_bytes) + " bytes";
    }
    return Json::object()
        .set("contents",
             Json::object()
                 .set("kind", Json::string("markdown"))
                 .set("value", Json::string("```crux\n" + detail + "\n```" +
                                            (documentation.empty() ? "" : "\n\n" + documentation))))
        .set("range", lines.range(found->span, utf8));
}
namespace {
// The conformance methods (`fn X.m` for `X impl I`) implementing the interface requirement `found`
// names (its declaration), in every unit; empty when `found` is not a requirement
// (c-static-assert-ed4).
std::vector<Location> interface_impl_methods(const std::optional<Program>& program,
                                             const SymbolReference& found) {
    std::vector<Location> out;
    if (!program || found.kind != SymbolReference::Function) {
        return out;
    }
    const Interface* owner = nullptr;
    const Function* requirement = nullptr;
    for (const auto& unit : program->units) {
        if (unit->source->path != found.target) {
            continue;
        }
        for (const auto& interface : unit->module.interfaces) {
            for (const auto& r : interface.requirements) {
                const auto at = describe(*unit, r).declaration;
                if (at.start == found.declaration.start && at.end == found.declaration.end) {
                    owner = &interface;
                    requirement = &r;
                }
            }
        }
    }
    if (!requirement) {
        return out;
    }
    return requirement_methods(*program, *owner, *requirement);
}
} // namespace
std::vector<Location> Server::requirement_sites(const Analysis& analysis, size_t offset,
                                                const SymbolReference* found) const {
    if (found) {
        auto methods = interface_impl_methods(analysis.program, *found);
        if (methods.empty()) {
            return methods;
        }
        Location self;
        self.file = found->target;
        self.bytes = found->declaration;
        methods.insert(methods.begin(), std::move(self));
        return methods;
    }
    if (auto site = conformance_site(analysis, offset); site && site->requirement) {
        return std::move(site->targets);
    }
    return {};
}
Json Server::definition(Document& document, const Json& params) {
    auto* analysis = current(document);
    if (!analysis) {
        return {};
    }
    const LineIndex lines(analysis->source->text);
    const auto offset = lines.offset(params.get("position"), utf8);
    if (!offset) {
        return {};
    }
    auto found = resolve_at(*analysis, *offset);
    if (!found) {
        // IS1 C3: a list item / statement interface -> the interface; `type T.Name` -> the
        // interface's `type Name;`; a requirement name -> itself + every method meeting it.
        if (const auto conformed = conformance_site(*analysis, *offset)) {
            if (conformed->targets.empty()) {
                return {};
            }
            if (conformed->targets.size() == 1) {
                return location(*analysis, conformed->targets.front());
            }
            auto all = Json::array();
            for (const auto& where : conformed->targets) {
                all.push(location(*analysis, where));
            }
            return all;
        }
        // A generic parameter use (fn / struct / enum / alias; `T` of `T.Name` too) -> its
        // declaration in this file (c-fmt-generics2); `Name` of `T.Name` -> the bound
        // interface's `type Name;` (c-generic-methods).
        if (const auto hit = generic_at(*analysis, *offset)) {
            Location where;
            where.file = analysis->source->path;
            where.bytes = hit->site.param->span;
            if (hit->projection) {
                const auto& text = analysis->source->text;
                const auto name = std::string_view(text).substr(
                    hit->projection->start, hit->projection->end - hit->projection->start);
                const auto bound =
                    bound_declaring(*analysis->program, *hit->unit, *hit->site.param, name);
                if (!bound.type) {
                    return {};
                }
                where.file = bound.file;
                where.bytes = bound.type->span;
            }
            return location(*analysis, where);
        }
        return {};
    }
    if (found->target.empty()) {
        return {};
    }
    Location where;
    where.file = found->target;
    where.bytes = found->declaration;
    // A bound call (`x.m()` on `T: I`) links to I's requirement `fn m`; every conformance
    // method `X.m` follows it, so the editor offers those methods too (D-C98).
    const auto impls = interface_impl_methods(analysis->program, *found);
    if (impls.empty()) {
        return location(*analysis, where);
    }
    auto all = Json::array().push(location(*analysis, where));
    for (const auto& impl : impls) {
        all.push(location(*analysis, impl));
    }
    return all;
}
namespace {
bool type_word_char(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == ':';
}
// The spelled type of a hover detail: `let x: T`, `Struct.field: T`, `const N: T`, or the result
// of `fn f(...): T`; empty when there is none (a void function, a name that is no value).
std::string detail_type(const SymbolReference& found) {
    auto line = found.detail.substr(found.detail.rfind('\n') + 1);
    switch (found.kind) {
    case SymbolReference::Local:
    case SymbolReference::Field:
    case SymbolReference::Constant: {
        const auto colon = line.find(": ");
        return colon == std::string::npos ? std::string() : line.substr(colon + 2);
    }
    case SymbolReference::Function:
    case SymbolReference::Method: {
        const auto open = line.find('(');
        if (open == std::string::npos) {
            return {};
        }
        size_t depth = 0, at = open;
        for (; at < line.size(); ++at) {
            depth += line[at] == '(';
            depth -= line[at] == ')';
            if (depth == 0) {
                break;
            }
        }
        const auto rest = line.substr(std::min(at + 1, line.size()));
        return rest.starts_with(": ") ? rest.substr(2) : std::string();
    }
    default:
        return {};
    }
}
} // namespace
// D278: the declaration of the structure / enumeration a value's type names (the first one inside
// a reference, owner, optional or `Result`); a type name itself goes to its own declaration.
Json Server::type_definition(Document& document, const Json& params) {
    auto* analysis = current(document);
    if (!analysis || !analysis->program) {
        return {};
    }
    const LineIndex lines(analysis->source->text);
    const auto offset = lines.offset(params.get("position"), utf8);
    if (!offset) {
        return {};
    }
    auto found = resolve_at(*analysis, *offset);
    if (!found) {
        return {};
    }
    Location where;
    if (found->kind == SymbolReference::Structure || found->kind == SymbolReference::Enumeration ||
        found->kind == SymbolReference::Alias) {
        where.file = found->target;
        where.bytes = found->declaration;
        return found->target.empty() ? Json() : location(*analysis, where);
    }
    const auto type = detail_type(*found);
    auto& program = *analysis->program;
    if (type.empty() || !program.structures || !program.enumerations) {
        return {};
    }
    for (size_t at = 0; at < type.size();) {
        if (!type_word_char(type[at])) {
            ++at;
            continue;
        }
        auto end = at;
        while (end < type.size() && type_word_char(type[end])) {
            ++end;
        }
        const auto word = type.substr(at, end - at);
        at = end;
        std::string module, name;
        for (const auto& [key, structure] : *program.structures) {
            if (structure->tuple) {
                continue;
            }
            if (display_name(key) == word) {
                module = structure->module_name;
                name = key.substr(module.size() + 1);
            }
        }
        for (const auto& [key, enumeration] : *program.enumerations) {
            if (module.empty() && display_name(key) == word) {
                module = enumeration->module_name;
                name = key.substr(module.size() + 1);
            }
        }
        if (module.empty()) {
            continue;
        }
        for (size_t unit = 0; unit < program.units.size(); ++unit) {
            if (program.units[unit]->module.name != module) {
                continue;
            }
            if (const auto type_reference = resolve_type_reference(program, unit, name);
                type_reference && !type_reference->target.empty()) {
                where.file = type_reference->target;
                where.bytes = type_reference->declaration;
                return location(*analysis, where);
            }
        }
    }
    return {};
}
} // namespace crux::lsp
