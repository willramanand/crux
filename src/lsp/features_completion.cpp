// textDocument/completion (editor-tooling-r3.md R3b.6, D207, D208, D232): the text is
// re-analyzed with the probe identifier at the cursor; the checker records what it knew where
// that lookup failed (CompletionProbe) and the candidates are read from the checked Program.
#include "server.hpp"

#include <cctype>

namespace crux::lsp {
namespace {
// LSP CompletionItemKind values used here.
enum ItemKind : int {
    MethodItem = 2,
    FunctionItem = 3,
    FieldItem = 5,
    VariableItem = 6,
    ModuleItem = 9,
    EnumItem = 13,
    KeywordItem = 14,
    EnumMemberItem = 20,
    ConstantItem = 21,
    StructItem = 22,
    TypeItem = 25,
};
// Sort groups: locals, then items, then modules, then keywords and builtin types.
enum Group : char { Locals = '0', Items = '1', Modules = '2', Keywords = '3' };
struct Candidate {
    std::string label;
    int kind = 0;
    Group group = Items;
    std::string detail;
    std::string documentation;
    std::string snippet; // non-empty: a call snippet (insertTextFormat 2)
};
constexpr std::array<std::string_view, 19> body_keywords = {
    "let",  "var",   "if",  "else", "while", "return", "break",   "continue", "true", "false",
    "null", "match", "try", "move", "new",   "defer",  "discard", "drop",     "as"};
constexpr std::array<std::string_view, 7> item_keywords = {"fn",     "pub",  "const", "type",
                                                           "struct", "enum", "import"};
constexpr std::array<std::string_view, 15> builtin_types = {
    "void", "bool", "i8",  "i16", "i32",   "i64",   "u8",  "u16",
    "u32",  "u64",  "f32", "f64", "isize", "usize", "char"};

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
    }
    std::vector<std::string> unique;
    for (auto& candidate : texts) {
        if (std::find(unique.begin(), unique.end(), candidate) == unique.end()) {
            unique.push_back(std::move(candidate));
        }
    }
    return unique;
}
// `///` lines directly above a declaration's line, as raw Markdown (D208), cut at
// max_completion_doc_bytes. Line starts and results are cached per request, so untrusted text
// costs O(size) however many items share a line.
class Docs {
    std::map<const std::string*, std::vector<size_t>> starts;
    std::map<std::pair<const std::string*, size_t>, std::string> found;

  public:
    const std::string& operator()(const std::string& text, Span declaration) {
        auto [lines, fresh] = starts.try_emplace(&text);
        auto& begin = lines->second;
        if (fresh) {
            begin.push_back(0);
            for (size_t i = 0; i < text.size(); ++i) {
                if (text[i] == '\n') {
                    begin.push_back(i + 1);
                }
            }
        }
        const auto line = static_cast<size_t>(
            std::upper_bound(begin.begin(), begin.end(), std::min(declaration.start, text.size())) -
            begin.begin() - 1);
        auto [at, inserted] = found.try_emplace({&text, line});
        if (!inserted) {
            return at->second;
        }
        std::vector<std::string_view> block;
        size_t bytes = 0;
        for (size_t above = line; above-- > 0 && bytes <= max_completion_doc_bytes;) {
            std::string_view content(text.data() + begin[above], begin[above + 1] - begin[above]);
            while (!content.empty() && (content.back() == '\n' || content.back() == '\r')) {
                content.remove_suffix(1);
            }
            size_t first = 0;
            while (first < content.size() && (content[first] == ' ' || content[first] == '\t')) {
                ++first;
            }
            if (content.substr(first, 3) != "///") {
                break;
            }
            content.remove_prefix(first + 3);
            if (!content.empty() && content.front() == ' ') {
                content.remove_prefix(1);
            }
            content = content.substr(0, max_completion_doc_bytes + 1);
            bytes += content.size() + 1;
            block.push_back(content);
        }
        auto& result = at->second;
        for (auto part = block.rbegin(); part != block.rend(); ++part) {
            if (!result.empty()) {
                result += '\n';
            }
            result += *part;
        }
        if (result.size() > max_completion_doc_bytes) {
            size_t cut = max_completion_doc_bytes;
            while (cut > 0 && (static_cast<unsigned char>(result[cut]) & 0xc0) == 0x80) {
                --cut;
            }
            result.resize(cut);
            result += "...";
        }
        return result;
    }
};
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
                    visible(owner, item.public_symbol)) {
                    function(owner, item, item.name, false);
                }
            }
            for (const auto& item : module.constants) {
                if (visible(owner, item.public_symbol)) {
                    add_described(item.name, ConstantItem, Items, owner, describe(owner, item));
                }
            }
            for (const auto& item : module.globals) {
                if (visible(owner, item.public_symbol)) {
                    add(entry(item.name, VariableItem, Items,
                              std::string(item.mutable_binding ? "var " : "let ") + item.name),
                        &owner, identifier_span(owner.source->text, item.span, item.name));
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
    }
    // `import m::{a, b}` names and `import m as x` modules of the root unit.
    void imports(bool values) {
        for (const auto& [name, symbol] : root.imported_symbols) {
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
            }
        }
        for (const auto& [name, index] : root.imports) {
            const auto& owner = *program.units.at(index);
            add(entry(name, ModuleItem, Modules, describe_module(owner).detail));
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
            add({"slice",
                 MethodItem,
                 Items,
                 "fn slice(start: usize, end: usize): T[]",
                 {},
                 snippets && call_snippets ? "slice(${1:start}, ${2:end})$0" : ""});
        }
        const auto found = program.structures->find(key);
        if (found == program.structures->end()) {
            return;
        }
        const auto& structure = *found->second;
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
        const auto prefix = structure.name + '.';
        for (const auto& item : owner->module.functions) {
            if (item.name.starts_with(prefix) && item.receiver != static_only &&
                visible(*owner, item.public_symbol)) {
                function(*owner, item, item.name.substr(prefix.size()), item.receiver);
            }
        }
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
    // Probe analyses (D207): a text that already spells the probe gets scope completion only.
    std::shared_ptr<Analysis> analyzed;
    if (text.find(probe_identifier) == std::string::npos) {
        Overlays sources;
        collect_overlays(sources);
        for (auto& candidate : probe_texts(text, start, end, lexical)) {
            Document probe_document;
            probe_document.uri = document.uri;
            probe_document.key = document.key;
            probe_document.path = document.path;
            probe_document.version = document.version;
            probe_document.text = std::move(candidate);
            auto result = analyze(probe_document, sources, *target, true);
            ++stats.probe_analyses;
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
    std::vector<Candidate> candidates;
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
        }
        items.push(std::move(item));
    }
    return Json::object()
        .set("isIncomplete", Json::boolean(incomplete))
        .set("items", std::move(items));
}
} // namespace crux::lsp
