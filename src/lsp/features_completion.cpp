// textDocument/completion (editor-tooling-r3.md R3b.6, D207, D208, D232): the text is
// re-analyzed with the probe identifier at the cursor; the checker records what it knew where
// that lookup failed (CompletionProbe) and the candidates are read from the checked Program.
#include "../annotations.hpp"
#include "../memory_ops.hpp"
#include "docs.hpp"
#include "server.hpp"
#include "text_scan.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <map>
#include <set>

namespace crux::lsp {
namespace {
// Detail of a module-level binding: a static is never assignable (spec 12 rule 8), so it reads
// `static NAME` (`thread_local static NAME`), never `var` / `let`.
std::string global_detail(const GlobalDeclaration& item) {
    if (item.is_static) {
        return (item.per_thread ? "thread_local static " : "static ") + item.name;
    }
    return (item.mutable_binding ? "var " : "let ") + item.name;
}
// LSP CompletionItemKind values used here.
enum ItemKind : int {
    MethodItem = 2,
    FunctionItem = 3,
    FieldItem = 5,
    VariableItem = 6,
    InterfaceItem = 8,
    ModuleItem = 9,
    EnumItem = 13,
    KeywordItem = 14,
    SnippetItem = 15,
    EnumMemberItem = 20,
    ConstantItem = 21,
    StructItem = 22,
    TypeItem = 25,
};
// Sort groups: locals, then items, then modules, then keywords and builtin types.
// Auto-import items sort last.
enum Group : char { Locals = '0', Items = '1', Modules = '2', Keywords = '3', AutoImports = '4' };
struct Candidate {
    std::string label;
    int kind = 0;
    Group group = Items;
    std::string detail;
    std::string documentation;
    std::string snippet;       // non-empty: a call snippet (insertTextFormat 2)
    std::string import_line{}; // non-empty: auto-import, inserted at import_at (D254)
    size_t import_at = 0;
    std::string insert{}; // non-empty: plain insertText (module already imported: `m::x`)
};
constexpr std::array<std::string_view, 20> body_keywords = {
    "let",  "var",   "if",  "else", "while", "return", "break",   "continue", "true", "false",
    "null", "match", "try", "move", "new",   "defer",  "discard", "drop",     "as",   "unsafe"};
// `unsafe` starts an `unsafe fn` item (D556) as well as a body block.
constexpr std::array<std::string_view, 8> item_keywords = {"fn",     "pub",  "const",  "type",
                                                           "struct", "enum", "import", "unsafe"};
constexpr std::array<std::string_view, 19> builtin_types = {
    "void", "bool", "i8",  "i16",  "i32", "i64", "i128",  "u8",    "u16", "u32",
    "u64",  "u128", "f16", "bf16", "f32", "f64", "isize", "usize", "char"};

bool identifier_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}
// What the lexer sees at `end`: inside a comment / text literal, and the brackets still open
// (comments and literals hide brackets).
struct Lexical {
    bool hidden = false;
    std::vector<char> open;
};
Lexical scan(const std::string& text, size_t end) {
    Lexical result;
    size_t i = 0;
    while (i < end) {
        if (text.compare(i, 2, "//") == 0) {
            const auto line = text.find('\n', i);
            if (line == std::string::npos || line >= end) {
                result.hidden = true;
                return result;
            }
            i = line;
            continue;
        }
        if (text.compare(i, 2, "/*") == 0) {
            const auto close = text.find("*/", i + 2);
            if (close == std::string::npos || close + 2 > end) {
                result.hidden = true;
                return result;
            }
            i = close + 2;
            continue;
        }
        const char c = text[i];
        if (c == '"') {
            ++i;
            while (i < end && text[i] != '"' && text[i] != '\n') {
                i += text[i] == '\\' ? 2 : 1;
            }
            if (i >= end) {
                result.hidden = true;
                return result;
            }
            ++i;
            continue;
        }
        if (c == '(' || c == '[' || c == '{') {
            result.open.push_back(c);
        } else if ((c == ')' || c == ']' || c == '}') && !result.open.empty()) {
            result.open.pop_back();
        }
        ++i;
    }
    return result;
}
// The word at `start` is (part of) the module declaration's name: `module a::b|;`, the file's
// first token (the parser needs it first; only blanks and comments come before it). A probe there
// renames the root module: the checker records nothing for it and the recheck refuses its base
// ("module name"), so it costs full analyses for keywords only (D339). A later `module` line
// (a body, a comment's text) is not the declaration (D340).
bool module_name_slot(const std::string& text, size_t start) {
    size_t at = 0;
    while (at < start) {
        if (text[at] == ' ' || text[at] == '\t' || text[at] == '\r' || text[at] == '\n') {
            ++at;
        } else if (text.compare(at, 2, "//") == 0) {
            at = text.find('\n', at);
        } else if (text.compare(at, 2, "/*") == 0) {
            at = text.find("*/", at + 2);
            at = at == std::string::npos ? at : at + 2;
        } else {
            break;
        }
        if (at == std::string::npos) {
            return false;
        }
    }
    constexpr std::string_view keyword = "module";
    if (at >= start || text.compare(at, keyword.size(), keyword) != 0) {
        return false;
    }
    at += keyword.size();
    if (at >= start || (text[at] != ' ' && text[at] != '\t')) {
        return false;
    }
    for (; at < start; ++at) {
        const char c = text[at];
        if (c != ' ' && c != '\t' && c != ':' && c != '_' &&
            !std::isalnum(static_cast<unsigned char>(c))) {
            return false;
        }
    }
    return true;
}
// The statement being typed at the end of `head` is a `for (` head: the text after the last
// `{`, `}` or `;` starts with the `for` keyword.
bool in_for_head(const std::string& head) {
    const auto cut = head.find_last_of("{};");
    size_t at = cut == std::string::npos ? 0 : cut + 1;
    while (at < head.size() && std::isspace(static_cast<unsigned char>(head[at]))) {
        ++at;
    }
    return head.compare(at, 3, "for") == 0 && at + 3 < head.size() &&
           !identifier_char(head[at + 3]);
}
// Probe texts tried in order until the checker records the probe (D232): in place; as an
// initializer field name (`name: 0`); with the open calls / indexes closed and the statement
// ended, for a statement still being typed.
std::vector<std::string> probe_texts(const std::string& text, size_t start, size_t end,
                                     const Lexical& lexical) {
    const auto head = text.substr(0, start) + std::string(probe_identifier);
    const auto tail = text.substr(end);
    std::vector<std::string> texts{head + tail};
    size_t before = start;
    while (before > 0 && std::isspace(static_cast<unsigned char>(text[before - 1]))) {
        --before;
    }
    const char previous = before ? text[before - 1] : '\0';
    if (!lexical.open.empty() && lexical.open.back() == '{' &&
        (previous == '{' || previous == ',')) {
        texts.push_back(head + ": 0" + tail);
    }
    std::string closers;
    for (auto at = lexical.open.rbegin(); at != lexical.open.rend() && *at != '{'; ++at) {
        closers += *at == '(' ? ')' : ']';
    }
    if (std::find(lexical.open.begin(), lexical.open.end(), '{') != lexical.open.end()) {
        texts.push_back(head + closers + ";" + tail);
        if (!closers.empty() && closers.find(')') != std::string::npos && in_for_head(head)) {
            texts.push_back(head + closers + " {}" + tail);
            size_t tail_after = 0;
            while (tail_after < tail.size() &&
                   std::isspace(static_cast<unsigned char>(tail[tail_after]))) {
                ++tail_after;
            }
            if (tail_after < tail.size() && tail[tail_after] == ')') {
                texts.push_back(head + closers + " {}" + tail.substr(tail_after + 1));
            }
        }
    }
    std::vector<std::string> unique;
    for (auto& candidate : texts) {
        if (std::find(unique.begin(), unique.end(), candidate) == unique.end()) {
            unique.push_back(std::move(candidate));
        }
    }
    return unique;
}
// Type slots (D238). Types are module-level only, so every slot completes the same names: the
// cursor's slot is recognized from the text before it, and the probe is put in a type alias
// inserted after the imports, which checks wherever the slot itself does not parse yet.
constexpr std::string_view slot_alias = "__crux_probe_slot";
size_t skip_blank_back(const std::string& text, size_t at) {
    while (at > 0 && std::isspace(static_cast<unsigned char>(text[at - 1]))) {
        --at;
    }
    return at;
}
size_t word_back(const std::string& text, size_t at) {
    while (at > 0 && identifier_char(text[at - 1])) {
        --at;
    }
    return at;
}
// The word that ends at `end` after skipping blanks back, and where it starts.
std::pair<std::string_view, size_t> word_before(const std::string& text, size_t end) {
    end = skip_blank_back(text, end);
    const auto start = word_back(text, end);
    return {std::string_view(text).substr(start, end - start), start};
}
// The `{` frame opens a field list: `struct S {`, or a variant's `{` inside `enum E {`.
bool declares_fields(const std::string& text, const TextScan& scan, int32_t frame) {
    const auto& fields = scan.frames[static_cast<size_t>(frame)];
    const auto [name, name_start] = word_before(text, fields.start);
    if (!name.empty() && word_before(text, name_start).first == "struct") {
        return true;
    }
    if (name.empty() || fields.parent < 0) {
        return false;
    }
    const auto& body = scan.frames[static_cast<size_t>(fields.parent)];
    if (body.open != '{') {
        return false;
    }
    const auto [enumeration, enumeration_start] = word_before(text, body.start);
    return !enumeration.empty() && word_before(text, enumeration_start).first == "enum";
}
// A `:` at `colon` ends a binding, parameter, field or return-type introducer.
bool colon_starts_type(const std::string& text, size_t colon) {
    const auto before = skip_blank_back(text, colon);
    if (before > 0 && text[before - 1] == ')') {
        return true; // `fn f(): T`
    }
    const auto [name, name_start] = word_before(text, colon);
    if (name.empty()) {
        return false;
    }
    const auto [keyword, keyword_start] = word_before(text, name_start);
    if (!keyword.empty()) {
        return keyword == "let" || keyword == "var" || keyword == "const" || keyword == "pub";
    }
    const auto previous = skip_blank_back(text, name_start);
    if (previous == 0) {
        return false;
    }
    const char separator = text[previous - 1];
    const auto scan = scan_text(text, {colon});
    const auto frame = scan.innermost[0];
    if (frame < 0) {
        return false;
    }
    const auto open = scan.frames[static_cast<size_t>(frame)].open;
    if (open == '(') {
        return separator == '(' || separator == ','; // a parameter; calls never name arguments
    }
    return open == '{' && (separator == '{' || separator == ';' || separator == ',') &&
           declares_fields(text, scan, frame);
}
// The module qualifier typed before the cursor's name (`geo::`, empty when none) when `start`
// is in a type slot, else nullopt. Walks back over the enclosing type (`Result<i32, |`,
// `&mut |`, `(|)?`) to what introduced it: `:`, `as`, `fails` or `type T =`.
std::optional<std::string> type_slot(const std::string& text, size_t start) {
    size_t at = start;
    for (;;) {
        const auto colons = skip_blank_back(text, at);
        if (colons < 2 || text[colons - 1] != ':' || text[colons - 2] != ':') {
            break;
        }
        const auto [segment, segment_start] = word_before(text, colons - 2);
        if (segment.empty()) {
            return std::nullopt;
        }
        at = segment_start;
    }
    auto qualifier = text.substr(at, start - at);
    size_t angles = 0, parens = 0, brackets = 0, commas = 0;
    bool first = true;
    const auto introduced = [&] {
        return angles == 0 && parens == 0 && brackets == 0 && commas == 0
                   ? std::optional<std::string>(qualifier)
                   : std::nullopt;
    };
    for (;; first = false) {
        at = skip_blank_back(text, at);
        if (at == 0) {
            return std::nullopt;
        }
        const char c = text[at - 1];
        if (identifier_char(c)) {
            const auto word_start = word_back(text, at);
            const std::string_view word(text.data() + word_start, at - word_start);
            if (word == "as" || word == "fails") {
                return introduced();
            }
            if (first && word != "mut" && word != "own") {
                return std::nullopt; // `i32 |`: a name right before the cursor ends no type
            }
            at = word_start;
        } else if (c == ':') {
            if (at >= 2 && text[at - 2] == ':') {
                at -= 2; // a path inside the enclosing type
            } else {
                return colon_starts_type(text, at - 1) ? introduced() : std::nullopt;
            }
        } else if (c == '=') {
            if (at >= 2 && std::string_view("=!<>").find(text[at - 2]) != std::string_view::npos) {
                return std::nullopt;
            }
            const auto [name, name_start] = word_before(text, at - 1);
            return !name.empty() && word_before(text, name_start).first == "type" ? introduced()
                                                                                  : std::nullopt;
        } else if (std::string_view("&?<>,()[]").find(c) != std::string_view::npos) {
            switch (c) {
            case '>':
                ++angles;
                break;
            case '<':
                if (angles > 0) {
                    --angles;
                    break;
                }
                if (const auto generic = word_before(text, at - 1).first;
                    generic != "Result" && generic != "Slice" && generic != "SliceMut") {
                    return std::nullopt;
                }
                commas = 0; // the commas walked so far separate this `<`'s arguments
                break;
            case ',':
                commas += angles == 0 && parens == 0 && brackets == 0 ? 1 : 0;
                break;
            case ')':
                ++parens;
                break;
            case '(':
                if (parens == 0) {
                    commas = 0; // tuple type slots `(A, |)` reset commas to the enclosing `(`
                } else {
                    --parens; // unmatched: `(T)?` continues outward
                }
                break;
            case ']':
                ++brackets;
                break;
            case '[':
                if (brackets == 0) {
                    return std::nullopt; // an array length is a value
                }
                --brackets;
                break;
            default: // `&`, `?`
                break;
            }
            --at;
        } else {
            return std::nullopt;
        }
    }
}
// The `;` right after the type word at `start` when that word ends a `let` / `var` binding's
// annotation with no initializer (`let p: Po;`), else npos. Textual: the statement is read
// back to the previous `;` `{` `}`.
size_t uninitialized_binding_end(const std::string& text, size_t start) {
    constexpr auto none = std::string::npos;
    size_t after = start;
    while (after < text.size() && identifier_char(text[after])) {
        ++after;
    }
    while (after < text.size() && std::isspace(static_cast<unsigned char>(text[after]))) {
        ++after;
    }
    if (after >= text.size() || text[after] != ';') {
        return none;
    }
    const auto statement = text.find_last_of(";{}", start == 0 ? 0 : start - 1);
    size_t first = statement == none ? 0 : statement + 1;
    while (first < start && std::isspace(static_cast<unsigned char>(text[first]))) {
        ++first;
    }
    size_t word_end = first;
    while (word_end < start && identifier_char(text[word_end])) {
        ++word_end;
    }
    const std::string_view keyword(text.data() + first, word_end - first);
    return keyword == "let" || keyword == "var" ? after : none;
}
// `text` with `type __crux_probe_slot = <qualifier>__crux_probe;` after the imports (or the
// module declaration) and the probe identifier's offset in it, or nullopt when the cursor is not
// past that point.
std::optional<std::pair<std::string, size_t>> slot_probe_text(const std::string& text, size_t start,
                                                              const std::string& qualifier) {
    const auto scan = scan_text(text);
    size_t insert = 0;
    if (!scan.imports.empty()) {
        insert = scan.imports.back().end;
    } else {
        for (const auto& cut : scan.cuts(-1)) {
            if (!cut.comma && cut.end < text.size() && text[cut.end] == ';') {
                insert = cut.next;
                break;
            }
        }
    }
    // 0: no import and no `module` line; the header is mandatory (parser), so the text cannot
    // load and there is no insertion point.
    if (insert == 0 || insert > start) {
        return std::nullopt;
    }
    auto head = text.substr(0, insert) + "\ntype " + std::string(slot_alias) + " = " + qualifier;
    const size_t focus = head.size();
    auto tail = text.substr(insert);
    // c-debt-batch11: `let p: Po;` (no initializer) is E0901 in the parser, which no
    // statement recovery skips, so the whole probe text failed to load; the probe gives the
    // binding a placeholder initializer (only the alias above is read).
    if (const auto semicolon = uninitialized_binding_end(text, start);
        semicolon != std::string::npos) {
        tail.insert(semicolon - insert, " = 0");
    }
    return std::pair{head + std::string(probe_identifier) + ";\n" + tail, focus};
}
// A hover detail without its `module m` first line.
std::string short_detail(std::string detail) {
    if (detail.starts_with("module ")) {
        const auto line = detail.find('\n');
        if (line != std::string::npos) {
            detail.erase(0, line + 1);
        }
    }
    return detail;
}
std::string call_snippet(const Function& function, const std::string& label, bool receiver) {
    std::string snippet = label + "(";
    size_t number = 0;
    for (size_t i = receiver ? 1 : 0; i < function.parameters.size(); ++i) {
        snippet += number ? ", " : "";
        snippet += "${" + std::to_string(++number) + ":" + function.parameters[i].name + "}";
    }
    return snippet + ")$0";
}

class Collector {
    const Program& program;
    const Unit& root;
    bool snippets;
    std::vector<Candidate> items;
    std::set<std::pair<std::string, int>> seen;
    std::set<std::string> local_labels;
    Docs docs;

    const Unit* unit_of(const std::string& module_name) const {
        for (const auto& unit : program.units) {
            if (unit->module.name == module_name) {
                return unit.get();
            }
        }
        return nullptr;
    }
    bool visible(const Unit& owner, bool public_symbol) const {
        return public_symbol || &owner.module == &root.module ||
               owner.module.name == root.module.name;
    }
    static Candidate entry(std::string label, int kind, Group group, std::string detail = {}) {
        return {std::move(label), kind, group, std::move(detail), {}, {}};
    }
    void add(Candidate candidate, const Unit* owner = nullptr, Span declaration = {}) {
        if (candidate.label == slot_alias) {
            return; // the slot alias of a type-slot probe (D238)
        }
        // A local shadows module items of the same name.
        if (candidate.group != Locals && local_labels.contains(candidate.label)) {
            return;
        }
        if (!seen.insert({candidate.label, candidate.kind}).second) {
            return;
        }
        if (candidate.group == Locals) {
            local_labels.insert(candidate.label);
        }
        if (owner && declaration.end > declaration.start) {
            candidate.documentation = docs(owner->source->text, declaration);
        }
        items.push_back(std::move(candidate));
    }
    // Functions by name, indexed once per module per request (imports may name many).
    std::map<const Module*, std::map<std::string_view, const Function*>> function_index;
    const Function* function_named(const Module& module, const std::string& name) {
        auto [at, fresh] = function_index.try_emplace(&module);
        if (fresh) {
            for (const auto& item : module.functions) {
                at->second.emplace(item.name, &item);
            }
        }
        auto found = at->second.find(name);
        return found == at->second.end() ? nullptr : found->second;
    }
    void add_described(const std::string& label, int kind, Group group, const Unit& owner,
                       SymbolReference described, std::string snippet = {}) {
        add({label, kind, group, short_detail(std::move(described.detail)), {}, std::move(snippet)},
            &owner, described.declaration);
    }

  public:
    bool call_snippets = false; // the text after the cursor does not already open a call
    Collector(const Program& analyzed, bool snippet_support)
        : program(analyzed), root(*analyzed.units.front()), snippets(snippet_support) {}
    std::vector<Candidate> take() {
        return std::move(items);
    }
    void keywords(bool items_only) {
        if (items_only) {
            for (const auto keyword : item_keywords) {
                add(entry(std::string(keyword), KeywordItem, Keywords));
            }
            return;
        }
        for (const auto keyword : body_keywords) {
            add(entry(std::string(keyword), KeywordItem, Keywords));
        }
        if (snippets) {
            // c-unsafe-ed (manual ch. 14 convention): the block with its `// SAFETY:` comment.
            add({"unsafe { }",
                 SnippetItem,
                 Keywords,
                 "unsafe block with a // SAFETY: comment",
                 {},
                 "// SAFETY: ${1:why the contracts hold}\nunsafe {\n\t$0\n}"});
        }
    }
    void locals(const std::vector<CompletionProbe::Local>& bindings) {
        for (const auto& local : bindings) {
            add(entry(local.name, VariableItem, Locals, local.detail));
        }
    }
    void function(const Unit& owner, const Function& function, const std::string& label,
                  bool receiver) {
        const bool method = function.name.find('.') != std::string::npos;
        add_described(
            label, method ? MethodItem : FunctionItem, Items, owner, describe(owner, function),
            snippets && call_snippets ? call_snippet(function, label, receiver) : std::string{});
    }
    // Items of a module: everything when it is the root's own, else pub ones.
    void module_items(const Unit& owner, bool values, bool types) {
        const auto& module = owner.module;
        if (values) {
            for (const auto& item : module.functions) {
                if (item.name.find('.') == std::string::npos && item.destructor_target.empty() &&
                    !item.test && visible(owner, item.public_symbol)) {
                    function(owner, item, item.name, false);
                }
            }
            for (const auto& item : module.constants) {
                if (visible(owner, item.public_symbol) && !item.name.starts_with('$')) {
                    add_described(item.name, ConstantItem, Items, owner, describe(owner, item));
                }
            }
            for (const auto& item : module.globals) {
                if (visible(owner, item.public_symbol)) {
                    add(entry(item.name, VariableItem, Items, global_detail(item)), &owner,
                        identifier_span(owner.source->text, item.span, item.name));
                }
            }
        }
        if (!types && !values) {
            return;
        }
        // Types name initializers, variants and static methods in value positions too.
        for (const auto& item : module.structures) {
            if (visible(owner, item.public_symbol)) {
                add_described(item.name, StructItem, Items, owner, describe(owner, item));
            }
        }
        for (const auto& item : module.enumerations) {
            if (visible(owner, item.public_symbol)) {
                add_described(item.name, EnumItem, Items, owner, describe(owner, item));
            }
        }
        for (const auto& item : module.aliases) {
            if (visible(owner, item.public_symbol)) {
                add_described(item.name, TypeItem, Items, owner, describe(owner, item));
            }
        }
        if (&owner != &root) {
            imported_names(owner, values, true);
        }
    }
    // `import m::{a, b}` names and `import m as x` modules of the root unit.
    void imports(bool values) {
        imported_names(root, values, false);
        for (const auto& [name, index] : root.imports) {
            const auto& owner = *program.units.at(index);
            add(entry(name, ModuleItem, Modules, describe_module(owner).detail));
        }
    }
    // The names `from` binds by symbol import; `reexported_only` = its `pub import`s (R5.3d
    // slice 2: `memory::` lists the facade's re-exports beside its own items).
    void imported_names(const Unit& from, bool values, bool reexported_only) {
        for (const auto& [name, symbol] : from.imported_symbols) {
            if (reexported_only && !symbol.reexported) {
                continue;
            }
            const auto& owner = *program.units.at(symbol.unit);
            const auto& module = owner.module;
            using Kind = Unit::ImportedSymbol::Kind;
            const auto key = module.name + '.' + symbol.name;
            switch (symbol.kind) {
            case Kind::Function:
                if (values) {
                    if (const auto* item = function_named(module, symbol.name)) {
                        function(owner, *item, name, false);
                    }
                }
                break;
            case Kind::Constant:
                if (values && module.constant_index) {
                    if (auto at = module.constant_index->find(symbol.name);
                        at != module.constant_index->end()) {
                        const auto& item = module.constants.at(at->second);
                        add_described(name, ConstantItem, Items, owner, describe(owner, item));
                    }
                }
                break;
            case Kind::Structure:
                if (auto at = program.structures->find(key); at != program.structures->end()) {
                    add_described(name, StructItem, Items, owner, describe(owner, *at->second));
                }
                break;
            case Kind::Enumeration:
                if (auto at = program.enumerations->find(key); at != program.enumerations->end()) {
                    add_described(name, EnumItem, Items, owner, describe(owner, *at->second));
                }
                break;
            case Kind::Alias:
                if (module.alias_index) {
                    if (auto at = module.alias_index->find(symbol.name);
                        at != module.alias_index->end()) {
                        const auto& item = module.aliases.at(at->second);
                        add_described(name, TypeItem, Items, owner, describe(owner, item));
                    }
                }
                break;
            case Kind::Interface: // D733: `import std::ops::Add;`
                add(entry(name, InterfaceItem, Items, "interface " + symbol.name));
                break;
            case Kind::Static: // HX1.4 (L13): `import m::COUNTER;`
                if (values) {
                    for (const auto& item : module.globals) {
                        if (item.name == symbol.name) {
                            add(entry(name, VariableItem, Items, global_detail(item)));
                            break;
                        }
                    }
                }
                break;
            }
        }
    }
    void scope(const std::vector<CompletionProbe::Local>& bindings) {
        locals(bindings);
        module_items(root, true, true);
        imports(true);
        keywords(false);
    }
    void types(const std::string& qualified_module) {
        if (!qualified_module.empty()) {
            if (const auto* owner = unit_of(qualified_module)) {
                module_items(*owner, false, true);
            }
            return;
        }
        module_items(root, false, true);
        imports(false);
        for (const auto type : builtin_types) {
            add(entry(std::string(type), KeywordItem, Keywords));
        }
    }
    void members(const std::string& key, bool array, bool static_only) {
        if (array && !static_only) {
            add({"len",
                 MethodItem,
                 Items,
                 "fn len(): usize",
                 {},
                 snippets && call_snippets ? "len()$0" : ""});
            add({"enumerate",
                 MethodItem,
                 Items,
                 "fn enumerate() (for-in head)",
                 {},
                 snippets && call_snippets ? "enumerate()$0" : ""});
        } // L1 (D-C205): no `slice` method; `xs[a..b]` slices
        if (!static_only) {
            sealed_members(key, array);
        }
        const auto found = program.structures->find(key);
        if (found == program.structures->end()) {
            if (program.enumerations) {
                if (const auto ef = program.enumerations->find(key);
                    ef != program.enumerations->end()) {
                    const auto& enumeration = *ef->second;
                    const auto* owner = unit_of(enumeration.module_name);
                    if (!owner || !visible(*owner, enumeration.public_symbol)) {
                        return;
                    }
                    if (enumeration.has_backing_int()) {
                        const auto repr = display_type(*enumeration.repr_type);
                        if (static_only) {
                            const auto ename = display_type(enumeration.type);
                            add({"from_raw",
                                 MethodItem,
                                 Items,
                                 "fn from_raw(raw: " + repr + "): " + ename + '?',
                                 {},
                                 snippets && call_snippets ? "from_raw($1)$0" : ""});
                        } else {
                            add({"raw",
                                 MethodItem,
                                 Items,
                                 "fn raw(): " + repr,
                                 {},
                                 snippets && call_snippets ? "raw()$0" : ""});
                        }
                    }
                    const auto prefix = enumeration.name + '.';
                    for (const auto& item : owner->module.functions) {
                        if (item.name.starts_with(prefix) && item.receiver != static_only &&
                            visible(*owner, item.public_symbol)) {
                            function(*owner, item, item.name.substr(prefix.size()), item.receiver);
                        }
                    }
                }
            }
            return;
        }
        const auto& structure = *found->second;
        if (structure.tuple) {
            if (!static_only) {
                const auto owner_name = display_type(structure.type);
                for (const auto& field : structure.fields) {
                    add(entry(field.name, FieldItem, Items,
                              owner_name + "." + field.name + ": " + display_type(field.type)));
                }
            }
            return;
        }
        const auto* owner = unit_of(structure.module_name);
        if (!owner || !visible(*owner, structure.public_symbol)) {
            return;
        }
        if (!static_only) {
            for (const auto& field : structure.fields) {
                if (visible(*owner, field.public_symbol)) {
                    add_described(field.name, FieldItem, Items, *owner,
                                  describe(*owner, structure, field));
                }
            }
        }
        if (!static_only && (structure.name == "Slice" || structure.name == "SliceMut")) {
            add({"enumerate",
                 MethodItem,
                 Items,
                 "fn enumerate() (for-in head)",
                 {},
                 snippets && call_snippets ? "enumerate()$0" : ""});
        }
        const auto prefix = structure.name + '.';
        for (const auto& item : owner->module.functions) {
            if (item.name.starts_with(prefix) && item.receiver != static_only &&
                visible(*owner, item.public_symbol)) {
                function(*owner, item, item.name.substr(prefix.size()), item.receiver);
            }
        }
        if (!static_only && structure.name == "Atomic" &&
            crux::is_atomic_module(structure.module_name)) {
            atomic_members(structure.instance_args.size() == 1 ? &structure.instance_args[0]
                                                               : nullptr);
        }
    }
    // H4.2b: the compiler-provided Atomic<T> methods (no declaration in std/atomic.cx), from the
    // checker's own table, each also as `<name>_explicit` with its MemoryOrder parameters. Only
    // the ops `value` (the instance's T; null = unknown, all ops) has, by the checker's rule.
    void atomic_members(const Type* value) {
        const bool pointer = value && (value->pointer() || value->null_niche());
        const bool flag = value && value->form == Type::Named && value->name.str() == "bool";
        for (const auto& op : crux::atomic_methods) {
            if (!crux::atomic_method_allowed(op, pointer, flag)) {
                continue;
            }
            const std::string_view orders = op.orders == 2
                                                ? ", success: MemoryOrder, failure: MemoryOrder"
                                                : ", order: MemoryOrder";
            for (const bool is_explicit : {false, true}) {
                std::string name(op.name);
                if (is_explicit) {
                    name += "_explicit";
                }
                std::string detail = "fn ";
                detail.append(name).append("(").append(op.parameters);
                if (is_explicit) {
                    detail.append(orders);
                }
                detail.append(")").append(op.result);
                add({std::move(name), MethodItem, Items, std::move(detail), {}, {}});
            }
        }
    }
    // R5c.1 slice 3: the sealed std methods on built-in types (`fn Slice.first`, bounded
    // `fn Slice<T: ops::Eq>.contains`, scalar owners): any array / view receiver lists the
    // Slice / SliceMut ones (one entry per name, as Checker::sealed_method answers), a scalar
    // its own.
    void sealed_members(const std::string& key, bool array) {
        std::vector<std::string_view> names;
        names.reserve(program.sealed_methods.size());
        for (const auto& [name, candidates] : program.sealed_methods) {
            (void)candidates;
            names.push_back(name);
        }
        std::ranges::sort(names);
        for (const auto name_sv : names) {
            const auto found = program.sealed_methods.find(name_sv);
            if (found == program.sealed_methods.end()) {
                continue;
            }
            const auto& [name, candidates] = *found;
            for (const Function* f : candidates) {
                if (!f->method_type || (array ? f->method_type->form != Type::Array
                                              : f->method_type->form == Type::Array ||
                                                    display_type(*f->method_type) != key)) {
                    continue;
                }
                if (const auto* owner = unit_holding(*f)) {
                    function(*owner, *f, name, true);
                    break;
                }
            }
        }
    }
    const Unit* unit_holding(const Function& f) const {
        for (const auto& unit : program.units) {
            if (std::ranges::any_of(unit->module.functions,
                                    [&](const Function& g) { return &g == &f; })) {
                return unit.get();
            }
        }
        return nullptr;
    }
    void variants(const std::string& key) {
        const auto found = program.enumerations->find(key);
        if (found == program.enumerations->end()) {
            return;
        }
        const auto& enumeration = *found->second;
        const auto* owner = unit_of(enumeration.module_name);
        if (!owner) {
            return;
        }
        for (size_t i = 0; i < enumeration.variants.size(); ++i) {
            add_described(enumeration.variants[i].name, EnumMemberItem, Items, *owner,
                          describe(*owner, enumeration, i));
        }
    }
    void initializer_fields(const std::string& key, const std::vector<std::string>& given) {
        const auto found = program.structures->find(key);
        if (found == program.structures->end()) {
            return;
        }
        const auto& structure = *found->second;
        const auto* owner = unit_of(structure.module_name);
        if (!owner) {
            return;
        }
        for (const auto& field : structure.fields) {
            if (visible(*owner, field.public_symbol) &&
                std::find(given.begin(), given.end(), field.name) == given.end()) {
                add_described(field.name, FieldItem, Items, *owner,
                              describe(*owner, structure, field));
            }
        }
    }
    void module_members(const std::string& name) {
        if (const auto* owner = unit_of(name)) {
            module_items(*owner, true, true);
        }
        if (crux::is_memory_module(name)) {
            // Compiler-provided std::memory operations (no declaration in std/memory.cx).
            for (const auto& [label, detail] : crux::memory_operations) {
                add(entry(std::string(label), FunctionItem, Items, std::string(detail)));
            }
        }
        if (crux::is_atomic_module(name)) {
            // H4.2b: the compiler-provided fences (no declaration in std/atomic.cx).
            for (const auto& [label, detail] : crux::atomic_fences) {
                add(entry(std::string(label), FunctionItem, Items, "fn " + std::string(detail)));
            }
        }
    }
};
bool starts_with_folded(const std::string& label, const std::string& prefix) {
    if (prefix.size() > label.size()) {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(label[i])) !=
            std::tolower(static_cast<unsigned char>(prefix[i]))) {
            return false;
        }
    }
    return true;
}
// IS1 C3: item-level slots the probe analysis does not model. `struct S impl |`,
// `u32 impl |`, `.. impl A, |` (an interface of a conformance list / statement) and
// `fn S.|` (a method of a local type: its unmet requirements first, then its methods).
enum class ConformanceSlot { None, Interface, Method };
ConformanceSlot conformance_slot(const std::string& text, size_t start, std::string* owner) {
    const auto [word, at] = word_before(text, start);
    if (word == "impl") {
        return ConformanceSlot::Interface;
    }
    if (word == "unsafe" && word_before(text, at).first == "impl") {
        return ConformanceSlot::Interface;
    }
    auto before = skip_blank_back(text, start);
    if (word.empty() && before > 0 && text[before - 1] == ',') {
        // `.. impl A, B<u8>, |`: back over the list on its line to its `impl`.
        const auto line = text.rfind('\n', before - 1);
        const auto from = line == std::string::npos ? 0 : line + 1;
        const auto head = std::string_view(text).substr(from, before - from);
        const auto impl = head.rfind(" impl ");
        // A `<` still open (`impl Into<u8, |`) = a type argument, not a list item (is1-c3
        // review).
        int angles = 0;
        if (impl != std::string_view::npos) {
            for (const char c : head.substr(impl)) {
                angles += c == '<' ? 1 : c == '>' && angles > 0 ? -1 : 0;
            }
        }
        if (impl != std::string_view::npos && angles == 0 &&
            head.find_first_of("{}();=", impl) == std::string_view::npos) {
            return ConformanceSlot::Interface;
        }
        return ConformanceSlot::None;
    }
    if (word.empty() && before == start && before > 0 && text[before - 1] == '.') {
        const auto end = before - 1;
        const auto receiver_start = word_back(text, end);
        if (receiver_start < end && word_before(text, receiver_start).first == "fn") {
            *owner = text.substr(receiver_start, end - receiver_start);
            return ConformanceSlot::Method;
        }
    }
    return ConformanceSlot::None;
}
// The interface `path` names from `unit` (bare = this module's; `a.b.I` through exact_unit).
const Interface* interface_from(const Program& program, const Unit& unit, const std::string& path) {
    const Unit* home = &unit;
    auto name = path;
    if (const auto dot = path.rfind('.'); dot != std::string::npos) {
        name = path.substr(dot + 1);
        home = exact_unit(program, unit, path.substr(0, dot));
    }
    if (!home) {
        return nullptr;
    }
    for (const auto& interface : home->module.interfaces) {
        if (interface.name == name) {
            return &interface;
        }
    }
    return nullptr;
}
std::vector<Candidate> conformance_candidates(const Analysis& analysis, ConformanceSlot slot,
                                              const std::string& owner) {
    std::vector<Candidate> out;
    const auto& program = *analysis.program;
    const auto& root = *program.units.front();
    if (slot == ConformanceSlot::Interface) {
        for (const auto& interface : root.module.interfaces) {
            out.push_back(
                {interface.name, InterfaceItem, Items, "interface " + interface.name, {}, {}});
        }
        // Whole-module imports: `alias::I` for each pub interface (spelled like a bound).
        for (const auto& [path, where] : analysis.imports) {
            auto binding =
                path.substr(path.rfind("::") == std::string::npos ? 0 : path.rfind("::") + 2);
            if (where.end <= analysis.source->text.size()) {
                const auto line =
                    analysis.source->text.substr(where.start, where.end - where.start);
                if (const auto as = line.rfind(" as "); as != std::string::npos) {
                    auto alias = line.substr(as + 4);
                    while (!alias.empty() && !identifier_char(alias.back())) {
                        alias.pop_back();
                    }
                    binding = alias;
                }
            }
            const auto* home = exact_unit(program, root, binding);
            if (!home || home == &root) {
                continue;
            }
            for (const auto& interface : home->module.interfaces) {
                if (interface.public_symbol) {
                    out.push_back({binding + "::" + interface.name,
                                   InterfaceItem,
                                   Items,
                                   "interface " + interface.name,
                                   {},
                                   {}});
                }
            }
        }
        out.push_back({"unsafe",
                       KeywordItem,
                       Keywords,
                       "unsafe conformance marker (Share / Transfer)",
                       {},
                       {}});
        return out;
    }
    // Method slot: requirements of the owner's conformances with no `fn owner.m` yet (group
    // Locals sorts them first), then the owner's existing methods.
    std::set<std::string> have;
    for (const auto& function : root.module.functions) {
        if (function.name.size() > owner.size() + 1 && function.name.starts_with(owner) &&
            function.name[owner.size()] == '.') {
            have.insert(function.name.substr(owner.size() + 1));
        }
    }
    std::set<std::string> offered;
    for (const auto& c : root.module.conformances) {
        if (std::string(c.target.name) != owner) {
            continue;
        }
        const auto* interface = interface_from(program, root, c.interface_type.name);
        if (!interface) {
            continue;
        }
        for (const auto& requirement : interface->requirements) {
            if (!have.contains(requirement.name) && offered.insert(requirement.name).second) {
                out.push_back({requirement.name,
                               MethodItem,
                               Locals,
                               "unmet requirement of " + interface->name,
                               {},
                               {}});
            }
        }
    }
    for (const auto& name : have) {
        auto detail = "fn " + owner;
        detail += '.';
        detail += name;
        out.push_back({name, MethodItem, Items, std::move(detail), {}, {}});
    }
    return out;
}
// UA.7: annotation completion after `@m::` / `@m::Prefix` filtered by site target.
enum AnnTarget : uint8_t {
    AnnStruct = 1U << 0,
    AnnEnum = 1U << 1,
    AnnField = 1U << 2,
    AnnVariant = 1U << 3,
    AnnFn = 1U << 4,
    AnnAsync = 1U << 5,
};
char enclosing_decl_keyword(const std::string& text, const TextScan& scan, int32_t frame) {
    if (frame < 0) {
        return '\0';
    }
    const auto& cur = scan.frames[static_cast<size_t>(frame)];
    const size_t limit =
        cur.parent >= 0 ? scan.frames[static_cast<size_t>(cur.parent)].start + 1 : 0;
    size_t p = cur.start;
    size_t parens = 0, brackets = 0, angles = 0;
    while (p > limit) {
        const char c = text[p - 1];
        if (c == ')') {
            ++parens;
            --p;
        } else if (c == '(') {
            if (parens == 0) {
                break;
            }
            --parens;
            --p;
        } else if (c == ']') {
            ++brackets;
            --p;
        } else if (c == '[') {
            if (brackets == 0) {
                break;
            }
            --brackets;
            --p;
        } else if (c == '>') {
            ++angles;
            --p;
        } else if (c == '<') {
            if (angles == 0) {
                break;
            }
            --angles;
            --p;
        } else if (parens == 0 && brackets == 0 && angles == 0) {
            if (c == ';' || c == '{' || c == '}' || c == '@') {
                break;
            }
            if (identifier_char(c)) {
                const size_t wstart = word_back(text, p);
                const std::string_view w(text.data() + wstart, p - wstart);
                if (w == "struct" || w == "union") {
                    return 's';
                }
                if (w == "enum") {
                    return 'e';
                }
                if (w == "fn") {
                    return 'f';
                }
                p = wstart;
                continue;
            }
            --p;
        } else {
            --p;
        }
    }
    return '\0';
}
uint8_t annotation_target_mask(const std::string& text, size_t start, size_t end,
                               const Lexical& lexical) {
    if (!lexical.open.empty()) {
        const auto ts = scan_text(text, {start});
        int32_t frame = ts.innermost[0];
        while (frame >= 0 && ts.frames[static_cast<size_t>(frame)].open != '{') {
            frame = ts.frames[static_cast<size_t>(frame)].parent;
        }
        if (frame < 0) {
            return 0x1FU;
        }
        const char kind = enclosing_decl_keyword(text, ts, frame);
        if (kind == 's') {
            return AnnField;
        }
        if (kind == 'e') {
            return AnnVariant;
        }
        int32_t parent = ts.frames[static_cast<size_t>(frame)].parent;
        while (parent >= 0 && ts.frames[static_cast<size_t>(parent)].open != '{') {
            parent = ts.frames[static_cast<size_t>(parent)].parent;
        }
        if (parent >= 0 && enclosing_decl_keyword(text, ts, parent) == 'e') {
            return AnnField;
        }
        return 0x1FU;
    }
    const auto skip_ws_comments = [&](size_t& p) {
        while (p < text.size()) {
            if (text[p] == ' ' || text[p] == '\t' || text[p] == '\r' || text[p] == '\n') {
                ++p;
            } else if (text.compare(p, 2, "//") == 0) {
                const auto nl = text.find('\n', p);
                p = nl == std::string::npos ? text.size() : nl + 1;
            } else if (text.compare(p, 2, "/*") == 0) {
                const auto close = text.find("*/", p + 2);
                p = close == std::string::npos ? text.size() : close + 2;
            } else {
                break;
            }
        }
    };
    const auto skip_balanced = [&](size_t& p, char open, char close) {
        if (p >= text.size() || text[p] != open) {
            return;
        }
        int depth = 1;
        ++p;
        while (p < text.size() && depth > 0) {
            if (text.compare(p, 2, "//") == 0) {
                const auto nl = text.find('\n', p);
                p = nl == std::string::npos ? text.size() : nl + 1;
            } else if (text.compare(p, 2, "/*") == 0) {
                const auto c = text.find("*/", p + 2);
                p = c == std::string::npos ? text.size() : c + 2;
            } else if (text[p] == '"') {
                ++p;
                while (p < text.size() && text[p] != '"' && text[p] != '\n') {
                    p += text[p] == '\\' ? 2 : 1;
                }
                if (p < text.size()) {
                    ++p;
                }
            } else {
                if (text[p] == open) {
                    ++depth;
                } else if (text[p] == close) {
                    --depth;
                }
                ++p;
            }
        }
    };
    size_t p = end;
    bool async = false;
    while (p < text.size()) {
        skip_ws_comments(p);
        if (p >= text.size()) {
            break;
        }
        if (text[p] == '@') {
            ++p;
            skip_ws_comments(p);
            while (p < text.size()) {
                if (identifier_char(text[p])) {
                    ++p;
                } else if (text.compare(p, 2, "::") == 0) {
                    p += 2;
                } else {
                    break;
                }
            }
            skip_ws_comments(p);
            if (p < text.size() && text[p] == '(') {
                skip_balanced(p, '(', ')');
            } else if (p < text.size() && text[p] == '{') {
                skip_balanced(p, '{', '}');
            }
            continue;
        }
        if (identifier_char(text[p])) {
            const size_t wstart = p;
            while (p < text.size() && identifier_char(text[p])) {
                ++p;
            }
            const std::string_view word(text.data() + wstart, p - wstart);
            if (word == "struct" || word == "union") {
                return AnnStruct;
            }
            if (word == "enum") {
                return AnnEnum;
            }
            if (word == "fn") {
                return async ? AnnFn | AnnAsync : AnnFn;
            }
            async = async || word == "async";
            if (word == "pub" || word == "c" || word == "ref" || word == "reflect" ||
                word == "linear" || word == "unsafe" || word == "const" || word == "async" ||
                word == "gen" || word == "inline" || word == "noinline" || word == "extern" ||
                word == "export" || word == "C") {
                continue;
            }
            break;
        }
        break;
    }
    return AnnStruct | AnnEnum | AnnFn | AnnAsync;
}
std::optional<std::pair<std::string, uint8_t>>
annotation_slot(const std::string& text, size_t start, size_t end, const Lexical& lexical) {
    std::vector<std::string> segments;
    size_t at = start;
    for (;;) {
        const auto colons = skip_blank_back(text, at);
        if (colons < 2 || text[colons - 1] != ':' || text[colons - 2] != ':') {
            break;
        }
        const auto [seg, seg_start] = word_before(text, colons - 2);
        if (seg.empty()) {
            return std::nullopt;
        }
        segments.emplace_back(seg);
        at = seg_start;
    }
    if (segments.empty()) {
        return std::nullopt;
    }
    const auto at_sign = skip_blank_back(text, at);
    if (at_sign == 0 || text[at_sign - 1] != '@') {
        return std::nullopt;
    }
    std::reverse(segments.begin(), segments.end());
    std::string qualifier;
    for (size_t i = 0; i < segments.size(); ++i) {
        if (i > 0) {
            qualifier += '.';
        }
        qualifier += segments[i];
    }
    return std::pair{std::move(qualifier), annotation_target_mask(text, start, end, lexical)};
}
std::vector<Candidate> annotation_candidates(const Program& program, const Unit& root,
                                             const std::string& qualifier, uint8_t mask) {
    std::vector<Candidate> out;
    std::set<std::string> seen;
    Docs docs;
    const bool reserved = annotations::reserved_namespace(qualifier);
    if (reserved || (qualifier == "task" && (mask & AnnAsync))) {
        unsigned builtin_mask = 0;
        if (mask & AnnStruct) {
            builtin_mask |= annotations::Struct | annotations::CStruct | annotations::CUnion |
                            annotations::Declaration;
        }
        if (mask & AnnEnum) {
            builtin_mask |= annotations::Enum | annotations::Declaration;
        }
        if (mask & AnnField) {
            builtin_mask |= annotations::Field | annotations::GpuField | annotations::CField;
        }
        if (mask & AnnVariant) {
            builtin_mask |= annotations::Variant;
        }
        if (mask & AnnFn) {
            builtin_mask |=
                annotations::Function | annotations::CFunction | annotations::Declaration;
        }
        for (const auto& entry : annotations::entries()) {
            if (entry.space == qualifier && (entry.targets & builtin_mask) != 0 &&
                seen.insert(std::string(entry.name)).second) {
                out.push_back({std::string(entry.name),
                               StructItem,
                               Items,
                               "@" + std::string(entry.space) + "::" + std::string(entry.name),
                               std::string(entry.attaches),
                               {}});
            }
        }
        if (reserved) {
            return out;
        }
    }
    const Unit* target_unit = exact_unit(program, root, qualifier);
    if (!target_unit) {
        return out;
    }
    const auto consider_struct = [&](const std::string& label, const Unit& owner,
                                     const Structure& st, bool is_public) {
        // The parser reserves these exact paths even on non-async declarations.
        if (qualifier == "task" && annotations::find(qualifier, label)) {
            return;
        }
        const bool is_visible = is_public || owner.module.name == root.module.name;
        if (!is_visible || st.meta_annotation_targets == 0 ||
            (st.meta_annotation_targets & mask) == 0 || !seen.insert(label).second) {
            return;
        }
        auto described = describe(owner, st);
        std::string doc = described.declaration.end > described.declaration.start && owner.source
                              ? docs(owner.source->text, described.declaration)
                              : std::string{};
        out.push_back({label,
                       StructItem,
                       Items,
                       short_detail(std::move(described.detail)),
                       std::move(doc),
                       {}});
    };
    for (const auto& st : target_unit->module.structures) {
        consider_struct(st.name, *target_unit, st, st.public_symbol);
    }
    if (target_unit != &root && program.structures) {
        for (const auto& [name, imported] : target_unit->imported_symbols) {
            if (!imported.reexported || imported.kind != Unit::ImportedSymbol::Kind::Structure ||
                imported.unit >= program.units.size()) {
                continue;
            }
            const auto& owner = *program.units[imported.unit];
            const auto key = owner.module.name + '.' + imported.name;
            if (const auto found = program.structures->find(key);
                found != program.structures->end()) {
                consider_struct(name, owner, *found->second, true);
            }
        }
    }
    return out;
}
} // namespace

Json Server::completion(Document& document, const Json& params) {
    const auto& text = document.text;
    const LineIndex lines(text);
    const auto offset = lines.offset(params.get("position"), utf8);
    auto empty =
        Json::object().set("isIncomplete", Json::boolean(false)).set("items", Json::array());
    if (!offset) {
        return empty;
    }
    const auto lexical = scan(text, *offset);
    if (lexical.hidden) {
        return empty; // inside a comment or a text literal
    }
    size_t start = *offset;
    while (start > 0 && identifier_char(text[start - 1])) {
        --start;
    }
    size_t end = *offset;
    while (end < text.size() && identifier_char(text[end])) {
        ++end;
    }
    const auto prefix = text.substr(start, *offset - start);
    size_t after = end;
    while (after < text.size() && (text[after] == ' ' || text[after] == '\t')) {
        ++after;
    }
    // UA.7: `@m::` annotation slot, answered from the checked program (or last-good base when
    // the incomplete `@m::` failed parsing) without probing.
    if (const auto ann = annotation_slot(text, start, end, lexical); ann) {
        const auto* base = current(document);
        if ((!base || !base->program || base->program->units.empty()) && document.base &&
            document.base->program && !document.base->program->units.empty()) {
            base = document.base.get();
        }
        if ((!base || !base->program || base->program->units.empty()) && document.probe_base &&
            document.probe_base->program && !document.probe_base->program->units.empty()) {
            base = document.probe_base.get();
        }
        if (!base || !base->program || base->program->units.empty()) {
            return empty;
        }
        auto items = Json::array();
        for (auto& candidate : annotation_candidates(*base->program, *base->program->units.front(),
                                                     ann->first, ann->second)) {
            auto item = Json::object()
                            .set("label", Json::string(candidate.label))
                            .set("kind", Json::number(candidate.kind))
                            .set("sortText",
                                 Json::string(std::string(1, candidate.group) + candidate.label))
                            .set("detail", Json::string(candidate.detail));
            if (!candidate.documentation.empty()) {
                item.set("documentation", Json::object()
                                              .set("kind", Json::string("markdown"))
                                              .set("value", Json::string(candidate.documentation)));
            }
            items.push(std::move(item));
        }
        return Json::object()
            .set("isIncomplete", Json::boolean(false))
            .set("items", std::move(items));
    }
    // IS1 C3: a conformance list / statement interface or `fn S.` method name, answered from
    // the current analysis (no probe: the slot is item-level text the checker skips).
    std::string slot_owner;
    if (const auto slot = lexical.open.empty() ? conformance_slot(text, start, &slot_owner)
                                               : ConformanceSlot::None;
        slot != ConformanceSlot::None) {
        auto* base = current(document);
        if (!base || !base->program || base->program->units.empty()) {
            return empty;
        }
        auto items = Json::array();
        for (auto& candidate : conformance_candidates(*base, slot, slot_owner)) {
            items.push(Json::object()
                           .set("label", Json::string(candidate.label))
                           .set("kind", Json::number(candidate.kind))
                           .set("sortText",
                                Json::string(std::string(1, candidate.group) + candidate.label))
                           .set("detail", Json::string(candidate.detail)));
        }
        return Json::object()
            .set("isIncomplete", Json::boolean(false))
            .set("items", std::move(items));
    }
    // Probe analyses (D207): a text that already spells the probe gets scope completion only.
    std::shared_ptr<Analysis> analyzed;
    // D339: the module declaration's name offers top-level keywords only (probe kind None), which
    // the current analysis answers as well; no probe, and the probe base stays this module's.
    if (current(document) && module_name_slot(text, start)) {
        analyzed = document.analysis;
    } else if (text.find(probe_identifier) == std::string::npos) {
        // Each probe text with its probe identifier's offset (the recheck's focus, D270): every
        // in-place variant spells it at `start`.
        std::vector<std::pair<std::string, size_t>> texts;
        if (const auto qualifier = type_slot(text, start)) {
            if (auto slot = slot_probe_text(text, start, *qualifier)) {
                texts.push_back(std::move(*slot));
            }
        }
        for (auto& candidate : probe_texts(text, start, end, lexical)) {
            texts.emplace_back(std::move(candidate), start);
        }
        for (auto& [candidate, focus] : texts) {
            // D256: an earlier miss is let go so this probe may recheck its program; kept only
            // if this probe did not consume it.
            // A base the recheck rejected after committing keeps a half-rechecked program.
            const bool offered = analyzed && analyzed->reusable;
            const std::weak_ptr<Analysis> miss = std::exchange(analyzed, nullptr);
            auto result = probe(document, std::move(candidate), focus); // on the worker (D212)
            if (auto kept = miss.lock(); kept && kept->program && (kept->reusable || !offered)) {
                analyzed = std::move(kept);
            }
            if (!result) {
                continue; // failed (logged)
            }
            const bool hit = result->index.probe.kind != CompletionProbe::None;
            if (!analyzed || hit) {
                analyzed = std::move(result);
            }
            if (hit) {
                ++stats.probe_hits;
                break;
            }
        }
    }
    if (!analyzed || !analyzed->program || analyzed->program->units.empty() ||
        !analyzed->program->structures) {
        analyzed = current(document) ? document.analysis : nullptr;
    }
    // D237: details are spelled by the chosen analysis's own plan; a probe analysis may be the
    // only one (analysis is deferred to idle, and refuse() drops it).
    const PackageSpellingScope spelling(analyzed ? analyzed->spellings : nullptr);
    std::vector<Candidate> candidates;
    const auto auto_imports = [&](const Analysis& chosen, bool types_only) {
        const auto index = current_workspace();
        if (!index) {
            return;
        }
        std::string root_module;
        for (const auto& unit : chosen.program->units) {
            if (path_key(fs::path(unit->source->path)) == path_key(fs::path(chosen.source->path))) {
                root_module = unit->module.name;
            }
        }
        // Import lines go into the document's own text: its current analysis's imports, else
        // the probe's when they all end before the cursor (a probe text differs only after it).
        const auto* base = current(document);
        const auto& imports = base ? base->imports : chosen.imports;
        for (const auto& [path, where] : imports) {
            (void)path;
            if (!base && where.end > start) {
                return;
            }
        }
        const auto place = import_insertion(text, imports);
        // Modules the document already imports whole -> the name each one binds (its alias,
        // else its last path segment): a symbol there is offered qualified, no import edit.
        std::map<std::string, std::string> bound;
        // A symbol import (`import m::f;`) binds a symbol, not a module: never a qualifier.
        const auto names_symbol = [&](const std::string& path, size_t last) {
            const auto owner = path.substr(0, last), name = path.substr(last + 2);
            return std::any_of(index->symbols.begin(), index->symbols.end(), [&](const auto& s) {
                return s.name == name && import_module_path(s.module, s.package_entry) == owner;
            });
        };
        for (const auto& [path, where] : imports) {
            const auto last = path.rfind("::");
            if (last != std::string::npos && names_symbol(path, last)) {
                continue;
            }
            std::string name = last == std::string::npos ? path : path.substr(last + 2);
            if (where.start <= where.end && where.end <= text.size()) {
                const auto line =
                    std::string_view(text).substr(where.start, where.end - where.start);
                if (const auto as = line.rfind(" as "); as != std::string_view::npos) {
                    auto alias = line.substr(as + 4);
                    while (!alias.empty() && !identifier_char(alias.back())) {
                        alias.remove_suffix(1);
                    }
                    while (!alias.empty() && !identifier_char(alias.front())) {
                        alias.remove_prefix(1);
                    }
                    if (!alias.empty()) {
                        name = std::string(alias);
                    }
                }
            }
            bound.emplace(path, std::move(name));
        }
        std::set<std::string> labels;
        for (const auto& candidate : candidates) {
            labels.insert(candidate.label);
        }
        std::set<std::string> offered; // import paths
        size_t added = 0;
        for (const auto& symbol : index->symbols) {
            if (added >= max_auto_import_items) {
                break;
            }
            if (!symbol.public_symbol || symbol.module.empty() || symbol.module == root_module ||
                labels.contains(symbol.name) || !starts_with_folded(symbol.name, prefix)) {
                continue;
            }
            int kind = 0;
            switch (symbol.kind) { // LSP SymbolKind -> CompletionItemKind
            case 12:
                kind = FunctionItem;
                break;
            case 23:
                kind = StructItem;
                break;
            case 10:
                kind = EnumItem;
                break;
            case 14:
                kind = ConstantItem;
                break;
            case 26:
                kind = TypeItem;
                break;
            default:
                continue;
            }
            if (types_only && kind != StructItem && kind != EnumItem && kind != TypeItem) {
                continue;
            }
            const auto module = import_module_path(symbol.module, symbol.package_entry);
            if (!module) {
                continue;
            }
            const auto path = *module + "::" + symbol.name;
            if (!offered.insert(path).second) {
                continue;
            }
            Candidate candidate{symbol.name, kind, AutoImports, "import " + path, {}, {}};
            if (const auto whole = bound.find(*module); whole != bound.end()) {
                candidate.insert = whole->second + "::" + symbol.name;
                candidate.detail = candidate.insert;
            } else {
                candidate.import_line = place.line("import " + path + ';');
                candidate.import_at = place.at;
            }
            candidates.push_back(std::move(candidate));
            ++added;
        }
    };
    if (analyzed && analyzed->program && !analyzed->program->units.empty() &&
        analyzed->program->structures) {
        Collector collect(*analyzed->program, snippets);
        collect.call_snippets = after >= text.size() || text[after] != '(';
        const auto& probe = analyzed->index.probe;
        switch (probe.kind) {
        case CompletionProbe::None:
            if (lexical.open.empty()) {
                collect.keywords(true);
            } else {
                collect.scope({});
            }
            break;
        case CompletionProbe::Scope:
            collect.scope(probe.locals);
            break;
        case CompletionProbe::Member:
            collect.members(probe.type, probe.array, false);
            break;
        case CompletionProbe::TypeMember:
            collect.members(probe.type, false, true);
            break;
        case CompletionProbe::Module:
            collect.module_members(probe.module);
            break;
        case CompletionProbe::Variant:
            collect.variants(probe.type);
            break;
        case CompletionProbe::InitializerField:
            collect.initializer_fields(probe.type, probe.given);
            break;
        case CompletionProbe::Type:
            collect.types(probe.module);
            break;
        }
        candidates = collect.take();
        // Auto-import (R3c.6, D254): pub top-level workspace symbols of other modules that the
        // scope does not already offer, each adding its `import` line. Unqualified scope and
        // type slots only, once a prefix is typed.
        const bool types_only = probe.kind == CompletionProbe::Type && probe.module.empty();
        if ((probe.kind == CompletionProbe::Scope || types_only) && !prefix.empty()) {
            auto_imports(*analyzed, types_only);
        }
    }
    // Response cap: past max_completion_items, the prefix narrows first, then the list is cut
    // and marked incomplete so the client asks again as the user types.
    bool incomplete = false;
    if (candidates.size() > max_completion_items) {
        incomplete = true;
        std::stable_partition(candidates.begin(), candidates.end(), [&](const Candidate& item) {
            return starts_with_folded(item.label, prefix);
        });
        candidates.resize(max_completion_items);
        ++stats.truncated_responses;
    }
    auto items = Json::array();
    const LineIndex edit_lines(text);
    for (auto& candidate : candidates) {
        auto item =
            Json::object()
                .set("label", Json::string(candidate.label))
                .set("kind", Json::number(candidate.kind))
                .set("sortText", Json::string(std::string(1, candidate.group) + candidate.label));
        if (!candidate.detail.empty()) {
            item.set("detail", Json::string(std::move(candidate.detail)));
        }
        if (!candidate.documentation.empty()) {
            item.set("documentation", Json::object()
                                          .set("kind", Json::string("markdown"))
                                          .set("value", Json::string(candidate.documentation)));
        }
        if (!candidate.snippet.empty()) {
            item.set("insertText", Json::string(std::move(candidate.snippet)));
            item.set("insertTextFormat", Json::number(2));
        } else if (!candidate.insert.empty()) {
            item.set("filterText", Json::string(candidate.label));
            item.set("insertText", Json::string(std::move(candidate.insert)));
        }
        if (!candidate.import_line.empty()) {
            const Span at{candidate.import_at, candidate.import_at};
            item.set("additionalTextEdits",
                     Json::array().push(
                         Json::object()
                             .set("range", edit_lines.range(at, utf8))
                             .set("newText", Json::string(std::move(candidate.import_line)))));
        }
        items.push(std::move(item));
    }
    return Json::object()
        .set("isIncomplete", Json::boolean(incomplete))
        .set("items", std::move(items));
}
} // namespace crux::lsp
