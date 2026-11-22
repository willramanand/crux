// textDocument/semanticTokens/{full,full/delta,range} (editor-tooling-r3.md R3c.5, D220, D251):
// resolved identifiers only, from the checker's references of this document plus the type paths
// it resolved. Keywords, literals and comments stay with tree-sitter / TextMate.
#include "server.hpp"

namespace crux::lsp {
namespace {
// Legend order is the wire encoding: the index into these arrays.
enum TokenType : uint32_t {
    Namespace,
    TypeName,
    Struct,
    Enum,
    EnumMember,
    FunctionName,
    MethodName,
    Property,
    Variable,
    TypeParameter, // R4c c1 generic parameter names (D559), declarations only
    String,        // raw `"""` text (D561), one token per line
};
constexpr std::array<std::string_view, 11> token_types = {
    "namespace", "type",     "struct",   "enum",          "enumMember", "function",
    "method",    "property", "variable", "typeParameter", "string"};
enum TokenModifier : uint32_t {
    Declaration = 1u << 0,
    Readonly = 1u << 1,
    DefaultLibrary = 1u << 2, // builtin types (D369); std declarations once std ships
    Mutable = 1u << 3,
    Public = 1u << 4,
};
constexpr std::array<std::string_view, 5> token_modifiers = {"declaration", "readonly",
                                                             "defaultLibrary", "mutable", "public"};
uint32_t type_of(SymbolReference::Kind kind) {
    switch (kind) {
    case SymbolReference::Local:
        return Variable;
    case SymbolReference::Function:
        return FunctionName;
    case SymbolReference::Method:
        return MethodName;
    case SymbolReference::Structure:
        return Struct;
    case SymbolReference::Field:
        return Property;
    case SymbolReference::Enumeration:
        return Enum;
    case SymbolReference::Variant:
        return EnumMember;
    case SymbolReference::Constant:
        return Variable;
    case SymbolReference::Module:
        return Namespace;
    case SymbolReference::Alias:
        return TypeName;
    }
    return Variable;
}
uint32_t modifiers_of(const SymbolReference& reference) {
    uint32_t bits = 0;
    if (reference.file == reference.target && reference.span.start == reference.declaration.start &&
        reference.span.end == reference.declaration.end) {
        bits |= Declaration;
    }
    if (reference.kind == SymbolReference::Constant) {
        bits |= Readonly;
    }
    if (reference.kind == SymbolReference::Local && reference.detail.rfind("var ", 0) == 0) {
        bits |= Mutable;
    }
    if (reference.kind != SymbolReference::Local && reference.public_symbol) {
        bits |= Public;
    }
    return bits;
}
struct Token {
    size_t start = 0, end = 0;
    uint32_t type = 0, modifiers = 0;
};
} // namespace

Json Server::semantic_tokens_legend() {
    auto types = Json::array();
    for (const auto name : token_types) {
        types.push(Json::string(std::string(name)));
    }
    auto modifiers = Json::array();
    for (const auto name : token_modifiers) {
        modifiers.push(Json::string(std::string(name)));
    }
    return Json::object()
        .set("tokenTypes", std::move(types))
        .set("tokenModifiers", std::move(modifiers));
}
// The encoded token stream of the document's analysis over [from, to) bytes, at most
// semantic_token_cap tokens (max_semantic_tokens; more -> cut, counted, announced).
std::optional<std::vector<uint32_t>> Server::semantic_data(Document& document, size_t from,
                                                           size_t to) {
    auto* analysis = current(document);
    if (!analysis) {
        return {};
    }
    const auto& text = analysis->source->text;
    std::vector<Token> tokens;
    for (const auto& reference : analysis->index.references) {
        if (reference.file != analysis->source->path ||
            reference.span.end <= reference.span.start || reference.span.end > text.size()) {
            continue;
        }
        tokens.push_back({reference.span.start, reference.span.end, type_of(reference.kind),
                          modifiers_of(reference)});
        // D369: the receiver type of a method declaration (`fn Point.sum`) before the name.
        const bool declaration = (modifiers_of(reference) & Declaration) != 0;
        if (reference.kind == SymbolReference::Method && declaration && analysis->program &&
            reference.span.start > 1 && text[reference.span.start - 1] == '.') {
            auto start = reference.span.start - 1;
            while (start > 0 && (std::isalnum(static_cast<unsigned char>(text[start - 1])) ||
                                 text[start - 1] == '_')) {
                --start;
            }
            const auto type = text.substr(start, reference.span.start - 1 - start);
            if (const auto found = type.empty()
                                       ? std::nullopt
                                       : resolve_type_reference(*analysis->program, 0, type)) {
                tokens.push_back({start, reference.span.start - 1, type_of(found->kind),
                                  modifiers_of(*found) & ~uint32_t{Declaration}});
            }
        }
    }
    // D369: an import's module prefixes (`shapes::` in `import shapes::geometry as geo;`); the
    // last segment and the alias come from the references above.
    for (const auto& [module, span] : analysis->imports) {
        (void)module;
        if (span.end > text.size() || span.end <= span.start) {
            continue;
        }
        // The span starts at the first `@target(...)` annotation when there is one: the
        // keyword is the last whole word `import` in it (path segments and the alias are
        // identifiers, never the keyword).
        auto keyword = std::string::npos;
        for (auto at = text.find("import", span.start); at != std::string::npos && at < span.end;
             at = text.find("import", at + 1)) {
            const auto word = [&](size_t i) {
                return std::isalnum(static_cast<unsigned char>(text[i])) || text[i] == '_';
            };
            if ((at == 0 || !word(at - 1)) && (at + 6 >= text.size() || !word(at + 6))) {
                keyword = at;
            }
        }
        if (keyword == std::string::npos) {
            continue;
        }
        auto end = keyword + 6;
        while (end < span.end && std::isspace(static_cast<unsigned char>(text[end]))) {
            ++end;
        }
        const auto start = end;
        while (end < span.end && (std::isalnum(static_cast<unsigned char>(text[end])) ||
                                  text[end] == '_' || text[end] == ':')) {
            ++end;
        }
        const auto segments = path_spans(text, start, end);
        for (size_t i = 0; i + 1 < segments.size(); ++i) {
            tokens.push_back({segments[i].start, segments[i].end, Namespace, 0});
        }
    }
    // Type paths the checker resolved (signatures, annotations): module segments + the type.
    if (analysis->program && !analysis->program->units.empty()) {
        const auto& unit = *analysis->program->units[0];
        for (const auto& type_path : analysis->layout.type_paths) {
            const auto segments = path_spans(text, type_path.start, type_path.end);
            std::string name;
            for (size_t i = 0; i < segments.size(); ++i) {
                name += (i ? "." : "") +
                        text.substr(segments[i].start, segments[i].end - segments[i].start);
                std::optional<SymbolReference> found;
                if (segments.size() == 1 && is_builtin_type_name(name)) {
                    // D369: a builtin type (i32, bool, ...) is the default library's type.
                    tokens.push_back(
                        {segments[i].start, segments[i].end, TypeName, DefaultLibrary});
                    continue;
                }
                if (i + 1 == segments.size()) {
                    found = resolve_type_reference(*analysis->program, 0, name);
                } else if (unit.imports.contains(name)) {
                    found.emplace();
                    found->kind = SymbolReference::Module;
                }
                if (found) {
                    tokens.push_back({segments[i].start, segments[i].end, type_of(found->kind),
                                      found->kind == SymbolReference::Module
                                          ? 0
                                          : modifiers_of(*found) & ~uint32_t{Declaration}});
                }
            }
        }
    }
    // Generic parameter names (D559): parsed only, so no checker references; `const N` reads as
    // a readonly type parameter.
    if (analysis->program && !analysis->program->units.empty()) {
        for (const auto& site :
             generic_sites(analysis->program->units[0]->module, analysis->layout.tokens)) {
            const auto& span = site.param->span;
            if (span.end <= span.start || span.end > text.size()) {
                continue;
            }
            tokens.push_back({span.start, span.end, TypeParameter,
                              Declaration | (site.param->const_type ? Readonly : 0u)});
            for (const auto& use : generic_uses(analysis->layout.tokens, site)) {
                if (use.end <= text.size()) {
                    tokens.push_back({use.start, use.end, TypeParameter,
                                      site.param->const_type ? Readonly : 0u});
                }
            }
        }
    }
    // Raw `"""` text (D561) may span lines: one string token per line piece (no client is
    // assumed to support multiline tokens). Other literals stay with the grammars.
    const auto string_lines = [&](size_t from, size_t until) {
        for (auto start = from; start < until;) {
            auto end = text.find('\n', start);
            end = end == std::string::npos || end > until ? until : end;
            auto piece_end = end;
            if (piece_end > start && text[piece_end - 1] == '\r') {
                --piece_end;
            }
            if (piece_end > start) {
                tokens.push_back({start, piece_end, String, 0});
            }
            start = end + 1;
        }
    };
    // `$"` / `$"""` (c-lsp-interp): the literal parts are string tokens (`{{` / `}}` stay text),
    // hole expressions are left to the checker's references like normal code; text literals
    // inside a hole are strings and nested `$"` literals split the same way (a work list, not
    // recursion: nesting is bounded only by the parser's stack-derived limit).
    std::unique_ptr<Source> scratch;
    std::vector<Span> pending;
    for (const auto& token : analysis->layout.tokens) {
        if (token.kind != crux::Token::Text || token.span.end > text.size()) {
            continue;
        }
        if (!token.text.starts_with('$')) {
            if (token.text.starts_with("\"\"\"")) {
                string_lines(token.span.start, token.span.end); // raw text (D561)
            }
            continue;
        }
        if (!scratch) {
            scratch = std::make_unique<Source>();
            scratch->text = text; // scans report into a Source: never the analysis' own
        }
        pending.push_back(token.span);
        while (!pending.empty()) {
            const auto literal = pending.back();
            pending.pop_back();
            std::vector<InterpolationHole> holes;
            try {
                holes = interpolation_holes(*scratch, literal.start);
            } catch (...) {
                scratch->diagnostics.clear();
                string_lines(literal.start, literal.end);
                continue;
            }
            auto from = literal.start;
            for (const auto& hole : holes) {
                string_lines(from, hole.open);
                std::vector<crux::Token> inner;
                try {
                    inner = lex_interpolation_hole(*scratch, hole.open + 1, hole.split);
                } catch (...) {
                    scratch->diagnostics.clear();
                }
                for (const auto& part : inner) {
                    if (part.kind != crux::Token::Text || part.span.end > hole.split) {
                        continue;
                    }
                    if (part.text.starts_with('$')) {
                        pending.push_back(part.span);
                    } else {
                        string_lines(part.span.start, part.span.end);
                    }
                }
                from = hole.close + 1;
            }
            string_lines(from, literal.end);
        }
    }
    // Sorted, one token per identifier: the first recorded wins at a start, overlaps dropped.
    std::stable_sort(tokens.begin(), tokens.end(),
                     [](const Token& a, const Token& b) { return a.start < b.start; });
    const LineIndex lines(text);
    std::vector<uint32_t> data;
    size_t previous_end = 0, kept = 0;
    int64_t line = 0, character = 0;
    bool truncated = false;
    for (const auto& token : tokens) {
        if ((kept && token.start < previous_end) || token.end <= from || token.start >= to) {
            continue;
        }
        if (kept == semantic_token_cap) {
            truncated = true;
            break;
        }
        const auto start = lines.position(token.start, utf8);
        const auto end = lines.position(token.end, utf8);
        const auto at_line = *start.integer_at("line");
        const auto at_character = *start.integer_at("character");
        if (*end.integer_at("line") != at_line) {
            continue; // identifiers never span lines; defensive
        }
        const auto length = *end.integer_at("character") - at_character;
        data.push_back(static_cast<uint32_t>(at_line - line));
        data.push_back(
            static_cast<uint32_t>(at_line == line ? at_character - character : at_character));
        data.push_back(static_cast<uint32_t>(length));
        data.push_back(token.type);
        data.push_back(token.modifiers);
        line = at_line;
        character = at_character;
        previous_end = token.end;
        ++kept;
    }
    // D368: every cut counts, but the notice shows once per document version (full, delta and
    // range requests come per keystroke / scroll).
    if (truncated) {
        ++stats.truncated_responses;
        if (std::exchange(document.tokens_cut_noted, document.version) != document.version) {
            show_message(2, "Crux semantic tokens cut at " + std::to_string(semantic_token_cap) +
                                " tokens for " + document.uri);
        }
    }
    return data;
}
namespace {
Json encoded(const std::vector<uint32_t>& data, size_t from = 0, size_t to = SIZE_MAX) {
    auto result = Json::array();
    for (size_t i = from; i < std::min(to, data.size()); ++i) {
        result.push(Json::number(static_cast<int64_t>(data[i])));
    }
    return result;
}
} // namespace
Json Server::semantic_tokens_full(Document& document) {
    auto data = semantic_data(document, 0, SIZE_MAX);
    if (!data) {
        return {};
    }
    // One resultId per document (D251): the latest full / delta answer replaces the last.
    document.tokens_id = std::to_string(++token_results);
    document.tokens = std::move(*data);
    return Json::object()
        .set("resultId", Json::string(document.tokens_id))
        .set("data", encoded(document.tokens));
}
Json Server::semantic_tokens_delta(Document& document, const Json& params) {
    const auto* previous = params.string_at("previousResultId");
    // Client ids are only compared, never trusted (editor-tooling-r3.md "Security"): an unknown
    // or older id answers the full stream.
    if (!previous || document.tokens_id.empty() || *previous != document.tokens_id) {
        return semantic_tokens_full(document);
    }
    auto data = semantic_data(document, 0, SIZE_MAX);
    if (!data) {
        return {};
    }
    const auto& old = document.tokens;
    size_t prefix = 0;
    while (prefix < old.size() && prefix < data->size() && old[prefix] == (*data)[prefix]) {
        ++prefix;
    }
    size_t suffix = 0;
    while (suffix < old.size() - prefix && suffix < data->size() - prefix &&
           old[old.size() - 1 - suffix] == (*data)[data->size() - 1 - suffix]) {
        ++suffix;
    }
    auto edits = Json::array();
    if (prefix != old.size() || prefix != data->size()) {
        edits.push(Json::object()
                       .set("start", Json::number(static_cast<int64_t>(prefix)))
                       .set("deleteCount",
                            Json::number(static_cast<int64_t>(old.size() - prefix - suffix)))
                       .set("data", encoded(*data, prefix, data->size() - suffix)));
    }
    document.tokens_id = std::to_string(++token_results);
    document.tokens = std::move(*data);
    return Json::object()
        .set("resultId", Json::string(document.tokens_id))
        .set("edits", std::move(edits));
}
Json Server::semantic_tokens_range(Document& document, const Json& params) {
    auto* analysis = current(document);
    if (!analysis) {
        return {};
    }
    const LineIndex lines(analysis->source->text);
    const auto* range = params.get("range");
    const auto from = lines.offset(range->get("start"), utf8);
    const auto to = lines.offset(range->get("end"), utf8);
    if (!from || !to || *to < *from) {
        return Json::object().set("data", Json::array());
    }
    auto data = semantic_data(document, *from, *to);
    if (!data) {
        return {};
    }
    return Json::object().set("data", encoded(*data));
}
} // namespace crux::lsp
