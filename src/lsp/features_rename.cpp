// textDocument/prepareRename and textDocument/rename (editor-tooling-r3.md R3c.4, D214, D250):
// the site set is the one textDocument/references answers (D247); a rename refuses keywords,
// non-identifiers, names already spelled in an affected scope and declarations outside the
// workspace folders, and answers versioned documentChanges (`changes` for a client without
// workspaceEdit.documentChanges). Builtin type names are refused as new names.
#include "server.hpp"
#include "text_scan.hpp"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace crux::lsp {
namespace {
std::string spelled(const std::string& text, Span span) {
    return span.end <= text.size() && span.start < span.end
               ? text.substr(span.start, span.end - span.start)
               : std::string{};
}
bool blank(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}
bool word(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
           static_cast<unsigned char>(c) >= 0x80;
}
// Comments and text literals come from one lexer-order scan per text per request (text_scan.hpp,
// c-debt-batch3: was a forward scan from byte 0 per probe, O(sites x n)): block comments do not
// nest, `\` escapes in text, char literals ('"') are skipped, so a `/*` inside a line comment or
// a text (`// src/*.cx`) opens nothing (batch 19 review).
// The last token starting at or before `at`, or null.
const ScanToken* token_from(const TextScan& scan, size_t at) {
    auto after =
        std::partition_point(scan.tokens.begin(), scan.tokens.end(),
                             [&](const ScanToken& token) { return token.span.start <= at; });
    return after == scan.tokens.begin() ? nullptr : &*--after;
}
// `at` sits inside a `//` comment, a `/* */` comment or a text literal (batch 18 review:
// `// see import\nm::name()` is no symbol import).
bool in_comment(const TextScan& scan, size_t at) {
    const auto* token = at == 0 ? nullptr : token_from(scan, at - 1);
    return token && (at < token->span.end ||
                     (token->kind == ScanToken::LineComment && at == token->span.end));
}
// The start of the `//` or `/* */` comment holding byte `at`, or npos (code or a text literal).
size_t comment_holding(const TextScan& scan, size_t at) {
    const auto* token = token_from(scan, at);
    return token && token->kind != ScanToken::String && at < token->span.end ? token->span.start
                                                                             : std::string::npos;
}
// `m::name`: the site's own qualifier picks its module, so the bare new name cannot capture it.
// A symbol import (`import m::name;`) binds `name` in the module, so it stays a collision
// unless an alias (`as other`) binds another name.
bool qualified(const std::string& text, const TextScan& scan, Span span) {
    // Blanks and comments before `at` (c-debt-batch2: `import a /*x*/ ::b`), stepping to the
    // comment's start. Lexer-order scan, so `// see a */` + newline is a line comment
    // (c-debt-batch3), not the end of a block comment.
    const auto skip_back = [&](size_t& at) {
        while (true) {
            while (at > 0 && blank(text[at - 1])) {
                --at;
            }
            const auto open = at == 0 ? std::string::npos : comment_holding(scan, at - 1);
            if (open == std::string::npos) {
                return;
            }
            at = open;
        }
    };
    auto at = std::min(span.start, text.size());
    skip_back(at);
    if (at < 2 || text[at - 1] != ':' || text[at - 2] != ':') {
        return false;
    }
    // Walk the path back token by token (`seg :: seg :: `), then the one word before it must be
    // the `import` keyword. A char walk over words / blanks crossed lines and comments, so
    // `// helpers\nimport m::name;` hid the import (batch 17 review).
    auto from = at;
    while (true) {
        from -= 2; // the `::`
        skip_back(from);
        const auto end = from;
        while (from > 0 && word(text[from - 1])) {
            --from;
        }
        if (from == end) {
            return true; // `::` without a segment before it
        }
        skip_back(from);
        if (from < 2 || text[from - 1] != ':' || text[from - 2] != ':') {
            break;
        }
    }
    auto keyword = from;
    while (keyword > 0 && word(text[keyword - 1])) {
        --keyword;
    }
    if (from - keyword != 6 || text.compare(keyword, 6, "import") != 0 ||
        in_comment(scan, keyword)) {
        return true;
    }
    auto after = std::min(span.end, text.size());
    while (after < text.size() && blank(text[after])) {
        ++after;
    }
    return text.compare(after, 2, "as") == 0 && after + 2 < text.size() && !word(text[after + 2]);
}
bool under(const std::string& key, const std::string& folder) {
    return key.starts_with(folder) &&
           (key.size() == folder.size() || key[folder.size()] == '/' || folder.ends_with('/'));
}
} // namespace
// Edits only target open documents or files under the workspace folders ("Security").
bool Server::editable(const std::string& key) const {
    if (documents.contains(key)) {
        return true;
    }
    return std::any_of(folders.begin(), folders.end(),
                       [&](const fs::path& folder) { return under(key, path_key(folder)); });
}
// The declaration (or alias binding) under the cursor, or `failure` set with why not.
std::optional<Server::RenameTarget> Server::rename_target(Document& document, const Json& params) {
    const auto refuse = [&](std::string why) -> std::optional<RenameTarget> {
        failure.emplace(RequestFailed, "cannot rename: " + std::move(why));
        return std::nullopt;
    };
    if (!current(document)) {
        return refuse("the document has no analysis");
    }
    RenameTarget renamed;
    renamed.analysis = document.analysis; // held: waiting for the index may install another
    const auto& analysis = *renamed.analysis;
    const LineIndex lines(analysis.source->text);
    const auto offset = lines.offset(params.get("position"), utf8);
    if (!offset) {
        return refuse("the position is outside the document");
    }
    const auto found = resolve_at(*renamed.analysis, *offset);
    if (!found || found->target.empty() || found->declaration.end <= found->declaration.start) {
        return refuse("no symbol at this position");
    }
    renamed.found = *found;
    renamed.name = spelled(analysis.source->text, found->span);
    std::string declared;
    if (const auto* text = unit_text(analysis, found->target)) {
        declared = spelled(*text, found->declaration);
    }
    if (declared.empty()) {
        return refuse("the declaration's source is not loaded");
    }
    // An `as` alias spells the declaration under another name: renaming it renames only the
    // alias binding and its uses in this module (D214).
    // Only an importable item can be bound under another name. The declaration span should be
    // exactly the name bytes; when it is not (a resolver fallback to the whole item), the
    // spelling comparison says nothing, so refuse rather than edit the wrong set of sites.
    const auto kind = found->kind;
    const bool aliasable = kind != SymbolReference::Local && kind != SymbolReference::Field &&
                           kind != SymbolReference::Variant && kind != SymbolReference::Method;
    if (kind != SymbolReference::Module && !valid_identifier(declared)) {
        return refuse("the declaration of '" + renamed.name + "' is not located");
    }
    if (!aliasable && renamed.name != declared) {
        return refuse("the declaration of '" + renamed.name + "' is spelled '" + declared + "'");
    }
    renamed.alias = renamed.name != declared;
    if (!renamed.alias && kind == SymbolReference::Module) {
        return refuse("modules are renamed by moving their file");
    }
    if (!valid_identifier(renamed.name)) {
        return refuse("'" + renamed.name + "' is not an identifier");
    }
    if (!renamed.alias && !editable(path_key(fs::path(found->target)))) {
        return refuse("'" + declared + "' is declared outside the workspace folders");
    }
    return renamed;
}
Json Server::prepare_rename(Document& document, const Json& params) {
    const auto renamed = rename_target(document, params);
    if (!renamed) {
        return {};
    }
    const LineIndex lines(renamed->analysis->source->text);
    return Json::object()
        .set("range", lines.range(renamed->found.span, utf8))
        .set("placeholder", Json::string(renamed->name));
}
// D214 / D250: every site spelled like the renamed name, after the collision check over every
// affected file (each file holding an edited site; for a local, its item only).
Json Server::rename(Document& document, const Json& params) {
    const auto& name = *params.string_at("newName");
    const auto refuse = [&](std::string why) -> Json {
        failure.emplace(RequestFailed, "cannot rename: " + std::move(why));
        return {};
    };
    if (reserved_word(name)) {
        return refuse("'" + name + "' is a keyword");
    }
    if (!valid_identifier(name)) {
        return refuse("'" + name + "' is not an identifier");
    }
    if (is_builtin_type_name(name)) {
        return refuse("'" + name + "' is a builtin type name");
    }
    const auto renamed = rename_target(document, params);
    if (!renamed) {
        return {};
    }
    const auto& analysis = *renamed->analysis;
    const auto& found = renamed->found;
    const auto index = current_workspace();
    // c-debt-batch5 nit BUG (D-C111): a file whose load failed (E0003 misplaced import, a
    // syntax error) has no uses in the workspace index, so a rename edited only the other files
    // and broke it silently. Refuse rather than apply a partial site set: the document itself
    // or, for a declaration, any such file that spells the name. Other errors keep the file
    // indexed and do not block a rename.
    if (index) {
        const bool everywhere = found.kind != SymbolReference::Local && !renamed->alias;
        for (const auto& file : index->degraded) {
            const bool mentions = !file.text || file.text->find(renamed->name) != std::string::npos;
            if (file.key == document.key || (everywhere && mentions)) {
                return refuse("'" + file.path + "' has errors that hide its uses; fix them first");
            }
        }
    }
    auto sites = declaration_sites(analysis, found, true, index.get());
    const auto own_key = document.key;
    std::erase_if(sites, [&](const Site& site) {
        // Alias: its binding + uses in this file. Declaration: every site spelled like it
        // (alias spellings keep their alias).
        return (renamed->alias && site.key != own_key) ||
               spelled(*site.text, site.span) != renamed->name;
    });
    if (sites.empty()) {
        return refuse("no site of '" + renamed->name + "' found");
    }
    if (sites.size() > max_rename_edits) {
        return refuse(std::to_string(sites.size()) + " edits exceed the limit of " +
                      std::to_string(max_rename_edits));
    }
    for (const auto& site : sites) {
        if (!editable(site.key)) {
            return refuse("'" + site.path + "' is outside the workspace folders");
        }
    }
    if (name == renamed->name) {
        return document_changes ? Json::object().set("documentChanges", Json::array())
                                : Json::object().set("changes", Json::object());
    }
    // Collision (D250): another declaration's site spelled `name` in an affected file. A local
    // only looks inside its own item (from the item's start to the next item's start).
    std::unordered_set<std::string> affected;
    for (const auto& site : sites) {
        affected.insert(site.key);
    }
    std::optional<Span> scope;
    const Unit* own_unit = nullptr;
    if (found.kind == SymbolReference::Local && analysis.program) {
        // The document's own unit (not necessarily units[0], e.g. under a package entry).
        for (const auto& unit : analysis.program->units) {
            if (unit->source->path == analysis.source->path) {
                own_unit = unit.get();
                break;
            }
        }
    }
    if (found.kind == SymbolReference::Local) {
        static const Module none; // unit not found: the whole document is the item
        const auto& module = own_unit ? own_unit->module : none;
        std::vector<size_t> starts;
        starts.reserve(module.functions.size());
        for (const auto& function : module.functions) { // methods `fn T.m` included
            starts.push_back(function.span.start);
        }
        for (const auto& structure : module.structures) {
            starts.push_back(structure.span.start);
        }
        for (const auto& enumeration : module.enumerations) {
            starts.push_back(enumeration.span.start);
        }
        for (const auto& constant : module.constants) {
            starts.push_back(constant.span.start);
        }
        for (const auto& alias : module.aliases) {
            starts.push_back(alias.span.start);
        }
        for (const auto& global : module.globals) {
            starts.push_back(global.span.start);
        }
        std::sort(starts.begin(), starts.end());
        Span item{0, analysis.source->text.size()};
        for (const auto start : starts) {
            if (start <= found.declaration.start) {
                item.start = start;
            } else {
                item.end = start;
                break;
            }
        }
        scope = item;
        affected = {own_key};
    }
    const auto target_key = path_key(fs::path(found.target));
    const auto identity = declaration_identity(target_key, found.declaration);
    std::unordered_map<std::string, std::string> keys;
    const auto key_of = [&](const std::string& path) -> const std::string& {
        auto known = keys.find(path);
        if (known == keys.end()) {
            known = keys.emplace(path, path_key(fs::path(path))).first;
        }
        return known->second;
    };
    const auto in_scope = [&](const std::string& key, Span span) {
        return affected.contains(key) &&
               (!scope || (span.start >= scope->start && span.end <= scope->end));
    };
    const auto collides = [&](const std::string& where) {
        return refuse("'" + name + "' already names another symbol in " + where);
    };
    // One comment / text scan per file per request (c-debt-batch3), built on the first site.
    std::unordered_map<const std::string*, TextScan> scans;
    const auto qualified_site = [&](const std::string& text, Span span) {
        auto found = scans.find(&text);
        if (found == scans.end()) {
            found = scans.emplace(&text, scan_text(text)).first;
        }
        // A truncated scan reads past-cut comments as code (is1-c3 review): not qualified,
        // so the site counts as a collision and the rename refuses.
        return !found->second.truncated && qualified(text, found->second, span);
    };
    for (const auto& reference : analysis.index.references) {
        const auto& key = key_of(reference.file);
        if (!in_scope(key, reference.span) || reference.target.empty()) {
            continue;
        }
        if (key_of(reference.target) == target_key &&
            reference.declaration.start == found.declaration.start &&
            reference.declaration.end == found.declaration.end) {
            continue; // the renamed symbol itself
        }
        const auto* text = unit_text(analysis, reference.file);
        // D374: a qualified site resolving into another file than the renamed symbol's keeps
        // its meaning after the rename; same-file targets still collide (two decls one module).
        if (text && spelled(*text, reference.span) == name &&
            !(key_of(reference.target) != target_key && qualified_site(*text, reference.span))) {
            return collides(reference.file);
        }
    }
    if (index && !scope) {
        for (const auto& [other, others] : index->references) {
            if (other == identity) {
                continue;
            }
            const bool elsewhere = other.substr(0, other.rfind('#')) != target_key;
            for (const auto& site : others) {
                const auto& file = index->files[site.file];
                if (in_scope(file.key, site.span) && spelled(*file.text, site.span) == name &&
                    !(elsewhere && qualified_site(*file.text, site.span))) {
                    return collides(file.path);
                }
            }
        }
    }
    // Versioned documentChanges: open documents carry their version, other files null. A client
    // without workspaceEdit.documentChanges gets the unversioned `changes` map (uri -> edits).
    auto changes = Json::array();
    auto by_uri = Json::object();
    LineIndex* lines = nullptr;
    std::unique_ptr<LineIndex> owned;
    Json edits;
    std::string current_key;
    const auto flush = [&](const Site& last) {
        auto uri = path_uri(fs::path(last.path));
        Json version;
        if (auto open = documents.find(last.key); open != documents.end()) {
            uri = open->second.uri;
            version = Json::number(open->second.version);
        }
        if (!document_changes) {
            by_uri.set(std::move(uri), std::move(edits));
            return;
        }
        changes.push(Json::object()
                         .set("textDocument", Json::object()
                                                  .set("uri", Json::string(std::move(uri)))
                                                  .set("version", std::move(version)))
                         .set("edits", std::move(edits)));
    };
    for (size_t i = 0; i < sites.size(); ++i) {
        const auto& site = sites[i];
        if (site.key != current_key) {
            if (i) {
                flush(sites[i - 1]);
            }
            current_key = site.key;
            owned = std::make_unique<LineIndex>(*site.text);
            lines = owned.get();
            edits = Json::array();
        }
        edits.push(Json::object()
                       .set("range", lines->range(site.span, utf8))
                       .set("newText", Json::string(name)));
    }
    flush(sites.back());
    if (document_changes) {
        auto result = Json::object();
        result.set("documentChanges", std::move(changes));
        return result;
    }
    auto result = Json::object();
    result.set("changes", std::move(by_uri));
    return result;
}
} // namespace crux::lsp
