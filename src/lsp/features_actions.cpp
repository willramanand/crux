// textDocument/codeAction (editor-tooling-r3.md R3c.6, D215, D253): quick fixes computed in the
// server from the document's own analysis (its diagnostics, syntax tree and resolution index)
// plus the workspace index; the client's `context.diagnostics` are never read (Security).
//   - E0310 fill the missing enum match arms;
//   - E0100 import the pub symbol, one action per workspace candidate;
//   - E0104 `let` -> `var` on the binding the immutable place names;
//   - E0204 `from NAME` on an ambiguous returned borrow, one action per borrowed input;
//   - E0205 insert explicit `move` on a noncopyable value;
//   - E0301 `discard` an unhandled Result statement, or propagate with `try` in a `fails` fn;
//   - E0111 make the private declaration `pub` (only inside the workspace roots / open files);
//   - E0108 `return` stub, E0101 start rename, E0110 import the module;
//   - E0102 numeric `as` (D278), `ok(...)`/`err(...)` Result wrap, `&`/`&mut`/`*` ref/deref;
//   - E0412 `fn` / `type` / `const` requirement stubs on list and statement conformances;
//   - E0830 / E0601 wrap enclosing statement in `unsafe { ... }`;
//   - E0311 remove the unreachable / duplicate arm, E0006 close the block comment at EOF (D346);
//   - lint & doc warnings: W0920 range `for`, W0921 redundant cast, W0922 unused import,
//     W0701 `///` -> `//`, W0703 / W0707 / E0702 remove the tag (D377).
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
// True when `keyword` ends at `before` (after skipping whitespace) as a whole word.
bool keyword_before(const std::string& text, size_t at, std::string_view keyword) {
    while (at > 0 && std::isspace(static_cast<unsigned char>(text[at - 1]))) {
        --at;
    }
    const auto n = keyword.size();
    return at >= n && text.compare(at - n, n, keyword) == 0 &&
           (at == n || !identifier_char(text[at - n - 1]));
}
// True when `written` is a self-contained primary/postfix or parenthesized expression, so
// prefix `&`/`&mut`/`*` or suffix `as` cannot bind across an unparenthesized binary/unary op.
bool is_primary_expr(std::string_view written) {
    if (written.empty() || (!identifier_char(written.front()) && written.front() != '(')) {
        return false;
    }
    int depth = 0;
    bool in_quote = false;
    char quote = '\0';
    bool escaped = false;
    for (const char c : written) {
        if (in_quote) {
            if (escaped) {
                escaped = false;
            } else if (c == '\\') {
                escaped = true;
            } else if (c == quote) {
                in_quote = false;
            }
            continue;
        }
        if (depth > 0 && (c == '"' || c == '\'')) {
            in_quote = true;
            quote = c;
            continue;
        }
        depth += (c == '(' || c == '[') - (c == ')' || c == ']');
        if (depth < 0) {
            return false;
        }
        if (depth == 0 && !identifier_char(c) &&
            std::string_view(".:()[]").find(c) == std::string_view::npos) {
            return false;
        }
    }
    return depth == 0 && !in_quote &&
           (identifier_char(written.back()) || written.back() == ')' || written.back() == ']');
}
// Strip `"Alias (= Actual)"` wrapper produced by checker's `display(type)`.
std::string_view unwrap_alias(std::string_view type) {
    if (type.ends_with(')')) {
        if (const auto eq = type.find(" (= "); eq != std::string_view::npos) {
            return type.substr(eq + 4, type.size() - eq - 5);
        }
    }
    return type;
}
// Split `"expected <TARGET>, found <FOUND>[; <advice>]"` into `(target, found)`.
std::optional<std::pair<std::string_view, std::string_view>>
parse_expected_found(std::string_view message) {
    if (!message.starts_with("expected ")) {
        return std::nullopt;
    }
    const auto found_pos = message.find(", found ");
    if (found_pos == std::string_view::npos || found_pos < 9) {
        return std::nullopt;
    }
    auto expected_t = message.substr(9, found_pos - 9);
    auto found_t = message.substr(found_pos + 8);
    int depth = 0;
    for (size_t i = 0; i + 1 < found_t.size(); ++i) {
        const char c = found_t[i];
        if (c == '<' || c == '(' || c == '[') {
            ++depth;
        } else if ((c == '>' || c == ')' || c == ']') && depth > 0) {
            --depth;
        } else if (depth == 0 && c == ';' && found_t[i + 1] == ' ') {
            found_t = found_t.substr(0, i);
            break;
        }
    }
    return std::pair{unwrap_alias(expected_t), unwrap_alias(found_t)};
}
// Split `"Result<T, E>"` into `(T, E)` at top-level comma.
std::optional<std::pair<std::string_view, std::string_view>>
split_result_type(std::string_view type) {
    if (!type.starts_with("Result<") || !type.ends_with('>')) {
        return std::nullopt;
    }
    const auto inner = type.substr(7, type.size() - 8);
    int depth = 0;
    for (size_t i = 0; i < inner.size(); ++i) {
        const char c = inner[i];
        if (c == '<' || c == '(' || c == '[') {
            ++depth;
        } else if ((c == '>' || c == ')' || c == ']') && depth > 0) {
            --depth;
        } else if (c == ',' && depth == 0) {
            auto ok_t = inner.substr(0, i);
            auto err_t = inner.substr(i + 1);
            while (!ok_t.empty() && std::isspace(static_cast<unsigned char>(ok_t.back()))) {
                ok_t.remove_suffix(1);
            }
            while (!err_t.empty() && std::isspace(static_cast<unsigned char>(err_t.front()))) {
                err_t.remove_prefix(1);
            }
            if (!ok_t.empty() && !err_t.empty()) {
                return std::pair{ok_t, err_t};
            }
            return std::nullopt;
        }
    }
    return std::nullopt;
}
bool is_plain_int_literal(std::string_view s) {
    if (s.empty()) {
        return false;
    }
    size_t i = 0;
    bool hex = false;
    if (s.starts_with("0x") || s.starts_with("0b")) {
        hex = s[1] == 'x';
        i = 2;
        if (i == s.size()) {
            return false;
        }
    }
    for (; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '_') {
            continue;
        }
        const bool ok =
            (c >= '0' && c <= '9') || (hex && ((c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')));
        if (!ok) {
            return false;
        }
    }
    return true;
}
bool is_int_type_name(std::string_view t) {
    return t == "i8" || t == "i16" || t == "i32" || t == "i64" || t == "i128" || t == "isize" ||
           t == "u8" || t == "u16" || t == "u32" || t == "u64" || t == "u128" || t == "usize";
}
struct EnclosingStmt {
    const Function* function = nullptr;
    const Stmt* stmt = nullptr;
    bool in_unsafe = false;
};
std::optional<EnclosingStmt> find_enclosing_stmt(const Stmt* s, Span target, bool in_unsafe,
                                                 const std::string& text);
std::optional<EnclosingStmt> find_enclosing_stmt_in_expr(const Expr* e, Span target, bool in_unsafe,
                                                         const std::string& text) {
    if (!e) {
        return std::nullopt;
    }
    for (const auto& arg : e->args) {
        if (auto found = find_enclosing_stmt_in_expr(arg.get(), target, in_unsafe, text)) {
            return found;
        }
    }
    for (const auto& arm : e->arms) {
        if (auto found = find_enclosing_stmt_in_expr(arm->guard.get(), target, in_unsafe, text)) {
            return found;
        }
        if (auto found = find_enclosing_stmt_in_expr(arm->expr.get(), target, in_unsafe, text)) {
            return found;
        }
        if (auto found = find_enclosing_stmt(arm->body.get(), target, in_unsafe, text)) {
            return found;
        }
    }
    return std::nullopt;
}
// Innermost wrappable statement enclosing `target`, skipping synthetic parser wrappers.
std::optional<EnclosingStmt> find_enclosing_stmt(const Stmt* s, Span target, bool in_unsafe,
                                                 const std::string& text) {
    if (!s || target.start < s->span.start || target.end > s->span.end || s->destructure_part ||
        s->destructure_end || (s->kind == Stmt::Binding && s->name.starts_with('$'))) {
        return std::nullopt;
    }
    const bool next_unsafe = in_unsafe || s->unsafe_block;
    if (s->range_for || s->for_in) {
        if (!s->statements.empty() && s->statements.back() && s->statements.back()->body &&
            !s->statements.back()->body->statements.empty()) {
            const auto* user = s->statements.back()->body->statements.back().get();
            if (auto found = find_enclosing_stmt(user, target, next_unsafe, text)) {
                return found;
            }
        }
        return EnclosingStmt{nullptr, s, next_unsafe};
    }
    if (s->kind == Stmt::Block) {
        for (const auto& child : s->statements) {
            if (auto found = find_enclosing_stmt(child.get(), target, next_unsafe, text)) {
                return found;
            }
        }
        return std::nullopt;
    }
    if (s->kind == Stmt::If || s->kind == Stmt::IfLet || s->kind == Stmt::While ||
        s->kind == Stmt::For || s->kind == Stmt::ConstFor) {
        for (const auto* branch : {s->body.get(), s->otherwise.get()}) {
            if (auto found = find_enclosing_stmt(branch, target, next_unsafe, text)) {
                return found;
            }
        }
        return EnclosingStmt{nullptr, s, next_unsafe};
    }
    if (s->kind == Stmt::Match) {
        if (auto found = find_enclosing_stmt_in_expr(s->expr.get(), target, next_unsafe, text)) {
            return found;
        }
        const bool synthetic_while_if_let = s->if_let_pattern && s->span.start + 3 <= text.size() &&
                                            text.compare(s->span.start, 3, "let") == 0;
        if (synthetic_while_if_let) {
            return std::nullopt;
        }
        return EnclosingStmt{nullptr, s, next_unsafe};
    }
    for (const auto* e : {s->expr.get(), s->condition.get(), s->place.get()}) {
        if (auto found = find_enclosing_stmt_in_expr(e, target, next_unsafe, text)) {
            return found;
        }
    }
    const bool tail_expr =
        s->kind == Stmt::Expression &&
        (s->span.end == 0 || s->span.end > text.size() || text[s->span.end - 1] != ';');
    if (tail_expr) {
        return std::nullopt;
    }
    return EnclosingStmt{nullptr, s, next_unsafe};
}
std::optional<EnclosingStmt> find_stmt_in_module(const Module& module, Span target,
                                                 const std::string& text) {
    for (const auto& function : module.functions) {
        if (auto found = find_enclosing_stmt(function.body.get(), target, false, text)) {
            found->function = &function;
            return found;
        }
    }
    return std::nullopt;
}
std::string assoc_const_zero(const Type& t) {
    if (t.form == Type::Optional) {
        return "null";
    }
    if (t.form == Type::Named) {
        if (t.name == "bool") {
            return "false";
        }
        if (t.character()) {
            return "'a'";
        }
        if (t.integer()) {
            return "0";
        }
        if (t.floating()) {
            return "0.0";
        }
        if (t.string_view()) {
            return "\"\"";
        }
    }
    return "...";
}
std::vector<std::pair<Span, std::string>> unsafe_wrap_edits(const std::string& text,
                                                            Span stmt_span) {
    const std::string_view stmt(text.data() + stmt_span.start, stmt_span.end - stmt_span.start);
    if (stmt.find('\n') == std::string_view::npos) {
        return {{Span{stmt_span.start, stmt_span.start}, "unsafe { "},
                {Span{stmt_span.end, stmt_span.end}, " }"}};
    }
    const auto indent = line_indent(text, stmt_span.start);
    std::vector<std::pair<Span, std::string>> edits;
    edits.push_back({Span{stmt_span.start, stmt_span.start}, "unsafe {\n" + indent + "    "});
    for (size_t i = stmt_span.start; i < stmt_span.end; ++i) {
        if (text[i] == '\n') {
            const size_t next = i + 1;
            if (next < stmt_span.end && text[next] != '\n' && text[next] != '\r') {
                edits.push_back({Span{next, next}, "    "});
            }
        }
    }
    edits.push_back({Span{stmt_span.end, stmt_span.end}, "\n" + indent + "}"});
    return edits;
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
        } else if (diagnostic.code == "E0205" && span.start < span.end && span.end <= text.size() &&
                   (message == "an existing noncopyable value requires explicit move" ||
                    message.starts_with("noncopyable field requires explicit `move`"))) {
            const std::string_view written(text.data() + span.start, span.end - span.start);
            const bool already_moved =
                keyword_before(text, span.start, "move") ||
                (written.starts_with("move") && written.size() > 4 && !identifier_char(written[4]));
            if (!already_moved && text[span.start] != '*') {
                action("Insert explicit 'move'", source.path, text,
                       {{Span{span.start, span.start}, "move "}}, true);
            }
        } else if (diagnostic.code == "E0301" && root && span.start < span.end &&
                   span.end <= text.size() &&
                   (message ==
                        "a result must be handled, propagated, returned, or explicitly discarded" ||
                    message ==
                        "the result of this match must be handled or explicitly discarded")) {
            const auto found = find_stmt_in_module(root->module, span, text);
            if (!found || !found->function || !found->stmt ||
                found->stmt->span.start != span.start || found->stmt->span.end != span.end ||
                (found->stmt->kind != Stmt::Expression && found->stmt->kind != Stmt::Match) ||
                (found->stmt->expr && found->stmt->expr->yield_value) ||
                keyword_before(text, span.start, "discard") ||
                keyword_before(text, span.start, "try")) {
                continue;
            }
            const bool needs_semi = found->stmt->kind == Stmt::Match && text[span.end - 1] != ';';
            const bool can_try = found->function->result.form == Type::Result &&
                                 found->function->result.error && found->stmt->expr &&
                                 found->stmt->expr->type.form == Type::Result;
            if (can_try) {
                std::vector<std::pair<Span, std::string>> try_edits{
                    {Span{span.start, span.start}, "try "}};
                if (needs_semi) {
                    try_edits.push_back({Span{span.end, span.end}, ";"});
                }
                action("Propagate error with 'try'", source.path, text, std::move(try_edits), true);
            }
            std::vector<std::pair<Span, std::string>> discard_edits{
                {Span{span.start, span.start}, "discard "}};
            if (needs_semi) {
                discard_edits.push_back({Span{span.end, span.end}, ";"});
            }
            action("Discard the result", source.path, text, std::move(discard_edits), !can_try);
        } else if ((diagnostic.code == "E0830" || diagnostic.code == "E0601") && root &&
                   message.find("requires an `unsafe { }` block") != std::string::npos) {
            const auto found = find_stmt_in_module(root->module, span, text);
            if (!found || !found->stmt || found->in_unsafe) {
                continue;
            }
            const auto stmt_span = found->stmt->span;
            if (stmt_span.start >= stmt_span.end || stmt_span.end > text.size()) {
                continue;
            }
            const std::string_view stmt_view(text.data() + stmt_span.start,
                                             stmt_span.end - stmt_span.start);
            if (stmt_view.starts_with("unsafe") && stmt_view.size() > 6 &&
                !identifier_char(stmt_view[6])) {
                continue;
            }
            auto before = stmt_span.start;
            while (before > 0 && std::isspace(static_cast<unsigned char>(text[before - 1]))) {
                --before;
            }
            if (before > 0 && text[before - 1] == '{' &&
                keyword_before(text, before - 1, "unsafe")) {
                continue;
            }
            action("Wrap statement in 'unsafe { ... }'", source.path, text,
                   unsafe_wrap_edits(text, stmt_span), true);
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
            if (keyword_before(text, at - 3, "if") || keyword_before(text, at - 3, "while")) {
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
        } else if (diagnostic.code == "E0102" && span.start < span.end && span.end <= text.size()) {
            const std::string_view written(text.data() + span.start, span.end - span.start);
            if (message == "results are constructed with ok(...) or err(...)" && root &&
                analysis->program && analysis->program->enumerations) {
                const auto found = find_stmt_in_module(root->module, span, text);
                if (found && found->function && found->stmt && found->stmt->kind == Stmt::Return &&
                    found->function->result.form == Type::Result &&
                    found->function->result.element && found->function->result.error) {
                    const auto matches_variant = [&](const Type& t) {
                        if (t.form != Type::Named) {
                            return false;
                        }
                        const auto it = analysis->program->enumerations->find(t.name);
                        const auto dot = written.rfind('.');
                        if (it == analysis->program->enumerations->end() ||
                            dot == std::string_view::npos) {
                            return false;
                        }
                        if (dot > 0) {
                            auto enum_part = written.substr(0, dot);
                            if (const auto sep = enum_part.rfind("::");
                                sep != std::string_view::npos) {
                                enum_part.remove_prefix(sep + 2);
                            }
                            const auto& full = it->second->name;
                            const auto short_pos = full.rfind('.');
                            const std::string_view short_name =
                                short_pos == std::string::npos
                                    ? std::string_view(full)
                                    : std::string_view(full).substr(short_pos + 1);
                            if (enum_part != short_name) {
                                return false;
                            }
                        }
                        auto var_part = written.substr(dot + 1);
                        if (const auto brace = var_part.find('{');
                            brace != std::string_view::npos) {
                            var_part = var_part.substr(0, brace);
                        }
                        while (!var_part.empty() &&
                               std::isspace(static_cast<unsigned char>(var_part.back()))) {
                            var_part.remove_suffix(1);
                        }
                        return std::ranges::any_of(it->second->variants, [&](const Variant& v) {
                            return v.name == var_part;
                        });
                    };
                    const bool match_ok = matches_variant(*found->function->result.element);
                    const bool match_err = matches_variant(*found->function->result.error);
                    if (match_ok) {
                        action("Wrap in 'ok(...)'", source.path, text,
                               {{Span{span.start, span.start}, "ok("},
                                {Span{span.end, span.end}, ")"}},
                               !match_err);
                    }
                    if (match_err) {
                        action("Wrap in 'err(...)'", source.path, text,
                               {{Span{span.start, span.start}, "err("},
                                {Span{span.end, span.end}, ")"}},
                               !match_ok);
                    }
                }
                continue;
            }
            const auto types = parse_expected_found(message);
            if (!types) {
                continue;
            }
            const auto [expected_t, found_t] = *types;
            if (const auto res = split_result_type(expected_t)) {
                const auto [ok_t, err_t] = *res;
                const bool match_ok =
                    found_t == ok_t ||
                    (found_t == "i32" && is_plain_int_literal(written) && is_int_type_name(ok_t));
                const bool match_err =
                    found_t == err_t ||
                    (found_t == "i32" && is_plain_int_literal(written) && is_int_type_name(err_t));
                if (match_ok) {
                    action("Wrap in 'ok(...)'", source.path, text,
                           {{Span{span.start, span.start}, "ok("}, {Span{span.end, span.end}, ")"}},
                           !match_err);
                }
                if (match_err) {
                    action(
                        "Wrap in 'err(...)'", source.path, text,
                        {{Span{span.start, span.start}, "err("}, {Span{span.end, span.end}, ")"}},
                        !match_ok);
                }
            } else if (is_primary_expr(written)) {
                auto before = span.start;
                while (before > 0 && std::isspace(static_cast<unsigned char>(text[before - 1]))) {
                    --before;
                }
                auto after = span.end;
                while (after < text.size() &&
                       std::isspace(static_cast<unsigned char>(text[after]))) {
                    ++after;
                }
                const bool prefixed =
                    (before > 0 && (text[before - 1] == '&' || text[before - 1] == '*')) ||
                    keyword_before(text, span.start, "mut");
                const bool postfix_after =
                    after < text.size() && (text[after] == '.' || text[after] == '(' ||
                                            text[after] == '[' || text[after] == ':');
                const bool literal = (written.front() >= '0' && written.front() <= '9') ||
                                     written == "true" || written == "false" || written == "null";
                if (prefixed || postfix_after) {
                    continue;
                }
                if (expected_t.starts_with('&') && !expected_t.starts_with("&mut ") &&
                    expected_t.substr(1) == found_t) {
                    action("Borrow with '&'", source.path, text,
                           {{Span{span.start, span.start}, "&"}}, true);
                } else if (expected_t.starts_with("&mut ") && expected_t.substr(5) == found_t &&
                           !literal && written.back() != ')') {
                    action("Borrow mutably with '&mut'", source.path, text,
                           {{Span{span.start, span.start}, "&mut "}}, true);
                } else if (!literal &&
                           ((found_t.starts_with('&') && !found_t.starts_with("&mut ") &&
                             found_t.substr(1) == expected_t) ||
                            (found_t.starts_with("&mut ") && found_t.substr(5) == expected_t))) {
                    action("Dereference with '*'", source.path, text,
                           {{Span{span.start, span.start}, "*"}}, true);
                }
            }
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
        } else if (diagnostic.code == "E0412" && root && analysis->program) {
            enum class MissingKind { Method, AssocType, AssocConst };
            std::optional<MissingKind> kind;
            size_t missing = std::string::npos;
            std::optional<std::string> name;
            const auto match_missing = [&](std::string_view marker, std::string_view prefix,
                                           MissingKind k) {
                if (const auto pos = message.find(marker); pos != std::string::npos) {
                    kind = k;
                    missing = pos;
                    name = quoted_after(message.substr(pos + 1), prefix);
                    return true;
                }
                return false;
            };
            if (!match_missing(" is missing method '", "is missing method ", MissingKind::Method) &&
                !match_missing(" is missing associated type '", "is missing associated type ",
                               MissingKind::AssocType) &&
                !match_missing(" is missing associated constant '",
                               "is missing associated constant ", MissingKind::AssocConst)) {
                continue;
            }
            const auto impl = message.find(" impl ");
            if (impl == std::string::npos || impl > missing || !name) {
                continue;
            }
            const auto path = message.substr(impl + 6, missing - impl - 6);
            // Statement conformances (`u32 impl Hash;`) validate their target spelling so
            // compound / generic / parser-recovered targets get no stub.
            const ConformanceDecl* matched_stmt = nullptr;
            for (const auto& c : root->module.conformances) {
                if (c.statement && c.span.start <= span.start && span.start < c.span.end &&
                    c.target_span.start < c.target_span.end && c.target_span.end <= text.size()) {
                    matched_stmt = &c;
                }
            }
            std::string owner;
            if (matched_stmt) {
                // c-debt-batch6/7/8: only a plain or `a::B` path target gets a stub;
                // a compound (`[4]u8`, `&T`) or generic instance (`Holder<u8>`) target gets none.
                auto before = matched_stmt->target_span.start;
                while (before > 0 && (text[before - 1] == ' ' || text[before - 1] == '\t' ||
                                      text[before - 1] == '\r')) {
                    --before;
                }
                const bool item_start =
                    before == 0 || text[before - 1] == '\n' || text[before - 1] == ';' ||
                    text[before - 1] == '}' ||
                    (before >= 2 && text[before - 1] == '/' && text[before - 2] == '*');
                if (!item_start || matched_stmt->target.form != Type::Named ||
                    (matched_stmt->target.args && !matched_stmt->target.args->empty())) {
                    continue;
                }
                for (const char ch : std::string_view(text).substr(
                         matched_stmt->target_span.start,
                         matched_stmt->target_span.end - matched_stmt->target_span.start)) {
                    if (identifier_char(ch) || ch == ':') {
                        owner += ch;
                    } else if (!std::isspace(static_cast<unsigned char>(ch))) {
                        owner.clear();
                        break;
                    }
                }
                if (owner.empty()) {
                    continue;
                }
            } else {
                const std::string_view hint_prefix = *kind == MissingKind::Method ? "define `fn "
                                                     : *kind == MissingKind::AssocType
                                                         ? "add `type "
                                                         : "add `const ";
                const auto hint_pos = message.find(hint_prefix);
                if (hint_pos == std::string::npos) {
                    continue;
                }
                const auto owner_start = hint_pos + hint_prefix.size();
                const auto owner_end =
                    *kind == MissingKind::Method      ? message.rfind('.' + *name + '`')
                    : *kind == MissingKind::AssocType ? message.rfind('.' + *name + " = ..;`")
                                                      : message.rfind('.' + *name + ": ");
                if (owner_end == std::string::npos || owner_end <= owner_start) {
                    continue;
                }
                owner = message.substr(owner_start, owner_end - owner_start);
            }
            const Unit* home = root;
            auto interface_name = path.substr(0, path.find('<'));
            if (const auto dot = interface_name.rfind('.'); dot != std::string::npos) {
                home = exact_unit(*analysis->program, *root, interface_name.substr(0, dot));
                interface_name.erase(0, dot + 1);
            }
            const Interface* declared = nullptr;
            for (const auto& interface : home ? home->module.interfaces : root->module.interfaces) {
                if (home && interface.name == interface_name) {
                    declared = &interface;
                    break;
                }
            }
            if (!declared) {
                continue;
            }
            // After the struct / enum whose list holds the item, else after the statement.
            const auto insertion_at = [&]() {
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
                return at;
            };
            if (*kind == MissingKind::AssocType) {
                const bool has_type = std::ranges::any_of(
                    declared->types, [&](const AssociatedType& r) { return r.name == *name; });
                if (!has_type) {
                    continue;
                }
                const auto at = insertion_at();
                action("Add `type " + owner + "." + *name + "` stub", source.path, text,
                       {{Span{at, at}, "\n\ntype " + owner + "." + *name + " = i32;"}}, true);
                continue;
            }
            if (*kind == MissingKind::AssocConst) {
                const AssociatedConst* assoc_const = nullptr;
                for (const auto& r : declared->constants) {
                    if (r.name == *name) {
                        assoc_const = &r;
                        break;
                    }
                }
                if (!assoc_const) {
                    continue;
                }
                const Type& const_type =
                    assoc_const->resolved ? *assoc_const->resolved : assoc_const->type;
                const auto at = insertion_at();
                action("Add `const " + owner + "." + *name + "` stub", source.path, text,
                       {{Span{at, at}, "\n\nconst " + owner + "." + *name + ": " +
                                           display_type(const_type) + " = " +
                                           assoc_const_zero(const_type) + ";"}},
                       true);
                continue;
            }
            const Function* requirement = nullptr;
            for (const auto& r : declared->requirements) {
                if (r.name == *name) {
                    requirement = &r;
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
            const auto at = insertion_at();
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
        } else if (warning.code == "W0921" && warning.fix) {
            action("Remove redundant cast", source.path, text, {{span, *warning.fix}}, true);
        } else if (warning.code == "W0923" && warning.fix) {
            action("Prefix unused variable with '_'", source.path, text, {{span, *warning.fix}},
                   true);
        } else if (warning.code == "W0924" && warning.fix) {
            action("Prefix unused parameter with '_'", source.path, text, {{span, *warning.fix}},
                   true);
        } else if (warning.code == "W0929" && warning.fix) {
            action("Narrow receiver view", source.path, text, {{span, *warning.fix}}, true);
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
    if (root && analysis->program && !analysis->layout.tokens.empty()) {
        const auto& lexed = analysis->layout.tokens;
        for (const auto& f : root->module.functions) {
            if (!f.public_symbol || f.receiver_view_written || !f.inferred_receiver_view.active ||
                f.parameters.empty() || f.span.start >= f.span.end) {
                continue;
            }
            const size_t header_end = f.body ? f.body->span.start : f.span.end;
            if (*to < f.span.start || *from > header_end) {
                continue;
            }
            const size_t search_from = f.parameters[0].span.end;
            auto it = std::partition_point(lexed.begin(), lexed.end(), [&](const crux::Token& t) {
                return t.span.start < search_from;
            });
            if (it == lexed.end() || it->text != ":") {
                continue;
            }
            ++it;
            size_t depth = 0;
            std::optional<size_t> insert_at;
            for (; it != lexed.end() && it->span.start < header_end; ++it) {
                if (depth == 0 && (it->text == "," || it->text == ")")) {
                    break;
                }
                if (it->text == "(" || it->text == "[" || it->text == "<") {
                    ++depth;
                } else if (it->text == ")" || it->text == "]") {
                    if (depth > 0) {
                        --depth;
                    }
                } else if (!it->text.empty() && it->text[0] == '>') {
                    for (char c : it->text) {
                        if (c == '>' && depth > 0) {
                            --depth;
                        } else {
                            break;
                        }
                    }
                }
                insert_at = it->span.end;
            }
            if (!insert_at || *insert_at > text.size()) {
                continue;
            }
            const std::string suffix =
                format_receiver_view(*analysis->program, f, f.inferred_receiver_view);
            if (!suffix.empty()) {
                action("Write inferred receiver view", source.path, text,
                       {{Span{*insert_at, *insert_at}, suffix}}, false);
            }
        }
    }
    return actions;
}
} // namespace crux::lsp
