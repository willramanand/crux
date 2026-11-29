// textDocument/codeAction (editor-tooling-r3.md R3c.6, D215, D253): quick fixes computed in the
// server from the document's own analysis (its diagnostics, syntax tree and resolution index)
// plus the workspace index; the client's `context.diagnostics` are never read (Security).
//   - E0310 fill the missing enum match arms;
//   - E0100 import the pub symbol, one action per workspace candidate;
//   - E0104 `let` -> `var` on the binding the immutable place names;
//   - E0204 `from NAME` on an ambiguous returned borrow, one action per borrowed input;
//   - E0111 make the private declaration `pub` (only inside the workspace roots / open files);
//   - E0108 `return` stub, E0101 start rename, E0110 import the module, E0102 numeric `as` (D278);
//   - E0311 remove the unreachable / duplicate arm, E0006 close the block comment at EOF (D346);
//   - doc warnings: W0701 `///` -> `//`, W0703 / W0707 / E0702 remove the tag (D377).
#include "server.hpp"
#include "text_scan.hpp"
#include "workspace.hpp"

namespace crux::lsp {
namespace {
constexpr size_t max_import_candidates = 20; // actions per unknown name (D253)

bool identifier_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}
// The text between the first pair of quotes after `prefix` at the start of `message`.
std::optional<std::string> quoted_after(const std::string& message, std::string_view prefix) {
    if (!message.starts_with(prefix)) {
        return std::nullopt;
    }
    const auto open = message.find('\'', prefix.size());
    const auto close = open == std::string::npos ? open : message.find('\'', open + 1);
    if (close == std::string::npos) {
        return std::nullopt;
    }
    return message.substr(open + 1, close - open - 1);
}
bool plain_identifier(const std::string& name) {
    return !name.empty() && !(name[0] >= '0' && name[0] <= '9') &&
           std::all_of(name.begin(), name.end(), identifier_char);
}
const Expr* match_at(const Expr* e, Span span);
const Expr* match_at(const Stmt* s, Span span) {
    if (!s) {
        return nullptr;
    }
    for (const auto* e : {s->expr.get(), s->condition.get(), s->place.get()}) {
        if (const auto* found = match_at(e, span)) {
            return found;
        }
    }
    for (const auto& child : s->statements) {
        if (const auto* found = match_at(child.get(), span)) {
            return found;
        }
    }
    for (const auto* child :
         {s->body.get(), s->otherwise.get(), s->init.get(), s->increment.get()}) {
        if (const auto* found = match_at(child, span)) {
            return found;
        }
    }
    return nullptr;
}
// The match expression the diagnostic span names, searched through the function bodies.
const Expr* match_at(const Expr* e, Span span) {
    if (!e) {
        return nullptr;
    }
    if (e->kind == Expr::Match && e->span.start == span.start && e->span.end == span.end) {
        return e;
    }
    for (const auto& arg : e->args) {
        if (const auto* found = match_at(arg.get(), span)) {
            return found;
        }
    }
    for (const auto& arm : e->arms) {
        if (const auto* found = match_at(arm->guard.get(), span)) {
            return found;
        }
        if (const auto* found = match_at(arm->expr.get(), span)) {
            return found;
        }
        if (const auto* found = match_at(arm->body.get(), span)) {
            return found;
        }
    }
    return nullptr;
}
std::string line_indent(const std::string& text, size_t at) {
    auto start = at;
    while (start > 0 && text[start - 1] != '\n') {
        --start;
    }
    auto end = start;
    while (end < text.size() && (text[end] == ' ' || text[end] == '\t')) {
        ++end;
    }
    return text.substr(start, end - start);
}
std::string trimmed(std::string_view text) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
        text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) {
        text.remove_suffix(1);
    }
    return std::string(text);
}
// The end of the line holding `at` (before its line break).
size_t line_end(const std::string& text, size_t at) {
    auto end = text.find('\n', at);
    if (end == std::string::npos) {
        return text.size();
    }
    return end > 0 && text[end - 1] == '\r' ? end - 1 : end;
}
} // namespace

std::optional<std::string> import_module_path(const std::string& module, bool package_entry) {
    auto path = display_name(module);
    // A package this plan can only spell by an internal label is not importable.
    if (path.find_first_of("#@") != std::string::npos) {
        return std::nullopt;
    }
    // Another package's entry module is imported by the package name alone.
    if (const auto last = path.rfind("::"); package_entry && last != std::string::npos) {
        path.erase(last);
    }
    return path;
}
ImportInsertion import_insertion(const std::string& text,
                                 const std::vector<std::pair<std::string, Span>>& imports) {
    ImportInsertion place;
    if (!imports.empty()) {
        size_t last = 0;
        for (const auto& [path, where] : imports) {
            (void)path;
            last = std::max(last, where.end);
        }
        place.at = line_end(text, std::min(last, text.size()));
    } else if (const auto module = module_declaration_path(text); !module.empty()) {
        // The declaration's own path (first token), not a "module " inside a header comment
        // nor a later `module` identifier when the declaration is missing.
        place.at = line_end(text, module.back().end);
    } else {
        place.top = true;
    }
    return place;
}

Json Server::code_actions(Document& document, const Json& params) {
    auto* analysis = current(document);
    // A syntax error (E0006) leaves no program: its text-only fixes still apply.
    if (!analysis || !analysis->source) {
        return Json::array();
    }
    const auto& source = *analysis->source;
    const auto& text = source.text;
    const LineIndex lines(text);
    const auto* range = params.get("range");
    const auto from = lines.offset(range->get("start"), utf8);
    const auto to = lines.offset(range->get("end"), utf8);
    auto actions = Json::array();
    if (!from || !to || *to < *from) {
        return actions;
    }
    std::optional<TextScan> scan; // lazily, once per request
    const Unit* root = nullptr;
    if (analysis->program) {
        for (const auto& unit : analysis->program->units) {
            if (unit->source->path == source.path) {
                root = unit.get();
            }
        }
    }
    // One single-file edit: open documents carry their version (as rename does).
    const auto action = [&](std::string title, const std::string& path,
                            const std::string& file_text,
                            std::vector<std::pair<Span, std::string>> edits, bool preferred) {
        const auto key = path_key(fs::path(path));
        auto uri = path_uri(fs::path(path));
        Json version;
        if (auto open = documents.find(key); open != documents.end()) {
            uri = open->second.uri;
            version = Json::number(open->second.version);
        }
        const LineIndex file_lines(file_text);
        auto list = Json::array();
        for (auto& [span, replacement] : edits) {
            list.push(Json::object()
                          .set("range", file_lines.range(span, utf8))
                          .set("newText", Json::string(std::move(replacement))));
        }
        // A client without workspaceEdit.documentChanges gets the unversioned `changes` map
        // (uri -> edits), as rename answers (D346, D355).
        Json edit;
        if (document_changes) {
            auto change = Json::object()
                              .set("textDocument", Json::object()
                                                       .set("uri", Json::string(std::move(uri)))
                                                       .set("version", std::move(version)))
                              .set("edits", std::move(list));
            edit = Json::object().set("documentChanges", Json::array().push(std::move(change)));
        } else {
            edit =
                Json::object().set("changes", Json::object().set(std::move(uri), std::move(list)));
        }
        auto item = Json::object()
                        .set("title", Json::string(std::move(title)))
                        .set("kind", Json::string("quickfix"))
                        .set("edit", std::move(edit));
        if (preferred) {
            item.set("isPreferred", Json::boolean(true));
        }
        actions.push(std::move(item));
    };
    // A quick fix that is a client command (no edit).
    const auto action_command = [&](std::string title, std::string command) {
        actions.push(Json::object()
                         .set("title", Json::string(title))
                         .set("kind", Json::string("quickfix"))
                         .set("command", Json::object()
                                             .set("title", Json::string(std::move(title)))
                                             .set("command", Json::string(std::move(command)))));
    };
    for (const auto& diagnostic : source.diagnostics) {
        if (diagnostic.location && path_key(diagnostic.location->file) != path_key(source.path)) {
            continue; // another module's error: its own document offers the fix
        }
        const auto span = diagnostic.span;
        if (span.end < *from || span.start > *to || span.end > text.size()) {
            continue;
        }
        const auto& message = diagnostic.message;
        if (diagnostic.code == "E0310" && root) {
            const Expr* match = nullptr;
            for (const auto& function : root->module.functions) {
                match = match_at(function.body.get(), span);
                if (match) {
                    break;
                }
            }
            if (!match || match->args.empty() || match->arms.empty()) {
                continue;
            }
            const auto& scrutinee = match->args[0]->type;
            const auto& type =
                scrutinee.reference() && scrutinee.element ? *scrutinee.element : scrutinee;
            const auto found = analysis->program->enumerations->find(type.name);
            if (type.form == Type::Result || found == analysis->program->enumerations->end()) {
                continue;
            }
            std::set<std::string> covered;
            bool wildcard = false;
            for (const auto& arm : match->arms) {
                wildcard = wildcard || arm->wildcard;
                covered.insert(arm->variant);
            }
            // A value match needs a value per arm: copy a binding-free arm's expression.
            std::string value;
            if (!match->statement_match) {
                for (const auto& arm : match->arms) {
                    if (arm->wildcard || !arm->bindings.empty() || !arm->expr ||
                        arm->span.end > text.size()) {
                        continue;
                    }
                    const auto arm_text =
                        text.substr(arm->span.start, arm->span.end - arm->span.start);
                    const auto arrow = arm_text.find("=>");
                    if (arrow != std::string::npos) {
                        auto rest = trimmed(arm_text.substr(arrow + 2));
                        if (rest.ends_with(',')) {
                            rest.pop_back();
                        }
                        value = trimmed(rest);
                    }
                    break;
                }
                if (value.empty()) {
                    continue;
                }
            }
            if (wildcard) {
                continue;
            }
            const auto& last = *match->arms.back();
            const auto indent = line_indent(text, last.span.start);
            std::string inserted;
            size_t missing = 0;
            bool unhandled = false;
            for (const auto& variant : found->second->variants) {
                if (covered.contains('.' + variant.name)) {
                    continue;
                }
                ++missing;
                // c-debt-batch5: an owned scrutinee's result-bearing payload field cannot be
                // omitted (E0301), so the arm binds it and discards it explicitly.
                std::vector<std::string> results;
                if (!scrutinee.reference()) {
                    for (const auto& field : variant.fields) {
                        if (field.type.contains_result()) {
                            results.push_back(field.name);
                        }
                    }
                }
                inserted += '\n' + indent + '.' + variant.name;
                for (size_t i = 0; i < results.size(); ++i) {
                    inserted += (i ? ", " : " { ") + results[i];
                }
                inserted += results.empty() ? " => " : " } => ";
                if (!match->statement_match) {
                    unhandled = unhandled || !results.empty();
                    inserted += value + ',';
                    continue;
                }
                std::string body;
                for (const auto& name : results) {
                    body += " discard " + name + ";";
                }
                inserted += body.empty() ? std::string("{}") : "{" + body + " }";
            }
            // A value arm has no statement to discard the payload in: offer nothing rather
            // than an edit that is E0301.
            if (!missing || unhandled) {
                continue;
            }
            action(missing == 1 ? "Add the missing match arm" : "Add the missing match arms",
                   source.path, text, {{Span{last.span.end, last.span.end}, std::move(inserted)}},
                   true);
        } else if (diagnostic.code == "E0100") {
            std::optional<std::string> name;
            for (const auto* prefix :
                 {"unknown function ", "unknown type ", "unknown binding ", "unknown constant "}) {
                name = quoted_after(message, prefix);
                if (name) {
                    break;
                }
            }
            if (!name || !plain_identifier(*name) || !root) {
                continue;
            }
            const auto index = current_workspace();
            if (!index) {
                continue;
            }
            std::set<std::string> paths;
            for (const auto& symbol : index->symbols) {
                if (symbol.name != *name || !symbol.public_symbol || symbol.module.empty() ||
                    symbol.module == root->module.name) {
                    continue;
                }
                const auto path = import_module_path(symbol.module, symbol.package_entry);
                if (!path) {
                    continue;
                }
                paths.insert(*path + "::" + *name);
                if (paths.size() >= max_import_candidates) {
                    break;
                }
            }
            const auto place = import_insertion(text, analysis->imports);
            for (const auto& path : paths) {
                action("Import " + path, source.path, text,
                       {{Span{place.at, place.at}, place.line("import " + path + ';')}},
                       paths.size() == 1);
            }
        } else if (diagnostic.code == "E0204" && message.starts_with("ambiguous returned borrow") &&
                   root) {
            // One `from NAME` per borrowed input, before the body's `{` (D215, D254).
            for (const auto& function : root->module.functions) {
                if (function.span.start != span.start || function.span.end != span.end ||
                    !function.body || function.body->span.start > text.size()) {
                    continue;
                }
                // Comments before `{` are skipped, so the edit lands after the signature
                // (c-debt-batch1); one scan per request, floored at the function (c-debt-batch2).
                if (!scan) {
                    scan = scan_text(text);
                }
                const auto at =
                    scan->code_end_before(text, function.body->span.start, function.span.start);
                for (const auto& parameter : function.parameters) {
                    if (parameter.type.contains_borrow() && plain_identifier(parameter.name)) {
                        action("Return a borrow from '" + parameter.name + "'", source.path, text,
                               {{Span{at, at}, " from " + parameter.name}}, false);
                    }
                }
                break;
            }
        } else if (diagnostic.code == "E0104") {
            const auto found = resolve_at(*analysis, span.start);
            if (!found || found->kind != SymbolReference::Local ||
                path_key(fs::path(found->target)) != path_key(source.path) ||
                found->declaration.start > text.size()) {
                continue;
            }
            auto at = found->declaration.start;
            while (at > 0 && std::isspace(static_cast<unsigned char>(text[at - 1]))) {
                --at;
            }
            if (at < 3 || text.compare(at - 3, 3, "let") != 0 ||
                (at > 3 && identifier_char(text[at - 4]))) {
                continue;
            }
            // `if let` / `while let` bind patterns, not `let` statements.
            auto before = at - 3;
            while (before > 0 && std::isspace(static_cast<unsigned char>(text[before - 1]))) {
                --before;
            }
            const auto keyword_before = [&](std::string_view keyword) {
                const auto n = keyword.size();
                return before >= n && text.compare(before - n, n, keyword) == 0 &&
                       (before == n || !identifier_char(text[before - n - 1]));
            };
            if (keyword_before("if") || keyword_before("while")) {
                continue;
            }
            action("Make '" +
                       text.substr(found->declaration.start,
                                   found->declaration.end - found->declaration.start) +
                       "' mutable (var)",
                   source.path, text, {{Span{at - 3, at}, "var"}}, true);
        } else if (diagnostic.code == "E0108" && root) {
            // D278: a `return` stub of the result type's zero value before the body's `}`; types
            // with no obvious zero get no action.
            for (const auto& function : root->module.functions) {
                if (function.span.start != span.start || function.span.end != span.end ||
                    !function.body) {
                    continue;
                }
                const auto& result = function.result;
                std::string value;
                if (result.form == Type::Optional) {
                    value = "null";
                } else if (result.form == Type::Named && result.integer()) {
                    value = "0";
                } else if (result.form == Type::Named && result.floating()) {
                    value = "0.0";
                } else if (result.form == Type::Named && result.name == "bool") {
                    value = "false";
                }
                auto close = std::min(function.body->span.end, text.size());
                while (close > 0 && std::isspace(static_cast<unsigned char>(text[close - 1]))) {
                    --close;
                }
                if (value.empty() || close == 0 || text[close - 1] != '}') {
                    break;
                }
                --close; // the `}`
                auto line = close;
                while (line > 0 && (text[line - 1] == ' ' || text[line - 1] == '\t')) {
                    --line;
                }
                const bool own_line = line == 0 || text[line - 1] == '\n';
                const auto stub = "return " + value + ";";
                if (own_line) {
                    action("Add a 'return " + value + ";' stub", source.path, text,
                           {{Span{line, line}, line_indent(text, close) + "    " + stub + "\n"}},
                           true);
                } else {
                    action("Add a 'return " + value + ";' stub", source.path, text,
                           {{Span{close, close}, stub + " "}}, true);
                }
                break;
            }
        } else if (diagnostic.code == "E0101" &&
                   message.starts_with("duplicate name in the same block")) {
            // D278: the fix is a choice of name, so the action starts the editor's rename on the
            // binding (`editor.action.rename`, a client command; no `executeCommand` here, D265).
            action_command("Rename the duplicate name", "editor.action.rename");
        } else if (diagnostic.code == "E0110") {
            // D278: import the module the workspace knows under the written path.
            std::optional<std::string> written;
            for (const auto* prefix :
                 {"unknown module alias ", "unknown or unimported module path "}) {
                written = quoted_after(message, prefix);
                if (written) {
                    break;
                }
            }
            const auto index = current_workspace();
            if (!written || written->empty() || !index || !root) {
                continue;
            }
            for (size_t dot = written->find('.'); dot != std::string::npos;
                 dot = written->find('.', dot + 2)) {
                written->replace(dot, 1, "::");
            }
            std::set<std::string> paths;
            for (const auto& symbol : index->symbols) {
                if (symbol.module.empty() || symbol.module == root->module.name) {
                    continue;
                }
                const auto path = import_module_path(symbol.module, symbol.package_entry);
                if (path && *path == *written) {
                    paths.insert(*path);
                }
            }
            const auto place = import_insertion(text, analysis->imports);
            for (const auto& path : paths) {
                action("Import " + path, source.path, text,
                       {{Span{place.at, place.at}, place.line("import " + path + ';')}},
                       paths.size() == 1);
            }
        } else if (diagnostic.code == "E0102" && message.starts_with("expected ") &&
                   message.ends_with("; use an explicit checked 'as' conversion")) {
            // D278: a numeric mismatch gets the conversion the message asks for.
            const auto found = message.find(", found ");
            const auto width =
                found == std::string::npos ? std::string() : message.substr(9, found - 9);
            if (!plain_identifier(width) || span.end > text.size() || span.end <= span.start) {
                continue;
            }
            // Mechanical only for a whole primary expression (a name, member path or call) that
            // is the entire right-hand side / argument: a binary operand's span covers just the
            // operand, so `as` there would change the arithmetic.
            const auto written = text.substr(span.start, span.end - span.start);
            int depth = 0;
            bool primary = identifier_char(written.front());
            for (const char c : written) {
                depth += (c == '(' || c == '[') - (c == ')' || c == ']');
                primary = primary && depth >= 0 &&
                          (identifier_char(c) ||
                           std::string_view(".:()[], ").find(c) != std::string_view::npos);
            }
            primary =
                primary && depth == 0 &&
                (identifier_char(written.back()) || written.back() == ')' || written.back() == ']');
            auto before = span.start;
            while (before > 0 && std::isspace(static_cast<unsigned char>(text[before - 1]))) {
                --before;
            }
            auto after = span.end;
            while (after < text.size() && std::isspace(static_cast<unsigned char>(text[after]))) {
                ++after;
            }
            const bool opens =
                before > 0 &&
                (std::string_view("=(,[:").find(text[before - 1]) != std::string_view::npos ||
                 (before >= 6 && text.compare(before - 6, 6, "return") == 0));
            const bool closes = after < text.size() && std::string_view(";,)]}").find(
                                                           text[after]) != std::string_view::npos;
            const bool compared =
                before > 1 && text[before - 1] == '=' &&
                std::string_view("=!<>").find(text[before - 2]) != std::string_view::npos;
            if (!primary || !opens || !closes || compared) {
                continue;
            }
            action("Convert to " + width + " with 'as'", source.path, text,
                   {{Span{span.end, span.end}, " as " + width}}, true);
        } else if (diagnostic.code == "E0311" && span.start < span.end) {
            // The arm span runs to its trailing comma; an arm alone on its line(s) takes the
            // whole lines with it.
            auto start = span.start;
            auto end = span.end;
            while (end < text.size() && (text[end] == ' ' || text[end] == '\t')) {
                ++end;
            }
            auto line_start = start;
            while (line_start > 0 &&
                   (text[line_start - 1] == ' ' || text[line_start - 1] == '\t')) {
                --line_start;
            }
            const bool own_line_before = line_start == 0 || text[line_start - 1] == '\n';
            size_t line_after = end;
            // A trailing block comment closed on the same line (`.a => 1, /* why */`) belongs
            // to the arm's line too; one spanning lines stays.
            while (own_line_before && text.compare(line_after, 2, "/*") == 0) {
                const auto close = text.find("*/", line_after + 2);
                if (close == std::string::npos || text.find_first_of("\r\n", line_after) < close) {
                    break;
                }
                line_after = close + 2;
                while (line_after < text.size() &&
                       (text[line_after] == ' ' || text[line_after] == '\t')) {
                    ++line_after;
                }
            }
            // A trailing line comment (`.a => 1, // why`) belongs to the arm's line.
            if (own_line_before && text.compare(line_after, 2, "//") == 0) {
                while (line_after < text.size() && text[line_after] != '\n' &&
                       text[line_after] != '\r') {
                    ++line_after;
                }
            }
            if (line_after < text.size() && text[line_after] == '\r') {
                ++line_after;
            }
            const bool own_line_after = line_after >= text.size() || text[line_after] == '\n';
            if (own_line_before && own_line_after) {
                const std::string_view indent(text.data() + line_start, start - line_start);
                start = line_start;
                end = std::min(text.size(), line_after + 1);
                // `//` comment lines right above the arm (no blank line between) describe it:
                // they go too (D356). Only lines at the arm's own indent that are not code: a
                // commented-out arm (`// .b => 2,`) or a less-indented note stays (D359).
                while (start > 0) {
                    const size_t newline = start - 1;
                    size_t begin = newline;
                    while (begin > 0 && text[begin - 1] != '\n') {
                        --begin;
                    }
                    size_t first = begin;
                    while (first < newline && (text[first] == ' ' || text[first] == '\t')) {
                        ++first;
                    }
                    // c-debt-batch1: a one-line `/* note */` (the whole line) counts too.
                    std::string_view content(text.data() + first, newline - first);
                    while (!content.empty() && (content.back() == '\r' || content.back() == ' ' ||
                                                content.back() == '\t')) {
                        content.remove_suffix(1);
                    }
                    const bool block_line = content.size() >= 4 && content.starts_with("/*") &&
                                            content.ends_with("*/") &&
                                            content.find("*/") == content.size() - 2;
                    if ((!content.starts_with("//") && !block_line) ||
                        std::string_view(text.data() + begin, first - begin) != indent ||
                        content.find("=>") != std::string_view::npos) {
                        break;
                    }
                    start = begin;
                }
            } else if (own_line_after) {
                // The last arm on a line shared with another arm: the spacing before it goes,
                // so no trailing whitespace is left (D356).
                start = line_start;
            }
            action("Remove the unreachable match arm", source.path, text, {{Span{start, end}, ""}},
                   true);
        } else if (diagnostic.code == "E0412" && root && analysis->program &&
                   message.find(" is missing method '") != std::string::npos) {
            // IS1 C3: `S impl I is missing method 'm'; define `fn S.m`` -> a stub of the
            // requirement's signature (Self -> S; `Self.Name` kept: it resolves in `fn S.m`),
            // after the declaration holding the list (or the statement).
            const auto impl = message.find(" impl ");
            const auto missing = message.find(" is missing method '");
            const auto define = message.find("define `fn ");
            const auto name = quoted_after(message.substr(missing + 1), "is missing method ");
            if (impl == std::string::npos || impl > missing || !name) {
                continue;
            }
            const auto path = message.substr(impl + 6, missing - impl - 6);
            std::string owner;
            if (define != std::string::npos) {
                const auto owner_end = message.rfind('.' + *name + '`');
                if (owner_end == std::string::npos || owner_end < define + 11) {
                    continue;
                }
                owner = message.substr(define + 11, owner_end - define - 11);
            } else {
                // c-debt-batch6: a statement's message (`u32 impl Hash is missing method 'h'`)
                // names no `fn` hint; the owner is the statement's target as spelled.
                // c-debt-batch7: only a plain or `a::B` path target has a `fn Owner.m` form;
                // a compound (`[4]u8`, `&T`) or generic instance (`Holder<u8>`) target gets no
                // stub, and blanks in a path spelling are dropped. A target glued to the
                // code before it means the parser recovered (`[4]u8 impl Hash;` -> E0003 + a
                // `u8` statement): no stub for the recovered tail either.
                // c-debt-batch8: the statement may share its line with earlier code
                // (`interface Hash {..} u32 impl Hash;`): the text before the target only has
                // to end an item (`;`, `}`, a block comment) or a line.
                for (const auto& c : root->module.conformances) {
                    if (c.statement && c.span.start <= span.start && span.start < c.span.end &&
                        c.target_span.start < c.target_span.end &&
                        c.target_span.end <= text.size()) {
                        owner.clear();
                        auto before = c.target_span.start;
                        while (before > 0 && (text[before - 1] == ' ' || text[before - 1] == '\t' ||
                                              text[before - 1] == '\r')) {
                            --before;
                        }
                        const bool item_start =
                            before == 0 || text[before - 1] == '\n' || text[before - 1] == ';' ||
                            text[before - 1] == '}' ||
                            (before >= 2 && text[before - 1] == '/' && text[before - 2] == '*');
                        if (!item_start || c.target.form != Type::Named ||
                            (c.target.args && !c.target.args->empty())) {
                            continue;
                        }
                        for (const char ch : std::string_view(text).substr(
                                 c.target_span.start, c.target_span.end - c.target_span.start)) {
                            if (identifier_char(ch) || ch == ':') {
                                owner += ch;
                            } else if (!std::isspace(static_cast<unsigned char>(ch))) {
                                owner.clear();
                                break;
                            }
                        }
                    }
                }
                if (owner.empty()) {
                    continue;
                }
            }
            const Unit* home = root;
            auto interface_name = path.substr(0, path.find('<'));
            if (const auto dot = interface_name.rfind('.'); dot != std::string::npos) {
                home = exact_unit(*analysis->program, *root, interface_name.substr(0, dot));
                interface_name.erase(0, dot + 1);
            }
            const Function* requirement = nullptr;
            const Interface* declared = nullptr;
            for (const auto& interface : home ? home->module.interfaces : root->module.interfaces) {
                if (home && interface.name == interface_name) {
                    for (const auto& r : interface.requirements) {
                        if (r.name == *name) {
                            requirement = &r;
                            declared = &interface;
                        }
                    }
                }
            }
            if (!requirement) {
                continue;
            }
            const auto& their = home->source->text;
            const auto begin = their.rfind("fn", requirement->span.start + 2);
            const auto end = begin == std::string::npos ? begin : their.find(';', begin);
            if (end == std::string::npos) {
                continue;
            }
            auto signature = their.substr(begin, end - begin);
            // The name right after `fn` + blanks (is1-c3 review: `find` hit `fn` itself for
            // a requirement named `f` / `n`).
            auto named = size_t{2};
            while (named < signature.size() &&
                   std::isspace(static_cast<unsigned char>(signature[named]))) {
                ++named;
            }
            if (signature.compare(named, name->size(), *name) != 0 ||
                (named + name->size() < signature.size() &&
                 identifier_char(signature[named + name->size()]))) {
                continue;
            }
            // The generics substitute on the part after the name, before `owner.` goes in
            // (is1-c3b review: a struct named `T` + `interface Into<T>` gave `fn u8.f`).
            auto tail = signature.substr(named + name->size());
            signature.resize(named + name->size());
            // Whole-word `from` -> `to` in `in` (`from.Name` projections kept when
            // `keep_dotted`). `types_only` skips a parameter name (word then `:` not `::`)
            // and a member after `.`.
            const auto substitute = [&](std::string& in, const std::string& from,
                                        const std::string& to, bool keep_dotted, bool types_only) {
                for (auto at = in.find(from); at != std::string::npos; at = in.find(from, at + 1)) {
                    const auto after = at + from.size();
                    const bool word_start = at == 0 || !identifier_char(in[at - 1]);
                    const bool word_end = after >= in.size() || !identifier_char(in[after]);
                    if (!word_start || !word_end ||
                        (keep_dotted && after < in.size() && in[after] == '.')) {
                        continue;
                    }
                    if (types_only) {
                        auto next = after;
                        while (next < in.size() &&
                               std::isspace(static_cast<unsigned char>(in[next]))) {
                            ++next;
                        }
                        const bool parameter = next < in.size() && in[next] == ':' &&
                                               (next + 1 >= in.size() || in[next + 1] != ':');
                        if (parameter || (at > 0 && in[at - 1] == '.')) {
                            continue;
                        }
                    }
                    in.replace(at, from.size(), to);
                    at += to.size() - 1;
                }
            };
            // The interface's type parameters -> the conformance's arguments (is1-c3
            // review: `Into<T>`'s stub kept `T`). The message names the bare interface, so
            // the arguments come from the list item / statement as spelled; split at
            // top-level commas.
            std::string spelled = path;
            // The item holding the diagnostic (its span starts at `unsafe` for an
            // `unsafe I<A>` item, so match on c.span; is1-c3b review).
            for (const auto& c : root->module.conformances) {
                if (c.span.start <= span.start && span.start < c.span.end &&
                    c.interface_span.start <= c.interface_span.end &&
                    c.interface_span.end <= text.size()) {
                    spelled = text.substr(c.interface_span.start,
                                          c.interface_span.end - c.interface_span.start);
                }
            }
            if (const auto open = spelled.find('<'); declared && !declared->generics.empty() &&
                                                     open != std::string::npos &&
                                                     spelled.back() == '>') {
                const std::string_view list = spelled;
                std::vector<std::string> arguments;
                size_t depth = 0, item_start = open + 1;
                for (size_t i = item_start; i + 1 < list.size(); ++i) {
                    if (list[i] == '<' || list[i] == '(' || list[i] == '[') {
                        ++depth;
                    } else if ((list[i] == '>' || list[i] == ')' || list[i] == ']') && depth) {
                        --depth;
                    } else if (list[i] == ',' && depth == 0) {
                        arguments.push_back(trimmed(list.substr(item_start, i - item_start)));
                        item_start = i + 1;
                    }
                }
                arguments.push_back(trimmed(list.substr(item_start, list.size() - 1 - item_start)));
                if (arguments.size() == declared->generics.size()) {
                    // Placeholders first so `<A, B>` -> `<B, A>` does not chain.
                    for (size_t i = 0; i < arguments.size(); ++i) {
                        substitute(tail, declared->generics[i].name,
                                   "\x01" + std::to_string(i) + "\x02", false, true);
                    }
                    for (size_t i = 0; i < arguments.size(); ++i) {
                        const auto mark = "\x01" + std::to_string(i) + "\x02";
                        for (auto at = tail.find(mark); at != std::string::npos;
                             at = tail.find(mark, at + arguments[i].size())) {
                            tail.replace(at, mark.size(), arguments[i]);
                        }
                    }
                }
            }
            signature.insert(named, owner + ".");
            signature += tail;
            substitute(signature, "Self", owner, true, false);
            // After the struct / enum whose list holds the item, else after the statement.
            size_t at = std::string::npos;
            for (const auto& s : root->module.structures) {
                if (s.span.start <= span.start && span.end <= s.span.end) {
                    at = s.span.end;
                }
            }
            for (const auto& e : root->module.enumerations) {
                if (e.span.start <= span.start && span.end <= e.span.end) {
                    at = e.span.end;
                }
            }
            if (at == std::string::npos) {
                const auto semicolon = text.find(';', span.end);
                at = semicolon == std::string::npos ? text.size() : semicolon + 1;
            }
            action("Add `fn " + owner + "." + *name + "` stub", source.path, text,
                   {{Span{at, at}, "\n\n" + signature + " {\n}"}}, true);
        } else if (diagnostic.code == "E0419" && span.start < span.end && span.end <= text.size() &&
                   text[span.start] == '<' && text[span.end - 1] == '>') {
            // IS1 A8 (D727): a generic owner's params are implicit; drop the written `<..>`.
            action("Remove the owner's parameters", source.path, text,
                   {{Span{span.start, span.end}, ""}}, true);
        } else if (diagnostic.code == "E0006") {
            action("Close the block comment", source.path, text,
                   {{Span{text.size(), text.size()}, "*/"}}, true);
        } else if (diagnostic.code == "E0111" && analysis->program) {
            const auto private_to = message.find(" is private to module ");
            if (private_to == std::string::npos) {
                continue;
            }
            const auto module = message.substr(private_to + 22);
            std::optional<std::string> name;
            for (const auto* prefix : {"function ", "type ", "enum ", "constant "}) {
                name = quoted_after(message, prefix);
                if (name) {
                    break;
                }
            }
            if (!name) {
                continue;
            }
            // The message spells the name as written (`helper.helper`): keep the member.
            if (const auto last = name->find_last_of(".:"); last != std::string::npos) {
                name->erase(0, last + 1);
            }
            if (!plain_identifier(*name)) {
                continue;
            }
            for (const auto& unit : analysis->program->units) {
                // The message spells the module with `::` (D277): `p_<id>::a::b` for `p_<id>.a.b`.
                auto spelled = unit->module.name;
                for (size_t dot = spelled.find('.'); dot != std::string::npos;
                     dot = spelled.find('.', dot + 2)) {
                    spelled.replace(dot, 1, "::");
                }
                if (unit->module.name != module && spelled != module) {
                    continue;
                }
                std::optional<Span> declaration;
                for (const auto& function : unit->module.functions) {
                    if (function.name == *name && !function.public_symbol) {
                        declaration = function.span;
                    }
                }
                for (const auto& structure : unit->module.structures) {
                    if (structure.name == *name && !structure.public_symbol) {
                        declaration = structure.span;
                    }
                }
                for (const auto& enumeration : unit->module.enumerations) {
                    if (enumeration.name == *name && !enumeration.public_symbol) {
                        declaration = enumeration.span;
                    }
                }
                for (const auto& constant : unit->module.constants) {
                    if (constant.name == *name && !constant.public_symbol) {
                        declaration = constant.span;
                    }
                }
                for (const auto& alias : unit->module.aliases) {
                    if (alias.name == *name && !alias.public_symbol) {
                        declaration = alias.span;
                    }
                }
                const auto& unit_text = unit->source->text;
                const auto key = path_key(fs::path(unit->source->path));
                if (!declaration || declaration->start >= unit_text.size() || !editable(key)) {
                    break;
                }
                // The declaration keyword starts its line (after indentation).
                auto at = declaration->start;
                while (at > 0 && unit_text[at - 1] != '\n') {
                    --at;
                }
                const auto blanks = [&] {
                    while (at < unit_text.size() &&
                           std::isspace(static_cast<unsigned char>(unit_text[at]))) {
                        ++at;
                    }
                };
                blanks();
                // `pub` goes after leading annotations (`@target::os("linux") fn f`), never
                // before the `@` (c-debt-batch2).
                // The declaration span starts at its first annotation.
                while (at < std::min(declaration->end, unit_text.size()) && unit_text[at] == '@') {
                    ++at;
                    while (at < unit_text.size() &&
                           (identifier_char(unit_text[at]) || unit_text[at] == ':')) {
                        ++at;
                    }
                    if (at < unit_text.size() && unit_text[at] == '(') {
                        size_t depth = 0;
                        for (bool quoted = false; at < unit_text.size(); ++at) {
                            const char c = unit_text[at];
                            if (quoted) {
                                if (c == '\\') {
                                    ++at;
                                } else if (c == '"') {
                                    quoted = false;
                                }
                            } else if (c == '"') {
                                quoted = true;
                            } else if (c == '(') {
                                ++depth;
                            } else if (c == ')' && --depth == 0) {
                                ++at;
                                break;
                            }
                        }
                    }
                    blanks();
                }
                action("Make '" + *name + "' public", unit->source->path, unit_text,
                       {{Span{at, at}, "pub "}}, true);
                break;
            }
        }
    }
    // Doc-check warnings of the open file (D347, D377): W0701 turns the stray `///` block into
    // plain `//` comments; a tag the check rejects (W0703 @returns on nothing, W0707 unknown
    // tag, E0702 bad @param) is removed with its continuation lines (the `///` lines up to the
    // next tag or the block end, as the doc parser groups them).
    const auto line_start = [&](size_t at) {
        while (at > 0 && text[at - 1] != '\n') {
            --at;
        }
        return at;
    };
    const auto first_non_blank = [&](size_t at) {
        while (at < text.size() && (text[at] == ' ' || text[at] == '\t')) {
            ++at;
        }
        return at;
    };
    for (const auto& warning : source.warnings) {
        const auto span = warning.span;
        if (span.end < *from || span.start > *to || span.end > text.size() ||
            span.start >= span.end) {
            continue;
        }
        if (warning.code == "W0920" && warning.fix) {
            action("Rewrite as a range `for`", source.path, text, {{span, *warning.fix}}, true);
        } else if (warning.code == "W0922" && warning.fix) {
            // D1105: a flat unused import goes with its line when it stands alone on it.
            auto removed = span;
            const auto start = line_start(span.start);
            auto end = span.end;
            while (end < text.size() &&
                   (text[end] == ' ' || text[end] == '\t' || text[end] == '\r')) {
                ++end;
            }
            if (first_non_blank(start) == span.start && (end == text.size() || text[end] == '\n')) {
                removed = {start, end == text.size() ? end : end + 1};
            }
            action("Remove unused import", source.path, text, {{removed, *warning.fix}}, true);
        } else if (warning.code == "W0701") {
            std::vector<std::pair<Span, std::string>> edits;
            for (auto at = span.start; at < span.end;) {
                const auto mark = first_non_blank(at);
                if (text.compare(mark, 3, "///") == 0) {
                    edits.push_back({Span{mark, mark + 3}, "//"});
                }
                const auto next = text.find('\n', mark);
                if (next == std::string::npos) {
                    break;
                }
                at = next + 1;
            }
            if (!edits.empty()) {
                action("Make it a plain comment", source.path, text, std::move(edits), true);
            }
        } else if (warning.code == "W0703" || warning.code == "W0707" || warning.code == "E0702") {
            const auto start = line_start(span.start);
            const auto own = first_non_blank(start);
            if (text.compare(own, 3, "///") != 0) {
                continue; // a tag not at the start of its doc line: leave it
            }
            auto end = text.find('\n', span.start);
            end = end == std::string::npos ? text.size() : end + 1;
            bool fence = false;
            while (end < text.size()) {
                const auto mark = first_non_blank(end);
                if (text.compare(mark, 3, "///") != 0) {
                    break; // the block ends
                }
                auto rest = first_non_blank(mark + 3);
                if (text.compare(rest, 3, "```") == 0) {
                    fence = !fence;
                }
                if (!fence && rest + 1 < text.size() && text[rest] == '@' &&
                    std::isalpha(static_cast<unsigned char>(text[rest + 1]))) {
                    break; // the next tag
                }
                const auto next = text.find('\n', mark);
                end = next == std::string::npos ? text.size() : next + 1;
            }
            const auto tag_end = text.find_first_of(" \t\r\n", span.start);
            const auto tag = text.substr(span.start, std::min(tag_end, span.end) - span.start);
            action("Remove the " + tag + " tag", source.path, text, {{Span{start, end}, ""}}, true);
        }
    }
    return actions;
}
} // namespace crux::lsp
