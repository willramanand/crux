#include "formatter.hpp"

namespace crux {
namespace {
using Role = SyntaxLayout::Role;
struct Item {
    std::string text;
    Span span;
    Role role = SyntaxLayout::None;
    Token::Kind kind = Token::Symbol;
    bool comment = false, line_comment = false, statement_end = false;
    char arm_layout = 0; // an `if` expression arm (IfArm): 0 undecided, 1 one line, 2 broken
};
struct Syntax {
    SyntaxLayout layout;
    std::vector<Trivia> trivia;
    std::vector<size_t> statement_ends;
};
void statement_ends(const Stmt& statement, std::vector<size_t>& ends);
void expression_ends(const Expr& expression, std::vector<size_t>& ends) {
    for (const auto& argument : expression.args) {
        expression_ends(*argument, ends);
    }
    for (const auto& arm : expression.arms) {
        if (arm->expr) {
            expression_ends(*arm->expr, ends);
        }
        if (arm->body) {
            statement_ends(*arm->body, ends);
        }
    }
}
void statement_ends(const Stmt& statement, std::vector<size_t>& ends) {
    if (statement.kind == Stmt::Match && !statement.if_let_pattern) {
        ends.push_back(statement.expr->span.end);
    }
    for (const auto& child : statement.statements) {
        statement_ends(*child, ends);
    }
    for (const auto* child : {statement.body.get(), statement.otherwise.get(), statement.init.get(),
                              statement.increment.get()}) {
        if (child) {
            statement_ends(*child, ends);
        }
    }
    for (const auto* expression :
         {statement.expr.get(), statement.place.get(), statement.condition.get()}) {
        if (expression) {
            expression_ends(*expression, ends);
        }
    }
}
Syntax syntax(Source& source) {
    source.validate();
    Syntax result;
    auto tokens = lex(source, &result.trivia);
    result.layout.tokens.reserve(tokens.size());
    auto module = parse(source, tokens, &result.layout);
    if (!source.diagnostics.empty()) {
        throw Stop{};
    }
    for (const auto& function : module.functions) {
        statement_ends(*function.body, result.statement_ends);
    }
    for (const auto& interface : module.interfaces) {
        for (const auto& requirement : interface.requirements) {
            if (requirement.body) {
                statement_ends(*requirement.body, result.statement_ends);
            }
        }
    }
    for (const auto& constant : module.constants) {
        expression_ends(*constant.expr, result.statement_ends);
    }
    auto annotation_ends = [&](const auto& declarations) {
        for (const auto& declaration : declarations) {
            if constexpr (requires { declaration.target_conditions; }) {
                for (const auto& condition : declaration.target_conditions) {
                    result.statement_ends.push_back(condition.span.end);
                }
            }
            if constexpr (requires { declaration.annotations; }) {
                for (const auto& annotation : declaration.annotations) {
                    result.statement_ends.push_back(annotation.span.end);
                }
            }
            if constexpr (requires { declaration.user_annotations; }) {
                for (const auto& annotation : declaration.user_annotations) {
                    result.statement_ends.push_back(annotation.span.end);
                }
            }
        }
    };
    for (const auto& condition : module.target_conditions) {
        result.statement_ends.push_back(condition.span.end); // RF1.b: before `module`
    }
    annotation_ends(module.imports);
    annotation_ends(module.functions);
    annotation_ends(module.structures);
    for (const auto& structure : module.structures) {
        annotation_ends(structure.fields);
    }
    annotation_ends(module.enumerations);
    for (const auto& enumeration : module.enumerations) {
        for (const auto& variant : enumeration.variants) {
            // H5.4b: a gated variant keeps its conditions on the variant's line (no end).
            for (const auto& annotation : variant.user_annotations) {
                result.statement_ends.push_back(annotation.span.end);
            }
            if (variant.discriminant) {
                expression_ends(*variant.discriminant, result.statement_ends);
            }
            for (const auto& field : variant.fields) {
                for (const auto& annotation : field.user_annotations) {
                    result.statement_ends.push_back(annotation.span.end);
                }
            }
        }
    }
    annotation_ends(module.constants);
    annotation_ends(module.globals);
    annotation_ends(module.aliases);
    // D-C85: interfaces too (an interface without methods has no function to carry them).
    annotation_ends(module.interfaces);
    // IS1 C2: `@target::os(..) u32 impl Hash;` and `type T.Name = X;` items. List items share
    // their struct's annotations (already ended above), so only statements add theirs.
    for (const auto& conformance : module.conformances) {
        if (conformance.statement) {
            for (const auto& condition : conformance.target_conditions) {
                result.statement_ends.push_back(condition.span.end);
            }
        }
    }
    annotation_ends(module.associated_definitions);
    // c-static-assert-ed4: an annotated static_assert item breaks after its annotation too.
    annotation_ends(module.static_asserts);
    for (const auto& global : module.globals) {
        if (global.initializer) { // null for `extern C let / var`
            expression_ends(*global.initializer, result.statement_ends);
        }
    }
    std::sort(result.statement_ends.begin(), result.statement_ends.end());
    return result;
}
size_t columns(const std::string& text) {
    return static_cast<size_t>(std::count_if(text.begin(), text.end(), [](char c) {
        return (static_cast<unsigned char>(c) & 0xc0) != 0x80 && c != '\r';
    }));
}
// Comment bytes as kept in the output. A line comment ends before its line terminator, so the
// `\r` of a CRLF end is not part of it (it would otherwise survive an `lf` rewrite); block
// comments are kept byte-for-byte, embedded line ends included.
std::string comment_text(const Source& source, const Trivia& trivia) {
    auto text = source.text.substr(trivia.span.start, trivia.span.end - trivia.span.start);
    if (trivia.kind == Trivia::LineComment) {
        while (!text.empty() && text.back() == '\r') {
            text.pop_back();
        }
    }
    return text;
}
// D206: the first line end outside block comments decides `auto`; no line end means LF.
FormatOptions::Newline detect_newline(const Source& source, const Syntax& syntax) {
    for (const auto& trivia : syntax.trivia) {
        size_t end = std::string::npos;
        if (trivia.kind == Trivia::Whitespace) {
            end = source.text.find('\n', trivia.span.start);
            if (end >= trivia.span.end) {
                end = std::string::npos;
            }
        } else if (trivia.kind == Trivia::LineComment && trivia.span.end < source.text.size()) {
            end = trivia.span.end; // the lexer stops a line comment at the '\n'
        }
        if (end != std::string::npos) {
            return end > 0 && source.text[end - 1] == '\r' ? FormatOptions::Crlf
                                                           : FormatOptions::Lf;
        }
    }
    return FormatOptions::Lf;
}
class Writer {
    const FormatOptions& options;
    std::string output;
    size_t column = 0, pending_lines = 0, line_ends = 0; // line_ends: terminators closing output
    bool pending_space = false;
    void budget(size_t extra) const {
        if (extra > source_size_limit() - output.size()) {
            throw FormatError("FMT0001", "formatted source would exceed " +
                                             source_size_limit_text() + "; source unchanged");
        }
    }
    void flush_lines() {
        if (pending_lines && !output.empty()) {
            const std::string_view ending = options.newline == FormatOptions::Crlf ? "\r\n" : "\n";
            if (line_ends < pending_lines) {
                budget((pending_lines - line_ends) * ending.size());
                for (size_t i = line_ends; i < pending_lines; ++i) {
                    output += ending;
                }
                line_ends = pending_lines;
            }
            column = 0;
        }
        pending_lines = 0;
    }

  public:
    size_t depth = 0;
    explicit Writer(const FormatOptions& options) : options(options) {}
    void space() {
        pending_space = true;
    }
    void tight() {
        pending_space = false;
    }
    void line(size_t count = 1) {
        pending_lines = std::max(pending_lines, count);
        pending_space = false;
    }
    void attach_comment() {
        if (pending_lines == 1 && !output.empty() && output.back() != '\n') {
            pending_lines = 0;
        }
        space();
    }
    bool fits(size_t length) const {
        const size_t start = pending_lines || column == 0 ? depth * options.indent_width
                                                          : column + (pending_space ? 1 : 0);
        return start + length <= options.line_width;
    }
    bool starts_line() const {
        return pending_lines || column == 0;
    }
    void write(const std::string& text) {
        flush_lines();
        if (column == 0) {
            budget(options.use_tabs ? depth : depth * options.indent_width);
            output.append(options.use_tabs ? depth : depth * options.indent_width,
                          options.use_tabs ? '\t' : ' ');
            column = depth * options.indent_width;
        } else if (pending_space && !output.empty() && output.back() != ' ' &&
                   output.back() != '\t') {
            budget(1);
            output += ' ';
            ++column;
        }
        pending_space = false;
        budget(text.size());
        output += text;
        line_ends = 0;
        const auto newline = text.find_last_of('\n');
        column = newline == std::string::npos ? column + columns(text)
                                              : columns(text.substr(newline + 1));
    }
    std::string finish() {
        line();
        flush_lines();
        return std::move(output);
    }
};
bool space_between(const Item* previous, const Item& current) {
    if (!previous) {
        return false;
    }
    const auto& left = previous->text;
    const auto& right = current.text;
    if (right == "," || right == ";" || right == ":" || right == "::" ||
        current.role == SyntaxLayout::Suffix || current.role == SyntaxLayout::AngleClose) {
        return false;
    }
    // Ranges are tight everywhere (Rust-like): match value ranges `'a'..='z'`, `-128..=-1`, and
    // any other `..` / `..=` (slice ranges once they parse) print `a..b`, never `a .. b`.
    if (left == ".." || left == "..=" || right == ".." || right == "..=") {
        return false;
    }
    if (right == "." && current.role != SyntaxLayout::Prefix) {
        return previous->kind == Token::Number;
    }
    if (left == "." || left == "::" || left == "(" || left == "[" ||
        previous->role == SyntaxLayout::AngleOpen) {
        return false;
    }
    if (previous->role == SyntaxLayout::Prefix) {
        return left == "&" && right == "&";
    }
    if (current.role == SyntaxLayout::AngleOpen) {
        return left == "for";
    }
    if (right == "(") {
        if (current.role == SyntaxLayout::Tight) {
            return false;
        }
        if (current.role == SyntaxLayout::Control && previous->role == SyntaxLayout::AngleClose) {
            return false;
        }
        if (current.role == SyntaxLayout::List) {
            if (left == ")" || left == "]" || previous->role == SyntaxLayout::AngleClose) {
                return false;
            }
            if (previous->kind == Token::FloatNumber && !left.empty() &&
                (std::isalpha(static_cast<unsigned char>(left.back())) || left.back() == '_')) {
                return false;
            }
            if (previous->kind != Token::Word) {
                return true;
            }
            static constexpr std::array<std::string_view, 18> spaced_words{
                "let", "var",   "return", "match", "in", "yield", "discard", "defer", "move",
                "try", "await", "spawn",  "else",  "as", "if",    "while",   "for",   "fails"};
            return std::find(spaced_words.begin(), spaced_words.end(), left) != spaced_words.end();
        }
        return true;
    }
    // Array suffixes and indexes attach to their operand; array literals are spaced operands.
    if (right == "[") {
        return current.role != SyntaxLayout::Tight;
    }
    return true;
}
class Formatter {
    const Source& source;
    const FormatOptions& options;
    std::vector<Item> items;
    std::vector<size_t> closing;
    std::set<size_t> extra_commas;
    Writer out;
    bool hard(Role role) const {
        return role == SyntaxLayout::Block || role == SyntaxLayout::Members ||
               role == SyntaxLayout::Enum || role == SyntaxLayout::Match;
    }
    bool opening(const Item& item) const {
        return !item.comment && (item.text == "(" || item.text == "{" || item.text == "[" ||
                                 item.role == SyntaxLayout::AngleOpen);
    }
    bool newline_between(size_t left, size_t right, size_t minimum = 1) const {
        const auto gap = std::string_view(source.text).substr(left, right - left);
        return static_cast<size_t>(std::count(gap.begin(), gap.end(), '\n')) >= minimum;
    }
    std::optional<size_t> flat_width(size_t begin, size_t end) const {
        size_t length = 2;
        for (size_t i = begin + 1; i < end; ++i) {
            const auto& item = items[i];
            if (item.line_comment || item.statement_end ||
                item.text.find('\n') != std::string::npos ||
                (item.comment && (newline_between(items[i - 1].span.end, item.span.start) ||
                                  newline_between(item.span.end, items[i + 1].span.start))) ||
                (opening(item) && hard(item.role) && closing[i] > i + 1)) {
                return {};
            }
            length += columns(item.text) + 1;
        }
        return length;
    }
    // D1122: the arms of the `if` expression chain whose first arm opens at `first` (`if c {
    // a } else if d { b } else { e }`) stay on one line when the chain from that `{` to its
    // last `}` fits and every arm is just its value; otherwise every arm breaks.
    void if_chain(size_t first) {
        std::vector<size_t> arms{first};
        size_t last = closing[first];
        while (last + 2 < items.size() && !items[last + 1].comment &&
               items[last + 1].text == "else") {
            size_t k = last + 2;
            while (k < items.size() &&
                   !(opening(items[k]) && items[k].role == SyntaxLayout::IfArm)) {
                k = opening(items[k]) ? closing[k] + 1 : k + 1;
            }
            if (k >= items.size()) {
                break;
            }
            arms.push_back(k);
            last = closing[k];
        }
        // A statement in an arm (its `;`) breaks the chain.
        bool values = true;
        for (size_t k = first + 1; k < last && values; ++k) {
            values = items[k].comment || items[k].text != ";";
        }
        const auto width = values ? flat_width(first, last) : std::nullopt;
        const char layout = width && out.fits(*width) ? 1 : 2;
        for (const size_t arm : arms) {
            items[arm].arm_layout = layout;
        }
    }
    bool multiline(size_t begin, size_t end) const {
        if (end == begin + 1) {
            return false;
        }
        if (items[begin].role == SyntaxLayout::IfArm) {
            return items[begin].arm_layout != 1;
        }
        if (hard(items[begin].role)) {
            return true;
        }
        auto width = flat_width(begin, end);
        if (!width) {
            return true;
        }
        if (items[begin].role != SyntaxLayout::List) {
            return false;
        }
        if (options.wrapping == FormatOptions::Always) {
            return true;
        }
        if (options.wrapping == FormatOptions::Preserve) {
            return newline_between(items[begin].span.end, items[end].span.start);
        }
        return !out.fits(*width);
    }
    // `[value; count]` takes no trailing comma: its top level holds a `;`.
    bool repeat_literal(size_t begin, size_t end) const {
        for (size_t i = begin + 1; i < end; ++i) {
            if (opening(items[i])) {
                i = closing[i];
            } else if (!items[i].comment && items[i].text == ";") {
                return true;
            }
        }
        return false;
    }
    void suffix(size_t index, bool multi) {
        if (extra_commas.contains(index)) {
            out.tight();
            out.write(",");
            if (multi) {
                out.line();
            }
        }
    }
    // A signature's `from a, b` (contextual `from`: not a field `from:`, a binding or a call).
    bool borrow_sources(size_t i, size_t end, const Item* previous) const {
        if (items[i].text != "from" || !previous || i + 1 >= end || items[i + 1].comment) {
            return false;
        }
        static constexpr std::array<std::string_view, 6> not_before{"{",   ",",   "(",
                                                                    "let", "var", "."};
        static constexpr std::array<std::string_view, 7> not_after{":", "=", "(", ".",
                                                                   ",", ";", ")"};
        return std::find(not_before.begin(), not_before.end(), previous->text) ==
                   not_before.end() &&
               std::find(not_after.begin(), not_after.end(), items[i + 1].text) == not_after.end();
    }
    void render(size_t begin, size_t end, Role context, bool multi) {
        const Item* previous = nullptr;
        // IS1 C2: `struct S impl A, B {` / `u32 impl A, B;`: the conformance list's commas stay on
        // the head line (a top-level `,` otherwise breaks).
        bool conformance_head = false;
        for (size_t i = begin; i < end; ++i) {
            const auto& item = items[i];
            // R4-14 (D949): `fn f(..): &T from a, b {` keeps its source list on the head line too.
            if (!item.comment && (item.text == "impl" || borrow_sources(i, end, previous))) {
                conformance_head = true;
            } else if (!item.comment && (item.text == ";" || item.text == "{")) {
                conformance_head = false;
            }
            if (multi && i > 0 && out.starts_line() &&
                newline_between(items[i - 1].span.end, item.span.start, 2)) {
                out.line(2);
            }
            if (item.comment) {
                if (i > 0 && !newline_between(items[i - 1].span.end, item.span.start)) {
                    out.attach_comment();
                } else {
                    out.line();
                }
                out.write(item.text);
                if (item.line_comment || item.text.find('\n') != std::string::npos ||
                    (i + 1 < items.size() &&
                     newline_between(item.span.end, items[i + 1].span.start))) {
                    out.line();
                } else {
                    out.space();
                }
                continue;
            }
            if (space_between(previous, item)) {
                out.space();
            }
            if (opening(item)) {
                const size_t last = closing[i];
                if (item.role == SyntaxLayout::IfArm && item.arm_layout == 0) {
                    if_chain(i);
                }
                const bool wrapped = multiline(i, last);
                if ((hard(item.role) || (item.role == SyntaxLayout::IfArm && wrapped)) &&
                    options.braces == FormatOptions::NextLine) {
                    out.line();
                }
                out.write(item.text);
                // D1104: an import group `a::{X, Y}` and receiver view `.{a, &b}` stay tight.
                const bool padded =
                    item.text == "{" && last > i + 1 &&
                    !(previous && (previous->text == "::" || previous->text == "."));
                if (wrapped) {
                    out.line();
                    ++out.depth;
                    if (options.commas == FormatOptions::Multiline &&
                        (item.role == SyntaxLayout::List || item.role == SyntaxLayout::Enum)) {
                        size_t tail = last - 1;
                        while (tail > i && items[tail].comment) {
                            --tail;
                        }
                        if (tail > i && items[tail].text != "," && !repeat_literal(i, last)) {
                            extra_commas.insert(tail);
                        }
                    }
                } else if (padded) {
                    out.space();
                }
                render(i + 1, last, item.role, wrapped);
                if (wrapped) {
                    --out.depth;
                    out.line();
                } else {
                    out.tight();
                    if (padded) {
                        out.space();
                    }
                }
                out.write(items[last].text);
                suffix(last, multi);
                if (item.role == SyntaxLayout::Block || item.role == SyntaxLayout::Members ||
                    item.role == SyntaxLayout::Enum || items[last].statement_end) {
                    const auto next = last + 1 < end ? items[last + 1].text : "";
                    if (next != "else" && next != "," && next != ";" && next != ")") {
                        out.line();
                    }
                }
                previous = &items[last];
                i = last;
                continue;
            }
            out.write(item.text);
            suffix(i, multi);
            if (item.text == ";") {
                // `for (init; condition; step)` and repeat literals `[value; count]` stay on a
                // line.
                if (context == SyntaxLayout::Control || context == SyntaxLayout::List) {
                    out.space();
                } else {
                    out.line();
                }
            } else if (item.text == ",") {
                if (multi && context != SyntaxLayout::Control && !conformance_head) {
                    out.line();
                } else {
                    out.space();
                }
            } else if (item.statement_end) {
                const auto next = i + 1 < end ? items[i + 1].text : "";
                if (next != "else" && next != "," && next != ";" && next != ")") {
                    out.line();
                }
            }
            previous = &item;
        }
    }

    // A pattern bound's `-` (parser pattern_literal) carries no Prefix role: mark it when it
    // starts a pattern alternative or range end, so `-5..=-1` is not printed `- 5..=- 1`.
    void mark_pattern_signs() {
        const Item* before = nullptr;
        for (size_t i = 0; i < items.size(); ++i) {
            auto& item = items[i];
            if (item.comment) {
                continue;
            }
            if (item.text == "-" && item.role == SyntaxLayout::None && before &&
                (before->text == "..=" || before->text == ".." || before->text == "|" ||
                 before->text == "," || before->text == "{" || before->text == "(" ||
                 before->text == ":") &&
                i + 1 < items.size() && items[i + 1].kind == Token::Number) {
                item.role = SyntaxLayout::Prefix;
            }
            before = &item;
        }
    }

  public:
    Formatter(const Source& source, const Syntax& syntax, const FormatOptions& options)
        : source(source), options(options), out(options) {
        items.reserve(syntax.layout.tokens.size() + syntax.trivia.size());
        for (const auto& token : syntax.layout.tokens) {
            items.push_back(
                {token.text, token.span, syntax.layout.role_at(token.span.start), token.kind});
            items.back().statement_end = std::binary_search(
                syntax.statement_ends.begin(), syntax.statement_ends.end(), token.span.end);
        }
        for (const auto& trivia : syntax.trivia) {
            if (trivia.kind == Trivia::LineComment || trivia.kind == Trivia::BlockComment) {
                items.push_back({comment_text(source, trivia), trivia.span, SyntaxLayout::None,
                                 Token::Symbol, true, trivia.kind == Trivia::LineComment});
            }
        }
        std::sort(items.begin(), items.end(), [](const auto& left, const auto& right) {
            return left.span.start < right.span.start;
        });
        mark_pattern_signs();
        closing.resize(items.size());
        std::vector<size_t> stack;
        for (size_t i = 0; i < items.size(); ++i) {
            if (opening(items[i])) {
                stack.push_back(i);
            } else if (!items[i].comment &&
                       (items[i].text == ")" || items[i].text == "}" || items[i].text == "]" ||
                        items[i].role == SyntaxLayout::AngleClose)) {
                if (stack.empty()) {
                    throw std::logic_error("formatter delimiter mismatch");
                }
                closing[stack.back()] = i;
                stack.pop_back();
            }
        }
        if (!stack.empty()) {
            throw std::logic_error("formatter unclosed delimiter");
        }
    }
    std::string run() {
        render(0, items.size(), SyntaxLayout::None, true);
        auto text = out.finish();
        return source.text.starts_with("\xef\xbb\xbf") ? "\xef\xbb\xbf" + text : text;
    }
};
std::vector<std::string> signature(const Source& source, const Syntax& syntax) {
    std::vector<std::pair<size_t, std::string>> pieces;
    pieces.reserve(syntax.layout.tokens.size() + syntax.trivia.size());
    for (size_t i = 0; i < syntax.layout.tokens.size(); ++i) {
        const auto& token = syntax.layout.tokens[i];
        if (token.text == "," && i + 1 < syntax.layout.tokens.size() &&
            (syntax.layout.tokens[i + 1].text == ")" || syntax.layout.tokens[i + 1].text == "}" ||
             syntax.layout.tokens[i + 1].text == "]")) {
            continue;
        }
        pieces.push_back({token.span.start, std::to_string(token.kind) + ':' + token.text});
    }
    for (const auto& trivia : syntax.trivia) {
        if (trivia.kind != Trivia::Whitespace) {
            pieces.push_back({trivia.span.start, "trivia:" + comment_text(source, trivia)});
        }
    }
    std::sort(pieces.begin(), pieces.end());
    std::vector<std::string> result;
    result.reserve(pieces.size());
    for (const auto& piece : pieces) {
        result.push_back(piece.second);
    }
    return result;
}
} // namespace
std::string format_source(Source& source, const FormatOptions& options) {
    if (options.indent_width < 1 || options.indent_width > 16 || options.line_width < 40 ||
        options.line_width > 240 ||
        (options.braces != FormatOptions::Attached && options.braces != FormatOptions::NextLine) ||
        (options.wrapping != FormatOptions::Width && options.wrapping != FormatOptions::Preserve &&
         options.wrapping != FormatOptions::Always) ||
        (options.commas != FormatOptions::Keep && options.commas != FormatOptions::Multiline) ||
        (options.newline != FormatOptions::Auto && options.newline != FormatOptions::Lf &&
         options.newline != FormatOptions::Crlf)) {
        source.fail("E0005", "invalid formatter configuration", {0, 0});
    }
    auto original = syntax(source);
    // The output carries one line end everywhere outside comments, so the reformat below
    // (`auto` again, on the output) picks the same one.
    auto resolve = [&](const Source& text, const Syntax& tree) {
        FormatOptions resolved = options;
        if (resolved.newline == FormatOptions::Auto) {
            resolved.newline = detect_newline(text, tree);
        }
        return resolved;
    };
    auto result = Formatter(source, original, resolve(source, original)).run();
    if (result.size() > source_size_limit()) {
        source.fail("E0002", "formatted source exceeds " + source_size_limit_text(), {0, 0});
    }
    Source formatted{source.path, result, {}};
    try {
        auto checked = syntax(formatted);
        if (signature(source, original) == signature(formatted, checked) &&
            Formatter(formatted, checked, resolve(formatted, checked)).run() == result) {
            return result;
        }
    } catch (const Stop&) {
        source.fail("E0902", "formatter could not reparse its output; source unchanged", {0, 0});
    }
    source.fail("E0902", "formatter cannot safely preserve this syntax; source unchanged", {0, 0});
}
} // namespace crux
