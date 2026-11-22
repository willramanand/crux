#include "crux.hpp"
#include "stack.hpp"

#include <cctype>
#include <deque>
#include <memory>
#include <unordered_map>

namespace crux {
static bool alpha(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}
static bool digit(char c) {
    return c >= '0' && c <= '9';
}
bool reserved_word(std::string_view word) {
    static const std::set<std::string, std::less<>> reserved = {
        "fn",       "pub",     "public",  "module", "import",  "let",    "var",       "const",
        "type",     "if",      "else",    "while",  "for",     "return", "break",     "continue",
        "true",     "false",   "null",    "as",     "mut",     "own",    "move",      "new",
        "struct",   "enum",    "match",   "fails",  "try",     "defer",  "drop",      "unsafe",
        "extern",   "export",  "async",   "await",  "spawn",   "tasks",  "interface", "impl",
        "distinct", "discard", "reflect", "inline", "noinline"};
    return reserved.contains(word);
}
bool valid_identifier(std::string_view word) {
    if (word.empty() || !alpha(word.front()) || reserved_word(word)) {
        return false;
    }
    return std::all_of(word.begin(), word.end(), [](char c) { return alpha(c) || digit(c); });
}
// Extent of the raw literal `"""..."""` starting at `start` (string-format.md F0): from the
// opening run N to the next run of exactly N quotes (a longer run = E0007). decode_text checks
// the shape and the indentation rule.
static size_t scan_raw_text(Source& s, size_t start) {
    const size_t n = s.text.size();
    size_t i = start, quotes = 0;
    while (i < n && s.text[i] == '"') {
        ++i, ++quotes;
    }
    for (;;) {
        if (i >= n) {
            s.fail("E0007", "unterminated raw text literal", {start, i});
        }
        if (s.text[i] != '"') {
            ++i;
            continue;
        }
        size_t run = 0;
        while (i < n && s.text[i] == '"') {
            ++i, ++run;
        }
        if (run > quotes) {
            s.fail("E0007", "a raw text literal closes with exactly as many quotes as it opens",
                   {i - run, i});
        }
        if (run == quotes) {
            return i;
        }
    }
}
// Extent of the one-line literal `"..."` starting at `start`.
static size_t scan_plain_text(Source& s, size_t start) {
    const size_t n = s.text.size();
    size_t i = start + 1;
    while (i < n && s.text[i] != '"') {
        if (s.text[i] == '\r' || s.text[i] == '\n') {
            s.fail("E0007", "a text literal cannot contain an unescaped newline", {start, i});
        }
        if (s.text[i] == '\\') {
            if (++i >= n) {
                break;
            }
            if (s.text[i] == '\r' || s.text[i] == '\n') {
                s.fail("E0007", "a text escape cannot continue across a newline", {start, i});
            }
        }
        ++i;
    }
    if (i == n) {
        s.fail("E0007", "unterminated text literal", {start, i});
    }
    return i + 1;
}
// Extent + holes of each interpolated literal one parse scanned, by its `$` offset: a nested
// literal is scanned once, not again at every enclosing level (linear in the literal).
struct InterpolationScan {
    size_t end;
    std::vector<InterpolationHole> holes;
};
using InterpolationScans = std::unordered_map<size_t, InterpolationScan>;
static size_t scan_interpolated(Source& s, size_t start, std::vector<InterpolationHole>* holes,
                                size_t depth = 0, InterpolationScans* scans = nullptr);
// Hole starting at its `{` (`at`): skips nested literals and brackets, splits at `,` / `:` at
// depth 0 (`::` never splits, D604), format text runs to the closing `}` (C#).
static InterpolationHole scan_hole(Source& s, size_t at, size_t nesting,
                                   InterpolationScans* scans) {
    const size_t n = s.text.size();
    InterpolationHole hole{at, std::string::npos, 0};
    size_t i = at + 1, depth = 0;
    for (;;) {
        if (i >= n) {
            s.fail("E0007", "unterminated interpolation hole: expected '}'", {at, i});
        }
        const char c = s.text[i];
        if (s.text.compare(i, 2, "//") == 0) {
            // Comments inside a hole are trivia (C#): their braces and quotes do not count.
            while (i < n && s.text[i] != '\n') {
                ++i;
            }
        } else if (s.text.compare(i, 2, "/*") == 0) {
            const auto end = s.text.find("*/", i + 2);
            if (end == std::string::npos) {
                s.fail("E0006", "unterminated block comment", {i, n});
            }
            i = end + 2;
        } else if (c == '$' && s.text.compare(i, 2, "$\"") == 0) {
            i = scan_interpolated(s, i, nullptr, nesting + 1, scans);
        } else if (c == '"') {
            i = s.text.compare(i, 3, "\"\"\"") == 0 ? scan_raw_text(s, i) : scan_plain_text(s, i);
        } else if (c == '\'') {
            scan_char_literal(s, i);
        } else if (c == '(' || c == '[' || c == '{') {
            ++depth, ++i;
        } else if ((c == ')' || c == ']') && depth > 0) {
            --depth, ++i;
        } else if (c == '}') {
            if (depth == 0) {
                hole.close = i;
                if (hole.split == std::string::npos) {
                    hole.split = i;
                }
                return hole;
            }
            --depth, ++i;
        } else if (c == ':' && s.text.compare(i, 2, "::") == 0) {
            i += 2;
        } else if (depth == 0 && c == ':') {
            if (hole.split == std::string::npos) {
                hole.split = i;
            }
            // Format text: no escapes, runs to the closing brace.
            while (i < n && s.text[i] != '}' && s.text[i] != '\n' && s.text[i] != '"') {
                ++i;
            }
            if (i >= n || s.text[i] != '}') {
                s.fail("E0007", "unterminated interpolation format: expected '}'", {at, i});
            }
        } else if (depth == 0 && c == ',' && hole.split == std::string::npos) {
            hole.split = i++;
        } else {
            ++i;
        }
    }
}
// Extent of `$"..."` / `$"""..."""` starting at its `$`; records each hole when `holes` is set.
// Text segments: `{{` / `}}` = literal braces, a lone `}` = E0007; escapes only in `$"..."`.
static size_t scan_interpolated_body(Source& s, size_t start, std::vector<InterpolationHole>* holes,
                                     size_t depth, InterpolationScans* scans) {
    // Holes nest literals (`$"{$"{...}"}"`): the scan recurses per level and the parser
    // re-scans each level, so the shared stack-derived nesting limit bounds both (E0002).
    if (const size_t limit = depth_limits().nesting; depth > limit) {
        s.fail("E0002",
               "interpolated literal nesting exceeds the compiler's stack-derived limit of " +
                   std::to_string(limit) + " levels",
               {start, start + 2});
    }
    const size_t n = s.text.size();
    size_t i = start + 1, quotes = 0;
    while (i < n && s.text[i] == '"') {
        ++i, ++quotes;
    }
    if (quotes == 2) {
        return i; // `$""`: empty
    }
    const bool raw = quotes >= 3;
    for (;;) {
        if (i >= n) {
            s.fail("E0007", "unterminated interpolated text literal", {start, i});
        }
        const char c = s.text[i];
        if (c == '"') {
            if (!raw) {
                return i + 1;
            }
            size_t run = 0;
            while (i < n && s.text[i] == '"') {
                ++i, ++run;
            }
            if (run > quotes) {
                s.fail("E0007", "a raw text literal closes with exactly as many quotes as it opens",
                       {i - run, i});
            }
            if (run == quotes) {
                return i;
            }
        } else if (!raw && (c == '\r' || c == '\n')) {
            s.fail("E0007", "a text literal cannot contain an unescaped newline", {start, i});
        } else if (!raw && c == '\\') {
            ++i;
            if (i >= n || s.text[i] == '\r' || s.text[i] == '\n') {
                s.fail("E0007", "a text escape cannot continue across a newline", {start, i});
            }
            if (s.text[i] == 'u' && s.text.compare(i, 2, "u{") == 0) {
                while (i < n && s.text[i] != '}' && s.text[i] != '"' && s.text[i] != '\n') {
                    ++i;
                }
            }
            ++i;
        } else if ((c == '{' || c == '}') && i + 1 < n && s.text[i + 1] == c) {
            i += 2;
        } else if (c == '}') {
            s.fail("E0007", "a literal '}' in an interpolated text literal is written '}}'",
                   {i, i + 1});
        } else if (c == '{') {
            const auto hole = scan_hole(s, i, depth, scans);
            if (holes) {
                holes->push_back(hole);
            }
            i = hole.close + 1;
        } else {
            ++i;
        }
    }
}
static size_t scan_interpolated(Source& s, size_t start, std::vector<InterpolationHole>* holes,
                                size_t depth, InterpolationScans* scans) {
    if (!scans) {
        return scan_interpolated_body(s, start, holes, depth, nullptr);
    }
    if (const auto found = scans->find(start); found != scans->end()) {
        if (holes) {
            *holes = found->second.holes;
        }
        return found->second.end;
    }
    std::vector<InterpolationHole> own;
    const size_t end = scan_interpolated_body(s, start, &own, depth, scans);
    if (holes) {
        *holes = own;
    }
    scans->emplace(start, InterpolationScan{end, std::move(own)});
    return end;
}
// Lexes s.text[i, n): the whole file, or one interpolation hole's expression (string-format.md
// F0; the hole's extent was already scanned, so no token crosses n).
// With `scans` (a hole), a nested `$"` token keeps only its opener as text: the parser reads
// it by span, and copying the whole literal at every level would be quadratic.
static std::vector<Token> lex_range(Source& s, size_t i, size_t n, std::vector<Trivia>* trivia,
                                    InterpolationScans* scans = nullptr) {
    std::vector<Token> out;
    while (i < n) {
        char c = s.text[i];
        size_t start = i;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            ++i;
            while (i < n && (s.text[i] == ' ' || s.text[i] == '\t' || s.text[i] == '\r' ||
                             s.text[i] == '\n')) {
                ++i;
            }
            if (trivia) {
                trivia->push_back({Trivia::Whitespace, {start, i}});
            }
            continue;
        }
        if (s.text.compare(i, 2, "//") == 0) {
            while (i < n && s.text[i] != '\n') {
                ++i;
            }
            if (trivia) {
                trivia->push_back({Trivia::LineComment, {start, i}});
            }
            continue;
        }
        if (s.text.compare(i, 2, "/*") == 0) {
            i += 2;
            auto end = s.text.find("*/", i);
            if (end == std::string::npos) {
                s.fail("E0006", "unterminated block comment", {start, n});
            }
            i = end + 2;
            if (trivia) {
                trivia->push_back({Trivia::BlockComment, {start, i}});
            }
            continue;
        }
        Token::Kind kind = Token::Symbol;
        if (c == '$' && s.text.compare(i, 2, "$\"") == 0) {
            // Interpolated `$"..."` / `$"""..."""` (string-format.md F0): one Text token; the
            // parser splits it into text segments and hole expressions.
            kind = Token::Text;
            i = scan_interpolated(s, start, nullptr, 0, scans);
        } else if (s.text.compare(i, 3, "\"\"\"") == 0) {
            kind = Token::Text;
            i = scan_raw_text(s, start);
            decode_text(s, Token{s.text.substr(start, i - start), {start, i}, kind});
        } else if (c == '"') {
            kind = Token::Text;
            i = scan_plain_text(s, start);
            decode_text(s, Token{s.text.substr(start, i - start), {start, i}, kind});
        } else if (c == '\'' || (c == 'b' && s.text.compare(i, 2, "b'") == 0)) {
            kind = Token::Char;
            scan_char_literal(s, i);
        } else if (alpha(c)) {
            kind = Token::Word;
            while (i < n && (alpha(s.text[i]) || digit(s.text[i]))) {
                ++i;
            }
        } else if (digit(c)) {
            kind = Token::Number;
            if (s.text.compare(i, 2, "0x") == 0 || s.text.compare(i, 2, "0b") == 0) {
                while (i < n && (alpha(s.text[i]) || digit(s.text[i]))) {
                    ++i;
                }
            } else {
                while (i < n && (digit(s.text[i]) || s.text[i] == '_')) {
                    ++i;
                }
                // `0..=9`: a `.` followed by `.` starts a range operator, not a fraction.
                if (i < n && s.text[i] == '.' && (i + 1 >= n || s.text[i + 1] != '.')) {
                    kind = Token::FloatNumber;
                    ++i;
                    while (i < n && (digit(s.text[i]) || s.text[i] == '_')) {
                        ++i;
                    }
                }
                if (i < n && (s.text[i] == 'e' || s.text[i] == 'E')) {
                    kind = Token::FloatNumber;
                    ++i;
                    if (i < n && (s.text[i] == '+' || s.text[i] == '-')) {
                        ++i;
                    }
                    while (i < n && (digit(s.text[i]) || s.text[i] == '_')) {
                        ++i;
                    }
                }
                while (i < n && (alpha(s.text[i]) || digit(s.text[i]))) {
                    ++i;
                }
            }
        } else {
            static const std::vector<std::string> pairs = {
                "<<=", ">>=", "+%=", "-%=", "*%=", "::", "==", "!=",  "<=", ">=",
                "&&",  "||",  "<<",  ">>",  "+%",  "-%", "*%", "+=",  "-=", "*=",
                "/=",  "%=",  "&=",  "|=",  "^=",  "??", "=>", "..=", ".."};
            bool found = false;
            for (const auto& op : pairs) {
                if (s.text.compare(i, op.size(), op) == 0) {
                    i += op.size();
                    found = true;
                    break;
                }
            }
            if (!found) {
                if (std::string("{}();,:.+-*/%<>=!~&|^?[]@").find(c) == std::string::npos) {
                    s.fail(c == '"' ? "E0901" : "E0100",
                           c == '"' ? "text literals are not implemented in this scalar slice"
                                    : "unexpected source character",
                           {i, i + 1});
                }
                ++i;
            }
        }
        const size_t kept = scans && c == '$' && kind == Token::Text
                                ? (s.text.compare(start, 4, "$\"\"\"") == 0 ? 4 : 2)
                                : i - start;
        out.push_back({s.text.substr(start, kept), {start, i}, kind});
    }
    out.push_back({"<eof>", {i, i}, Token::End});
    return out;
}
std::vector<InterpolationHole> interpolation_holes(Source& s, size_t start) {
    std::vector<InterpolationHole> holes;
    InterpolationScans scans;
    scan_interpolated(s, start, &holes, 0, &scans);
    return holes;
}
std::vector<Token> lex_interpolation_hole(Source& s, size_t from, size_t to) {
    InterpolationScans scans;
    return lex_range(s, from, to, nullptr, &scans);
}
std::vector<Token> lex(Source& s, std::vector<Trivia>* trivia) {
    size_t i = 0;
    if (s.text.starts_with("\xef\xbb\xbf")) {
        i = 3;
        if (trivia) {
            trivia->push_back({Trivia::ByteOrderMark, {0, i}});
        }
    }
    return lex_range(s, i, s.text.size(), trivia);
}

class Parser {
    Source& s;
    const std::vector<Token>& ts;
    SyntaxLayout* layout;
    // While an impl method body parses: the impl's target and associated types, so `Self` /
    // `Self.Name` in the body name them (R4c c2 slice 2). Null elsewhere.
    const Type* self_target = nullptr;
    const std::vector<AssociatedType>* self_types = nullptr;
    void mark(const Token& token, SyntaxLayout::Role role) {
        if (layout) {
            layout->mark(token.span.start, role);
        }
    }
    void mark_previous(SyntaxLayout::Role role) {
        mark(ts[pos - 1], role);
    }
    size_t pos = 0;
    // R4c c5 slice 2 (D475): the type parameters of the fn being parsed (signature + body), so
    // `T.Name` parses as an associated type path (any other `X.Y` type stays E0003).
    std::vector<std::string> type_parameter_names;
    // Parsing the type after `as`: a `*` there is multiplication, not a pointer suffix (D591).
    bool in_cast_type = false;
    struct CastTypeScope {
        Parser& p;
        bool outer;
        CastTypeScope(Parser& p, bool value) : p(p), outer(p.in_cast_type) {
            p.in_cast_type = value;
        }
        ~CastTypeScope() {
            p.in_cast_type = outer;
        }
        CastTypeScope(const CastTypeScope&) = delete;
        CastTypeScope& operator=(const CastTypeScope&) = delete;
    };
    // The last type_head ended in its own spelled `const T*` (not a parenthesized one): `?`
    // right after it is ambiguous, spec grammar notes ask for `(const T*)?`.
    bool spelled_const_pointer = false;
    // Statement-level resyncs so far: a function body that needed one is marked partial (D227).
    size_t resyncs = 0;
    // The declaration being parsed, from its name on: when it fails, a poisoned placeholder keeps
    // the name, so uses stay silent instead of reporting an unknown name (R3b.2, D227).
    struct Pending {
        enum class Kind {
            None,
            Function,
            Constant,
            Alias,
            Structure,
            Enumeration
        } kind = Kind::None;
        std::string name;
        size_t start = 0;
        bool visible = false;
        std::vector<TargetPredicate> conditions;
    } pending;
    // A function whose signature parsed and whose body then failed at declaration level.
    std::optional<Function> partial;
    std::optional<Token> type_remainder;
    size_t depth = 0;
    // Interpolated literal scans this parse and its hole parsers share (made on first use).
    std::shared_ptr<InterpolationScans> scans;
    // Recursion guards derived from this thread's stack (stack.hpp). Later passes recurse once
    // per syntax level too, so these also bound the checker, borrow analysis and lowering.
    const DepthLimits limits = depth_limits();
    struct Guard {
        Parser& p;
        explicit Guard(Parser& p) : p(p) {
            if (++p.depth > p.limits.nesting) {
                p.s.fail("E0002",
                         "nesting exceeds the compiler's stack-derived limit of " +
                             std::to_string(p.limits.nesting) + " levels",
                         p.peek().span);
            }
        }
        ~Guard() {
            --p.depth;
        }
    };
    const Token& peek() const {
        return type_remainder ? *type_remainder : ts[pos];
    }
    Token take() {
        auto t = peek();
        if (t.kind != Token::End) {
            if (layout) {
                layout->tokens.push_back(t);
            }
            type_remainder.reset();
            ++pos;
        }
        return t;
    }
    bool at(const std::string& x) const {
        return peek().text == x;
    }
    bool eat(const std::string& x) {
        if (!at(x)) {
            return false;
        }
        take();
        return true;
    }
    // D595: after `&`, `raw` starts a raw address when an operand follows it (`mut`, a word
    // other than a keyword that cannot start an operand, a literal or `*`); `&raw`, `&raw.f`,
    // `&raw(x)`, `&raw as T`, `&raw else` borrow a name `raw`.
    bool raw_address_follows() const {
        if (type_remainder || !at("raw") || pos + 1 >= ts.size()) {
            return false;
        }
        static const std::set<std::string, std::less<>> operand_keywords = {
            "mut", "true", "false", "null", "move", "new", "match", "try", "await"};
        const auto& next = ts[pos + 1];
        return (next.kind == Token::Word &&
                (!reserved_word(next.text) || operand_keywords.contains(next.text))) ||
               next.kind == Token::Number || next.kind == Token::Char || next.kind == Token::Text ||
               next.text == "*" ||
               // H2.2c (D661): `&raw (*p).f` is a raw address; a call of a fn named `raw` is
               // borrowed as `&(raw(..))`.
               next.text == "(";
    }
    bool visibility() {
        if (at("public")) {
            s.fail("E0003", "use 'pub' to expose a declaration; migrate legacy projects explicitly",
                   peek().span);
        }
        return eat("pub");
    }
    // c2 slice 4: a failed member of the interface / impl block opened at token `open` resyncs
    // to the next member (`fn`, `pub`, `type` between members) or the block's `}`, so later
    // members still parse in the block (Self in scope) instead of as top-level declarations.
    void recover_member(size_t open, size_t member_start) {
        const auto& code = s.diagnostics.back().code;
        if (code != "E0003" && code != "E0004" && code != "E0106") {
            throw Stop{};
        }
        if (const size_t limit = error_limit(); limit != 0 && s.diagnostics.size() >= limit) {
            s.fail("E0002", error_limit_note(limit), peek().span);
        }
        int brace_depth = 0; // braces open inside the member at the error point
        for (size_t i = open + 1; i < pos; ++i) {
            brace_depth += ts[i].text == "{" ? 1 : ts[i].text == "}" ? -1 : 0;
        }
        while (peek().kind != Token::End) {
            if (brace_depth <= 0) {
                if (at("}")) {
                    return;
                }
                if (pos > member_start && (at("fn") || at("pub") || at("type"))) {
                    return;
                }
                if (eat(";")) {
                    return;
                }
            }
            if (eat("{")) {
                ++brace_depth;
            } else if (eat("}")) {
                if (--brace_depth <= 0) {
                    return;
                }
            } else {
                take();
            }
        }
    }
    // IS1 A1: true at `Word {:: Word} [<..>] impl` (spec 20 `conformance_stmt` head). The
    // statement branch and recovery both use it, so `u32 impl Hash;`, `Vec<i32> impl I;` and
    // `m::T impl I;` resync at their target (not at `impl`, the legacy block keyword), and a
    // `later` word such as `c fn` keeps its E0901. Linear token scan, no recursion.
    bool conformance_statement_start() const {
        size_t i = pos;
        auto word = [&](size_t k) {
            return k < ts.size() && ts[k].kind == Token::Word && !reserved_word(ts[k].text);
        };
        if (!word(i)) {
            return false;
        }
        ++i;
        while (i + 1 < ts.size() && ts[i].text == "::" && word(i + 1)) {
            i += 2;
        }
        if (i < ts.size() && ts[i].text == "<") {
            long long angle_depth = 0;
            // Balanced `(..)` / `[..]` inside the args (`Vec<(A, B)>`, `Holder<[u8; 4]>`);
            // `;` only inside brackets.
            std::vector<char> nested;
            for (; i < ts.size(); ++i) {
                const auto& x = ts[i].text;
                if (ts[i].kind == Token::End || x == "{" || x == "}" || x == "=" ||
                    (x == ";" && (nested.empty() || nested.back() != ']'))) {
                    return false;
                }
                if (x == "(" || x == "[") {
                    nested.push_back(x == "(" ? ')' : ']');
                    continue;
                }
                if (x == ")" || x == "]") {
                    if (nested.empty() || nested.back() != x.front()) {
                        return false;
                    }
                    nested.pop_back();
                    continue;
                }
                if (!nested.empty()) {
                    continue;
                }
                if (x == "<") {
                    ++angle_depth;
                } else if (!x.empty() && x.front() == '>' &&
                           x.find_first_not_of('>') == std::string::npos) {
                    angle_depth -= static_cast<long long>(x.size());
                    if (angle_depth < 0) {
                        return false;
                    }
                    if (angle_depth == 0) {
                        ++i;
                        break;
                    }
                }
            }
        }
        return i < ts.size() && ts[i].text == "impl";
    }
    void recover(size_t origin, bool declaration) {
        const auto& code = s.diagnostics.back().code;
        if (code != "E0003" && code != "E0004" && code != "E0106") {
            throw Stop{};
        }
        if (const size_t limit = error_limit(); limit != 0 && s.diagnostics.size() >= limit) {
            s.fail("E0002", error_limit_note(limit), peek().span);
        }
        if (pos == origin && peek().kind != Token::End) {
            take();
        }
        int braces = 0;
        static const std::set<std::string> statement_starts = {
            "let",   "var",      "if",    "while", "for",    "return",
            "break", "continue", "match", "defer", "discard"};
        while (peek().kind != Token::End) {
            if (braces == 0) {
                if (declaration &&
                    (at("fn") || at("pub") || at("public") || at("const") || at("type") ||
                     at("struct") || at("enum") || at("drop") || at("interface") || at("impl") ||
                     conformance_statement_start())) {
                    return;
                }
                if (!declaration && (at("}") || statement_starts.contains(peek().text))) {
                    return;
                }
                if (!declaration && eat(";")) {
                    return;
                }
            }
            if (eat("{")) {
                ++braces;
            } else if (eat("}")) {
                if (braces > 0) {
                    --braces;
                } else if (declaration) {
                    return;
                }
            } else {
                take();
            }
        }
    }
    Token need(const std::string& x) {
        if (!at(x)) {
            s.fail("E0003", "expected '" + x + "', found '" + peek().text + "'", peek().span);
        }
        return take();
    }
    void validate_identifier(const Token& token) {
        if (token.kind != Token::Word || reserved_word(token.text)) {
            s.fail("E0003", "expected identifier", token.span);
        }
    }
    Token identifier() {
        validate_identifier(peek());
        return take();
    }
    // D678: a member after `.` may be the keyword `new` (`Uninit<T>.new()`, `fn Uninit.new`):
    // `new X` is prefix-only, so `.new` is never a heap allocation.
    Token member_name() {
        if (peek().kind == Token::Word && peek().text == "new") {
            return take();
        }
        return identifier();
    }
    std::vector<TargetPredicate> target_annotations() {
        std::vector<TargetPredicate> result;
        while (eat("@")) {
            auto start = ts[pos - 1];
            mark(start, SyntaxLayout::Prefix);
            auto space = identifier();
            if (space.text != "target") {
                s.fail("E0901",
                       "user-defined annotations remain unsupported; no annotation is ignored",
                       start.span);
            }
            need("::");
            auto predicate = identifier();
            if (predicate.text != "os" && predicate.text != "arch" && predicate.text != "family") {
                s.fail("E0120", "unknown built-in target predicate '" + predicate.text + "'",
                       predicate.span);
            }
            mark(need("("), SyntaxLayout::Tight);
            if (peek().kind != Token::Text) {
                s.fail("E0122", "target predicates require one compile-time string literal",
                       peek().span);
            }
            auto argument = take();
            auto value = decode_text(s, argument);
            auto end = need(")");
            if (!target_predicate_value(predicate.text, value)) {
                s.fail("E0121", "invalid value '" + value + "' for @target::" + predicate.text,
                       argument.span);
            }
            result.push_back({predicate.text, std::move(value), {start.span.start, end.span.end}});
        }
        return result;
    }
    std::string path(size_t* qualifiers = nullptr) {
        auto name = identifier().text;
        while (eat("::")) {
            name += '.' + identifier().text;
            if (qualifiers) {
                ++*qualifiers;
            }
        }
        return name;
    }
    Type type_head() {
        Guard guard(*this);
        if (eat("&")) {
            mark_previous(SyntaxLayout::Prefix);
            auto form = eat("mut") ? Type::MutableReference : Type::SharedReference;
            return Type::compose(form, type_head());
        }
        if (eat("own")) {
            return Type::compose(Type::Owner, type_head());
        }
        // H2.1a: `const T*` qualifies the innermost pointee: the first `*` suffix is const.
        const bool constant = eat("const");
        std::optional<Token> constant_token;
        if (constant) {
            constant_token = ts[pos - 1];
        }
        bool pending_const = constant;
        bool outer_const = false; // the outermost suffix is the spelled `const` pointer
        auto result = type_atom();
        // Postfix array / pointer suffixes apply left to right: `T[2][3]` is three `T[2]`
        // arrays, `T[4]*` a pointer to an array, `T*[4]` an array of pointers.
        // Each suffix is one nesting level for the shared limit: later passes recurse per level.
        std::deque<Guard> suffix_levels;
        while (at("[") || ((at("*") || at("*=")) && !in_cast_type)) {
            suffix_levels.emplace_back(*this);
            if (at("*=")) {
                // `let q:i32*=p;`: the lexer formed `*=`; take the `*` and leave `=`.
                split_first(SyntaxLayout::Suffix);
                result = Type::compose(pending_const ? Type::ConstPointer : Type::Pointer,
                                       std::move(result));
                outer_const = pending_const;
                pending_const = false;
                break;
            }
            if (at("*")) {
                mark(take(), SyntaxLayout::Suffix);
                result = Type::compose(pending_const ? Type::ConstPointer : Type::Pointer,
                                       std::move(result));
                outer_const = pending_const;
                pending_const = false;
                continue;
            }
            outer_const = false;
            auto opening = take();
            mark(opening, SyntaxLayout::Tight);
            if (at("]")) {
                s.fail("E0102", "unsized arrays exist only behind views; write Slice<T>",
                       opening.span);
            }
            // The length is a constant expression folded during type resolution; keep its
            // spelling for display before resolution.
            const size_t first = pos;
            std::shared_ptr<const Expr> length = expr();
            std::string text;
            for (size_t i = first; i < pos; ++i) {
                const auto& piece = ts[i].text;
                if (i > first && piece != ")" && piece != "::" && ts[i - 1].text != "(" &&
                    ts[i - 1].text != "::") {
                    text += ' ';
                }
                text += piece;
            }
            need("]");
            result = Type::array(std::move(result), 0, std::move(text));
            result.length_expr = std::move(length);
        }
        if (pending_const) {
            s.fail("E0003", "'const' in a type qualifies a raw pointee; write 'const T*'",
                   constant_token->span);
        }
        spelled_const_pointer = outer_const;
        return result;
    }
    void close_angle() {
        // In a type, consume one closing angle even when the lexer formed >= or >>.
        if (peek().text.size() > 1 && peek().text.starts_with('>')) {
            split_first(SyntaxLayout::AngleClose);
        } else {
            mark(need(">"), SyntaxLayout::AngleClose);
        }
    }
    // Consume the first character of a multi-character token (`>>`, `>=`, `*=`) in a type; the
    // rest stays as the next token.
    void split_first(SyntaxLayout::Role role) {
        auto remainder = peek();
        if (layout) {
            auto first = remainder;
            first.text = remainder.text.substr(0, 1);
            first.span.end = first.span.start + 1;
            layout->tokens.push_back(first);
            mark(first, role);
        }
        remainder.text.erase(0, 1);
        ++remainder.span.start;
        type_remainder = std::move(remainder);
    }
    // `<A, B>` after a type or expression name (R4c c1, D559): each argument is a type, or an
    // integer / char literal (optionally negated) for a `const` parameter. Richer constant
    // arguments arrive with const generics (c6).
    std::shared_ptr<const TypeArguments> type_arguments() {
        Guard guard(*this);
        mark(need("<"), SyntaxLayout::AngleOpen);
        if (at(">")) {
            s.fail("E0003", "a type argument list needs at least one argument", peek().span);
        }
        TypeArguments arguments;
        do {
            TypeArgument argument;
            argument.span.start = peek().span.start;
            if (peek().kind == Token::Number || peek().kind == Token::Char || at("-")) {
                if (at("-")) {
                    mark(peek(), SyntaxLayout::Prefix);
                }
                argument.value = pattern_literal();
            } else {
                argument.type = type();
            }
            argument.span.end = ts[pos - 1].span.end;
            arguments.push_back(std::move(argument));
        } while (eat(",") && !at(">"));
        close_angle();
        return std::make_shared<const TypeArguments>(std::move(arguments));
    }
    // `<T: A + B, const N: usize>` after a declaration name (R4c c1, D114).
    std::vector<GenericParam> generic_params() {
        std::vector<GenericParam> params;
        if (!at("<")) {
            return params;
        }
        Guard guard(*this);
        mark(take(), SyntaxLayout::AngleOpen);
        if (at(">")) {
            s.fail("E0003", "a generic parameter list needs at least one parameter", peek().span);
        }
        do {
            GenericParam param;
            const bool constant = eat("const");
            auto name = identifier();
            param.name = name.text;
            param.span = name.span;
            if (constant) {
                need(":");
                param.const_type = type();
            } else if (eat(":")) {
                do {
                    param.bounds.push_back(path());
                } while (eat("+"));
            }
            params.push_back(std::move(param));
        } while (eat(",") && !at(">"));
        close_angle();
        return params;
    }
    // Spec section 11 expression rule (D560): after a name, `<` opens a type-argument list when
    // the tokens up to its matching `>` can form one and that `>` is followed by `(`, `.`, `::`
    // or `{`; otherwise it is less-than. A token scan (stops at the first token no type argument
    // holds), so no backtracking parse. One scan decides every `<` it passes (each candidate
    // keeps its own depth / paren base on a deque) and memoizes them, so `a < b, c < d, ...`
    // costs linear work, not one scan per `<` (c1 review: was quadratic).
    bool type_arguments_follow() const {
        if (type_remainder || !at("<")) {
            return false;
        }
        if (verdicts.empty()) {
            verdicts.assign(ts.size(), 0);
        }
        if (!verdicts[pos]) {
            scan_type_arguments(pos);
        }
        return verdicts[pos] == 1;
    }
    // Verdicts per `<` token index: 0 unknown, 1 type arguments, 2 less-than.
    mutable std::vector<int8_t> verdicts;
    // Tokens the scans visited (CRUX_INTERNAL_TYPE_SCAN test hook in parse()).
    mutable uint64_t scanned = 0;
    void scan_type_arguments(size_t from) const {
        struct Open {
            size_t at;
            long long height, parens;
        };
        std::deque<Open> open;
        long long height = 0, parens = 0;
        auto fail_all = [&] {
            for (const auto& o : open) {
                verdicts[o.at] = 2;
            }
            open.clear();
        };
        for (size_t i = from; i < ts.size(); ++i) {
            const auto& t = ts[i];
            const auto& x = t.text;
            const auto& before = i > from ? ts[i - 1].text : std::string();
            // The catch-all `else` below fails the same way but must stay last (it tests what the
            // earlier branches did not match), so the two cannot merge.
            // NOLINTNEXTLINE(bugprone-branch-clone)
            if (t.kind == Token::End) {
                fail_all();
            } else if (x == "<") {
                open.push_back({i, height, parens});
                ++height;
            } else if (!x.empty() && x.front() == '>') {
                // `>>` closes two lists; `>=` / `>>=` never end a type-argument list.
                if (x.find_first_not_of('>') != std::string::npos) {
                    fail_all();
                } else {
                    // A `>` inside parentheses opened after a candidate ends that candidate.
                    while (!open.empty() && open.front().parens < parens) {
                        verdicts[open.front().at] = 2;
                        open.pop_front();
                    }
                    height -= static_cast<long long>(x.size());
                    while (!open.empty() && open.back().height >= height) {
                        const auto& o = open.back();
                        bool closes = o.height == height;
                        if (closes) {
                            const auto& next = ts[i + 1].text;
                            closes = next == "(" || next == "." || next == "::" || next == "{";
                        }
                        verdicts[o.at] = closes ? 1 : 2;
                        open.pop_back();
                    }
                }
            } else if (x == "(") {
                // Only a parenthesized type: never a call such as `f(b)`.
                if (before != "<" && before != "," && before != "(" && before != "&" &&
                    before != "mut" && before != "own") {
                    fail_all();
                } else {
                    ++parens;
                }
            } else if (x == ")") {
                // A `)` that closes nothing opened after a candidate ends that candidate.
                while (!open.empty() && open.back().parens >= parens) {
                    verdicts[open.back().at] = 2;
                    open.pop_back();
                }
                --parens;
            } else if (x == "-") {
                if ((before != "<" && before != ",") || ts[i + 1].kind != Token::Number) {
                    fail_all();
                }
            } else if (x == "*") {
                // H2.3a: a postfix pointer (`size_of<u8*>()`, `T*?`), never `b * c`: the next
                // token must end or continue a type, not start an operand.
                const auto& next = ts[i + 1].text;
                if (!(next == ">" || next == ">>" || next == "," || next == "*" || next == "?" ||
                      next == "[" || next == ")")) {
                    fail_all();
                }
            } else if (t.kind == Token::Word) {
                const bool pointee =
                    x == "const" && (before == "<" || before == "," || before == "(");
                if (reserved_word(x) && x != "mut" && x != "own" && !pointee) {
                    fail_all();
                }
            } else if (t.kind != Token::Number && t.kind != Token::Char && x != "::" && x != "," &&
                       x != "&" && x != "?" && x != "[" && x != "]") {
                fail_all();
            }
            if (open.empty()) {
                scanned += i - from + 1;
                return;
            }
        }
        fail_all();
        scanned += ts.size() - from;
    }
    Type type_atom() {
        if (eat("(")) {
            // D591: `x as (u8*)` parses the pointer suffix; the checker refuses the cast.
            CastTypeScope scope(*this, false);
            auto result = type();
            need(")");
            return result;
        }
        if (at("extern")) {
            s.fail("E0901", "function types are not implemented", peek().span);
        }
        const auto path_start = peek().span.start;
        auto name = path();
        if (layout) {
            layout->type_paths.push_back({path_start, ts[pos - 1].span.end});
        }
        // R4c c2 (spec 11): `Self.Name` (or `T.Name` for a type parameter) names an associated
        // type.
        if (at(".") && (name == "Self" || std::ranges::find(type_parameter_names, name) !=
                                              type_parameter_names.end())) {
            take();
            name += '.' + identifier().text;
        }
        if (at(".")) {
            s.fail("E0003", "module-qualified types use '::', not '.'", peek().span);
        }
        if (name == "Result") {
            mark(need("<"), SyntaxLayout::AngleOpen);
            auto value = type();
            need(",");
            auto error = type();
            close_angle();
            return Type::result(std::move(value), std::move(error));
        }
        if (name == "Slice" || name == "SliceMut") {
            // Compiler-known views: internally a shared or mutable reference to an unsized array.
            mark(need("<"), SyntaxLayout::AngleOpen);
            auto element = type();
            close_angle();
            return Type::compose(name == "Slice" ? Type::SharedReference : Type::MutableReference,
                                 Type::array(std::move(element), Type::unsized));
        }
        Type result{name};
        if (at("<")) {
            result.args = type_arguments();
        }
        if (self_target && !result.args && (name == "Self" || name.starts_with("Self."))) {
            // R4c c2 slice 2: `Self` / `Self.Name` in an impl method body.
            return replace_self(result, *self_target, *self_types);
        }
        return result;
    }
    Type type() {
        Guard guard(*this);
        auto result = type_head();
        if (spelled_const_pointer && at("?")) {
            s.fail("E0003", "parenthesize a const pointer before '?': write '(const T*)?'",
                   peek().span);
        }
        if (eat("?")) {
            mark_previous(SyntaxLayout::Suffix);
            result = Type::compose(Type::Optional, std::move(result));
        }
        if (at("?") || at("??")) {
            s.fail("E0003", "repeated optional suffixes are forbidden", peek().span);
        }
        if ((at("*") && !in_cast_type) || at("[")) {
            s.fail("E0003", "parenthesize an optional before applying a pointer or array suffix",
                   peek().span);
        }
        if (at("<")) {
            s.fail("E0901", "generic types are not implemented", peek().span);
        }
        return result;
    }
    static int precedence(const std::string& op) {
        if (op == "??") {
            return 1;
        }
        if (op == "||") {
            return 2;
        }
        if (op == "&&") {
            return 3;
        }
        if (op == "|") {
            return 4;
        }
        if (op == "^") {
            return 5;
        }
        if (op == "&") {
            return 6;
        }
        if (op == "==" || op == "!=") {
            return 7;
        }
        if (op == "<" || op == "<=" || op == ">" || op == ">=") {
            return 8;
        }
        if (op == "<<" || op == ">>") {
            return 9;
        }
        if (op == "+" || op == "-" || op == "+%" || op == "-%") {
            return 10;
        }
        if (op == "*" || op == "/" || op == "%" || op == "*%") {
            return 11;
        }
        return 0;
    }
    void tree_limit(Expr& e) {
        // A call through a dotted name keeps its segments' depth (see the name fold in
        // postfix parsing).
        e.tree_depth =
            e.kind == Expr::Call ? 1 + static_cast<size_t>(std::ranges::count(e.text, '.')) : 1;
        for (const auto& arg : e.args) {
            e.tree_depth = std::max(e.tree_depth, arg->tree_depth + 1);
        }
        if (e.count) {
            e.tree_depth = std::max(e.tree_depth, e.count->tree_depth + 1);
        }
        for (const auto& arm : e.arms) {
            if (arm->expr) {
                e.tree_depth = std::max(e.tree_depth, arm->expr->tree_depth + 1);
            }
        }
        if (e.tree_depth > limits.expression) {
            s.fail("E0002",
                   "expression tree depth exceeds the compiler's stack-derived limit of " +
                       std::to_string(limits.expression),
                   e.span);
        }
    }
    void initializer(Expr& e) {
        mark_previous(SyntaxLayout::List);
        e.kind = Expr::Initializer;
        if (!at("}")) {
            do {
                e.field_names.push_back(identifier().text);
                need(":");
                e.args.push_back(expr());
            } while (eat(",") && !at("}"));
        }
        e.span.end = need("}").span.end;
        tree_limit(e);
    }
    // A match value pattern bound: an integer or char / byte literal, optionally negated.
    E pattern_literal() {
        auto start = peek().span.start;
        bool negative = eat("-");
        auto t = take();
        if (t.kind != Token::Number && t.kind != Token::Char) {
            s.fail("E0003", "expected a pattern: `_`, `.variant`, or an integer / char literal",
                   t.span);
        }
        if (negative && t.kind == Token::Char) {
            s.fail("E0003", "negative char literal: a char or byte pattern cannot be negated",
                   {start, t.span.end});
        }
        auto value = std::make_unique<Expr>();
        value->kind = Expr::Integer;
        value->text = t.text;
        if (t.kind == Token::Char) {
            value->literal = t.text.front() == 'b' ? Expr::Literal::Byte : Expr::Literal::Char;
            size_t at = t.span.start;
            value->text = std::to_string(scan_char_literal(s, at));
        }
        value->span = t.span;
        if (!negative) {
            return value;
        }
        auto unary = std::make_unique<Expr>();
        unary->kind = Expr::Unary;
        unary->text = "-";
        unary->span = {start, t.span.end};
        unary->args.push_back(std::move(value));
        return unary;
    }
    // `{{` / `}}` -> one brace in an interpolated text segment; escapes stay for decode_text.
    static std::string collapse_braces(std::string_view text, bool escapes) {
        std::string out;
        for (size_t i = 0; i < text.size(); ++i) {
            out += text[i];
            if (escapes && text[i] == '\\' && i + 1 < text.size()) {
                out += text[++i];
                if (text[i] == 'u' && i + 1 < text.size() && text[i + 1] == '{') {
                    for (++i; i < text.size() && text[i] != '}'; ++i) {
                        out += text[i];
                    }
                    if (i < text.size()) {
                        out += text[i];
                    }
                }
            } else if ((text[i] == '{' || text[i] == '}') && i + 1 < text.size() &&
                       text[i + 1] == text[i]) {
                ++i;
            }
        }
        return out;
    }
    // `$"..."` / `$"""..."""` (string-format.md F0): a left-nested `+` chain of text segments
    // and hole expressions marked `interpolation`. The checker folds it to one static literal
    // when every hole is constant text (D607) and refuses runtime holes (D600).
    E interpolated(const Token& t) {
        std::vector<InterpolationHole> holes;
        if (!scans) {
            scans = std::make_shared<InterpolationScans>();
        }
        scan_interpolated(s, t.span.start, &holes, 0, scans.get());
        std::vector<std::string> segments;
        if (t.text.starts_with("$\"\"\"")) {
            // Each hole reads as one U+0001 byte, so decode_raw sees the line structure
            // (newlines inside a hole are not content lines), the marks map its error offsets
            // back to the source, and the value splits at the holes. Copying only this level's
            // own text keeps nested `$"""` linear (a full copy per level was O(size x depth)).
            std::string masked;
            std::vector<RawHoleMark> marks;
            size_t at = t.span.start + 1;
            for (const auto& hole : holes) {
                masked.append(s.text, at, hole.open - at);
                marks.push_back({masked.size(), hole.close + 1 - hole.open});
                masked += '\x01';
                at = hole.close + 1;
            }
            masked.append(s.text, at, t.span.end - at);
            if (static_cast<size_t>(std::count(masked.begin(), masked.end(), '\x01')) !=
                holes.size()) {
                s.fail("E0007", "an interpolated raw text literal cannot hold U+0001", t.span);
            }
            const auto value = decode_raw_masked(
                s, Token{masked, {t.span.start + 1, t.span.end}, Token::Text}, marks);
            size_t from = 0;
            for (size_t i = 0; i <= holes.size(); ++i) {
                const size_t to = i < holes.size() ? value.find('\x01', from) : value.size();
                segments.push_back(
                    collapse_braces(std::string_view(value).substr(from, to - from), false));
                from = to + 1;
            }
        } else {
            size_t at = t.span.start + 2;
            for (size_t i = 0; i <= holes.size(); ++i) {
                const size_t to = i < holes.size() ? holes[i].open : t.span.end - 1;
                const auto text =
                    collapse_braces(std::string_view(s.text).substr(at, to - at), true);
                // The segment's own span (quotes stand on `$"` / the braces): escape errors
                // point inside it, at the escape when no `{{` / `}}` collapsed.
                segments.push_back(
                    decode_text(s, Token{'"' + text + '"', {at - 1, to + 1}, Token::Text}));
                at = i < holes.size() ? holes[i].close + 1 : at;
            }
        }
        const auto text = [&](std::string value) {
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Integer;
            e->literal = Expr::Literal::Text;
            e->text = std::move(value);
            e->span = t.span;
            return e;
        };
        const auto join = [&](E left, E right) {
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Binary;
            e->text = "+";
            e->interpolation = true;
            e->span = t.span;
            e->args.push_back(std::move(left));
            e->args.push_back(std::move(right));
            tree_limit(*e);
            return e;
        };
        E result = text(std::move(segments[0]));
        for (size_t i = 0; i < holes.size(); ++i) {
            const auto& hole = holes[i];
            if (hole.split != hole.close) {
                s.fail("E0901",
                       "interpolation alignment and format need runtime formatting (R5 String, "
                       "D600)",
                       {hole.split, hole.close});
            }
            const auto tokens = lex_range(s, hole.open + 1, hole.split, nullptr, scans.get());
            if (tokens.size() == 1) {
                s.fail("E0007", "an interpolation hole needs an expression",
                       {hole.open, hole.close + 1});
            }
            Parser inner(s, tokens, nullptr);
            inner.depth = depth;
            inner.scans = scans;
            auto value = inner.expr();
            if (inner.peek().kind != Token::End) {
                s.fail("E0003", "unexpected '" + inner.peek().text + "' in an interpolation hole",
                       inner.peek().span);
            }
            result = join(std::move(result), std::move(value));
            if (!segments[i + 1].empty()) {
                result = join(std::move(result), text(std::move(segments[i + 1])));
            }
        }
        return result;
    }
    E expr(int lowest = 1, bool named_initializer = true, bool statement_match = false) {
        Guard guard(*this);
        E left;
        auto t = take();
        if (t.text == "fn") {
            s.fail("E0901", "anonymous functions and closures are planned but not implemented",
                   t.span);
        }
        if (t.text == "@") {
            s.fail("E0122", "target annotations attach to top-level imports and declarations",
                   t.span);
        }
        if (t.text == "match") {
            left = std::make_unique<Expr>();
            left->kind = Expr::Match;
            left->args.push_back(expr(1, false));
            mark(need("{"), SyntaxLayout::Match);
            while (!at("}") && peek().kind != Token::End) {
                auto arm = std::make_unique<MatchArm>();
                arm->span.start = peek().span.start;
                if (eat("_")) {
                    arm->wildcard = true;
                } else if (at("ok") || at("err")) {
                    arm->positional = true;
                    arm->variant = '.' + take().text;
                    mark(need("("), SyntaxLayout::Tight);
                    if (!at(")")) {
                        arm->fields.push_back("payload");
                        arm->bindings.push_back(identifier().text);
                    }
                    need(")");
                } else if (!at(".")) {
                    // Integer / char literal and inclusive-range patterns, `|`-separated (D650).
                    do {
                        MatchArm::ValuePattern pattern;
                        pattern.span.start = peek().span.start;
                        pattern.low = pattern_literal();
                        if (at("..")) {
                            s.fail("E0003",
                                   "half-open ranges are not patterns; write an inclusive `a..=b`",
                                   peek().span);
                        }
                        if (eat("..=")) {
                            pattern.high = pattern_literal();
                        }
                        pattern.span.end = ts[pos - 1].span.end;
                        arm->values.push_back(std::move(pattern));
                    } while (eat("|"));
                } else {
                    mark(need("."), SyntaxLayout::Prefix);
                    arm->variant = '.' + identifier().text;
                    if (eat("{")) {
                        mark_previous(SyntaxLayout::List);
                        if (!at("}")) {
                            do {
                                auto name = identifier().text;
                                arm->fields.push_back(name);
                                arm->bindings.push_back(eat(":") ? identifier().text : name);
                            } while (eat(",") && !at("}"));
                        }
                        need("}");
                    }
                }
                need("=>");
                if (at("{")) {
                    arm->body = block();
                    eat(",");
                } else {
                    arm->expr = expr();
                    need(",");
                }
                arm->span.end = ts[pos - 1].span.end;
                left->arms.push_back(std::move(arm));
            }
            need("}");
        } else if (t.text == "try") {
            left = std::make_unique<Expr>();
            left->kind = Expr::Try;
            left->args.push_back(expr(12, named_initializer));
        } else if (t.text == ".") {
            mark(t, SyntaxLayout::Prefix);
            left = std::make_unique<Expr>();
            left->kind = Expr::Variant;
            left->text = '.' + identifier().text;
            if (named_initializer && eat("{")) {
                initializer(*left);
                left->kind = Expr::Variant;
            }
        } else if (t.text == "new") {
            left = std::make_unique<Expr>();
            left->kind = Expr::New;
            auto value = std::make_unique<Expr>();
            value->text = path(&value->module_segments);
            value->span.start = t.span.start;
            if (at("<")) {
                value->type_args = type_arguments();
            }
            need("{");
            initializer(*value);
            left->args.push_back(std::move(value));
        } else if (t.text == "&" && raw_address_follows()) {
            // `&raw place` / `&raw mut place` (D595: `raw` is contextual right after `&`).
            mark(t, SyntaxLayout::Prefix);
            take();
            left = std::make_unique<Expr>();
            left->kind = Expr::RawAddress;
            left->text = eat("mut") ? "&raw mut" : "&raw";
            left->args.push_back(expr(12, named_initializer));
        } else if (t.text == "&" || t.text == "*" || t.text == "move") {
            if (t.text != "move") {
                mark(t, SyntaxLayout::Prefix);
            }
            left = std::make_unique<Expr>();
            left->kind = t.text == "&"   ? Expr::Borrow
                         : t.text == "*" ? Expr::Dereference
                                         : Expr::Move;
            left->text = t.text == "&" && eat("mut") ? "&mut" : t.text;
            left->args.push_back(expr(12, named_initializer));
        } else if (t.text == "-" || t.text == "-%" || t.text == "+" || t.text == "!" ||
                   t.text == "~") {
            mark(t, SyntaxLayout::Prefix);
            left = std::make_unique<Expr>();
            left->kind = Expr::Unary;
            left->text = t.text;
            left->args.push_back(expr(12, named_initializer));
        } else if (t.text == "(") {
            left = expr();
            need(")");
            left->parenthesized = true;
        } else if (t.text == "[") {
            mark(t, SyntaxLayout::List);
            left = std::make_unique<Expr>();
            left->kind = Expr::ArrayLiteral;
            if (!at("]")) {
                left->args.push_back(expr());
                if (eat(";")) {
                    left->kind = Expr::ArrayRepeat;
                    left->count = expr();
                } else {
                    while (eat(",") && !at("]")) {
                        left->args.push_back(expr());
                    }
                }
            }
            need("]");
        } else if (t.kind == Token::Text && t.text.front() == '$') {
            left = interpolated(t);
        } else {
            left = std::make_unique<Expr>();
            left->text = t.text;
            if (t.text == "{") {
                left->text.clear();
                initializer(*left);
            } else if (t.kind == Token::Number) {
                left->kind = Expr::Integer;
            } else if (t.kind == Token::Char) {
                left->kind = Expr::Integer;
                left->literal = t.text.front() == 'b' ? Expr::Literal::Byte : Expr::Literal::Char;
                size_t at = t.span.start;
                left->text = std::to_string(scan_char_literal(s, at));
            } else if (t.kind == Token::Text) {
                // A string literal: a static StringView over its decoded UTF-8 bytes (R2 step
                // 3). An Integer node like char literals, so borrow analysis sees a constant.
                left->kind = Expr::Integer;
                left->literal = Expr::Literal::Text;
                left->text = decode_text(s, t);
            } else if (t.kind == Token::FloatNumber) {
                left->kind = Expr::Float;
            } else if (t.text == "true" || t.text == "false") {
                left->kind = Expr::Boolean;
            } else if (t.text == "null") {
                left->kind = Expr::Null;
            } else if (t.text == "try" || t.text == "await" || t.text == "spawn") {
                s.fail("E0901", "expression feature '" + t.text + "' is not implemented", t.span);
            } else if (t.kind == Token::Word) {
                validate_identifier(t);
                left->kind = Expr::Name;
                if (self_target && t.text == "Self" && !at("::")) {
                    // R4c c2 slice 2: `Self { .. }` / `Self.f()` in an impl method body.
                    left->text = self_target->name;
                    left->self_spelled = true;
                    left->module_segments = static_cast<decltype(left->module_segments)>(
                        std::count(left->text.begin(), left->text.end(), '.'));
                }
                while (eat("::")) {
                    left->text += '.' + identifier().text;
                    ++left->module_segments;
                }
                if (type_arguments_follow()) {
                    left->type_args = type_arguments();
                }
            } else {
                s.fail("E0003", "expected expression", t.span);
            }
        }
        left->span = {t.span.start, ts[pos - 1].span.end};
        tree_limit(*left);
        if (statement_match && left->kind == Expr::Match &&
            std::any_of(left->arms.begin(), left->arms.end(),
                        [](const auto& arm) { return static_cast<bool>(arm->body); })) {
            return left;
        }
        while (true) {
            if (at("::")) {
                s.fail("E0003", "'::' qualifies modules; use '.' for type/value members",
                       peek().span);
            }
            if (named_initializer && at("{") && left->kind == Expr::Name && lowest <= 13) {
                take();
                initializer(*left);
                continue;
            }
            if (at("(") && lowest <= 13) {
                if (left->kind != Expr::Name && left->kind != Expr::Member) {
                    s.fail("E0901", "indirect function calls are not implemented", left->span);
                }
                mark(take(), SyntaxLayout::List);
                left->kind = left->kind == Expr::Member ? Expr::MethodCall : Expr::Call;
                if (!at(")")) {
                    do {
                        left->args.push_back(expr());
                    } while (eat(",") && !at(")"));
                }
                left->span.end = need(")").span.end;
                tree_limit(*left);
                continue;
            }
            if (at("as") && lowest <= 12) {
                take();
                auto cast = std::make_unique<Expr>();
                cast->kind = Expr::Cast;
                cast->span.start = left->span.start;
                // D591: no pointer suffix after `as` (no cast makes a pointer), so
                // `x as u64 * 2` stays a multiplication.
                {
                    // Restored on a failed type too, so later `T*` still parse as pointers.
                    CastTypeScope scope(*this, true);
                    cast->cast_type = type();
                }
                cast->span.end = ts[pos - 1].span.end;
                cast->args.push_back(std::move(left));
                tree_limit(*cast);
                left = std::move(cast);
                continue;
            }
            if (at(".") && left->kind == Expr::Name) {
                take();
                left->type_args_on_type = left->type_args_on_type || left->type_args != nullptr;
                left->text += '.' + member_name().text;
                left->span.end = ts[pos - 1].span.end;
                // The checker expands a local-rooted dotted name into one Member node per
                // segment, and every later pass recurses through that chain: charge it as
                // expression depth here, before any tree is built.
                ++left->tree_depth;
                if (left->tree_depth > limits.expression) {
                    s.fail("E0002",
                           "expression tree depth exceeds the compiler's stack-derived limit of " +
                               std::to_string(limits.expression),
                           left->span);
                }
                // `S.m<T>(..)` / `value.m<T>(..)` (D468): a generic method's explicit args.
                // `Type<T>.m` keeps its args on the type.
                if (!left->type_args && type_arguments_follow()) {
                    left->type_args = type_arguments();
                    left->span.end = ts[pos - 1].span.end;
                }
                continue;
            }
            if (at(".") && lowest <= 13) {
                take();
                auto member = std::make_unique<Expr>();
                member->kind = Expr::Member;
                member->text = member_name().text;
                // `p.f().cast<u8>()`: a generic method's explicit args after a call result
                // (H2.2a debt), same rule as the dotted-name path above.
                if (type_arguments_follow()) {
                    member->type_args = type_arguments();
                }
                member->span = {left->span.start, ts[pos - 1].span.end};
                member->args.push_back(std::move(left));
                tree_limit(*member);
                left = std::move(member);
                continue;
            }
            if (at("[") && lowest <= 13) {
                mark(take(), SyntaxLayout::Tight);
                auto index = std::make_unique<Expr>();
                index->kind = Expr::Index;
                index->args.push_back(std::move(left));
                index->args.push_back(expr());
                index->span = {index->args[0]->span.start, need("]").span.end};
                tree_limit(*index);
                left = std::move(index);
                continue;
            }
            int p = precedence(peek().text);
            if (p < lowest || p == 0) {
                break;
            }
            auto op = take();
            auto right = expr(op.text == "??" ? p : p + 1, named_initializer);
            bool comparison = p == 7 || p == 8;
            if (comparison && !left->parenthesized && left->kind == Expr::Binary &&
                (precedence(left->text) == 7 || precedence(left->text) == 8)) {
                s.fail("E0004", "chained comparisons require explicit boolean operations", op.span);
            }
            auto binary = std::make_unique<Expr>();
            binary->kind = Expr::Binary;
            binary->text = op.text;
            binary->span = {left->span.start, right->span.end};
            binary->args.push_back(std::move(left));
            binary->args.push_back(std::move(right));
            tree_limit(*binary);
            left = std::move(binary);
        }
        return left;
    }
    S block() {
        Guard guard(*this);
        auto b = std::make_unique<Stmt>();
        b->kind = Stmt::Block;
        auto opening = need("{");
        b->span.start = opening.span.start;
        mark(opening, SyntaxLayout::Block);
        while (!at("}") && peek().kind != Token::End) {
            auto origin = pos;
            try {
                b->statements.push_back(stmt());
            } catch (const Stop&) {
                recover(origin, false);
                ++resyncs;
            }
        }
        b->span.end = need("}").span.end;
        return b;
    }
    S simple(bool semicolon = true) {
        auto st = std::make_unique<Stmt>();
        st->span.start = peek().span.start;
        if (at("let") || at("var")) {
            st->kind = Stmt::Binding;
            st->mutable_binding = take().text == "var";
            st->name = identifier().text;
            if (eat(":")) {
                st->annotation = type();
            }
            if (at(";")) {
                s.fail("E0901", "uninitialized locals are not supported; initialize this binding",
                       peek().span);
            }
            need("=");
            st->expr = expr();
        } else {
            st->expr = expr();
            st->kind = Stmt::Expression;
            static const std::set<std::string> assignment = {
                "=",  "+=", "-=",  "*=",  "/=",  "%=",  "&=",
                "|=", "^=", "<<=", ">>=", "+%=", "-%=", "*%="};
            if (assignment.contains(peek().text)) {
                st->kind = Stmt::Assign;
                st->op = take().text;
                if (st->expr->kind != Expr::Name && st->expr->kind != Expr::Member &&
                    st->expr->kind != Expr::Dereference && st->expr->kind != Expr::Index) {
                    s.fail("E0106", "assignment requires an addressable place", st->expr->span);
                }
                st->place = std::move(st->expr);
                st->expr = expr();
            }
        }
        if (semicolon) {
            need(";");
        }
        st->span.end = ts[pos - 1].span.end;
        return st;
    }
    S stmt() {
        Guard guard(*this);
        if (at("{")) {
            return block();
        }
        if (at("unsafe") && pos + 1 < ts.size() && ts[pos + 1].text == "{") {
            const auto start = take().span.start;
            auto inner = block();
            inner->unsafe_block = true;
            inner->span.start = start;
            return inner;
        }
        auto st = std::make_unique<Stmt>();
        st->span.start = peek().span.start;
        if (at("match")) {
            st->expr = expr(1, true, true);
            if (st->expr->kind == Expr::Match) {
                st->kind = Stmt::Match;
                eat(";");
            } else {
                st->kind = Stmt::Expression;
                need(";");
            }
        } else if (eat("if")) {
            st->kind = Stmt::If;
            if (eat("let")) {
                st->kind = Stmt::IfLet;
                st->name = identifier().text;
                need("=");
                st->condition = expr(1, false);
            } else {
                mark(need("("), SyntaxLayout::Control);
                st->condition = expr();
                need(")");
            }
            st->body = block();
            if (eat("else")) {
                st->otherwise = at("if") ? stmt() : block();
            }
        } else if (eat("while")) {
            st->kind = Stmt::While;
            mark(need("("), SyntaxLayout::Control);
            st->condition = expr();
            need(")");
            st->body = block();
        } else if (eat("for")) {
            st->kind = Stmt::For;
            mark(need("("), SyntaxLayout::Control);
            if (!at(";")) {
                st->init = simple(false);
            }
            need(";");
            if (!at(";")) {
                st->condition = expr();
            }
            need(";");
            if (!at(")")) {
                st->increment = simple(false);
            }
            need(")");
            st->body = block();
        } else if (eat("discard")) {
            st->kind = Stmt::Discard;
            st->expr = expr();
            need(";");
        } else if (eat("defer")) {
            st->kind = Stmt::Defer;
            st->expr = expr();
            need(";");
        } else if (eat("return")) {
            st->kind = Stmt::Return;
            if (!at(";")) {
                st->expr = expr();
            }
            need(";");
        } else if (at("break") || at("continue")) {
            st->kind = take().text == "break" ? Stmt::Break : Stmt::Continue;
            need(";");
        } else {
            static const std::set<std::string> later = {"unsafe",  "tasks", "match",
                                                        "discard", "drop",  "const"};
            if (later.contains(peek().text)) {
                s.fail("E0901", "statement feature '" + peek().text + "' is not implemented",
                       peek().span);
            }
            return simple();
        }
        st->span.end = ts[pos - 1].span.end;
        return st;
    }

  public:
    Parser(Source& s, const std::vector<Token>& ts, SyntaxLayout* layout)
        : s(s), ts(ts), layout(layout) {}
    uint64_t type_scan_tokens() const {
        return scanned;
    }
    Module module() {
        Module m;
        need("module");
        m.name = path();
        if (at(".")) {
            s.fail("E0003", "module paths use '::'; migrate dotted module declarations",
                   peek().span);
        }
        need(";");
        bool declarations_started = false;
        while (peek().kind != Token::End) {
            auto origin = pos;
            pending = {};
            partial.reset();
            try {
                auto conditions = target_annotations();
                auto declaration_start =
                    conditions.empty() ? peek().span.start : conditions.front().span.start;
                pending.start = declaration_start;
                pending.conditions = conditions;
                if (eat("import")) {
                    if (declarations_started) {
                        s.fail("E0003", "imports must precede other declarations",
                               {declaration_start, peek().span.start});
                    }
                    auto name = path();
                    if (at(".")) {
                        s.fail("E0003", "imports use '::'; migrate dotted module paths",
                               peek().span);
                    }
                    auto alias = name.substr(name.find_last_of('.') == std::string::npos
                                                 ? 0
                                                 : name.find_last_of('.') + 1);
                    if (eat("as")) {
                        alias = identifier().text;
                    }
                    auto end = need(";").span.end;
                    m.imports.push_back(
                        {name, alias, {declaration_start, end}, std::move(conditions)});
                    continue;
                }
                declarations_started = true;
                if (at("static_assert")) {
                    // H2.3a (spec section 13): parsed as the call the block statement form is.
                    auto assertion = expr();
                    const auto end = need(";").span.end;
                    if (assertion->kind != Expr::Call) {
                        s.fail("E0003", "expected static_assert(condition, \"message\");",
                               assertion->span);
                    }
                    m.static_asserts.push_back(
                        {std::move(assertion), {declaration_start, end}, std::move(conditions)});
                    continue;
                }
                Function f;
                f.span = peek().span;
                f.span.start = declaration_start;
                f.target_conditions = std::move(conditions);
                f.public_symbol = visibility();
                pending.visible = f.public_symbol;
                if (at("inline") || at("noinline")) {
                    f.inline_hint = take().text;
                    if (!at("fn")) {
                        s.fail("E0003", "inline/noinline is a single function modifier",
                               peek().span);
                    }
                }
                if (eat("const")) {
                    auto name = identifier();
                    expect(Pending::Kind::Constant, name.text);
                    need(":");
                    auto ty = type();
                    need("=");
                    auto value = expr();
                    auto end = need(";");
                    m.constants.push_back({name.text,
                                           {},
                                           ty,
                                           std::move(value),
                                           {f.span.start, end.span.end},
                                           f.public_symbol});
                    m.constants.back().target_conditions = std::move(f.target_conditions);
                    continue;
                }
                if (eat("type")) {
                    auto name = identifier();
                    if (at(".") || at("::")) {
                        // IS1 A1 (spec 20 `assoc_def`): `type T.Name = X;`,
                        // `type T.I<A>.Name = X;`, `type q::Sq.Name = X;`.
                        if (f.public_symbol) {
                            s.fail("E0003",
                                   "an associated type definition has no 'pub'; exposure "
                                   "follows the conformance",
                                   f.span);
                        }
                        AssociatedDefinition definition;
                        std::string owner = name.text;
                        while (eat("::")) {
                            owner += '.' + identifier().text;
                        }
                        definition.owner = Type{owner};
                        auto tail = receiver_tail();
                        definition.interface = std::move(tail.qualifier);
                        definition.name = tail.name.text;
                        need("=");
                        definition.type = type();
                        definition.span = {f.span.start, need(";").span.end};
                        definition.target_conditions = std::move(f.target_conditions);
                        m.associated_definitions.push_back(std::move(definition));
                        continue;
                    }
                    expect(Pending::Kind::Alias, name.text);
                    auto generics = generic_params();
                    need("=");
                    auto target = type();
                    auto end = need(";");
                    TypeAlias alias{
                        name.text, target, {f.span.start, end.span.end}, f.public_symbol};
                    alias.target_conditions = std::move(f.target_conditions);
                    alias.generics = std::move(generics);
                    m.aliases.push_back(std::move(alias));
                    continue;
                }
                if (eat("enum")) {
                    Enumeration enumeration;
                    enumeration.span.start = f.span.start;
                    const auto enumeration_name = identifier();
                    enumeration.name = enumeration_name.text;
                    expect(Pending::Kind::Enumeration, enumeration.name);
                    enumeration.module_name = m.name;
                    enumeration.public_symbol = f.public_symbol;
                    enumeration.target_conditions = std::move(f.target_conditions);
                    enumeration.generics = generic_params();
                    if (eat("impl")) {
                        conformance_list(m, Type{enumeration.name}, enumeration_name.span, false,
                                         enumeration.target_conditions);
                    }
                    mark(need("{"), SyntaxLayout::Enum);
                    while (!at("}") && peek().kind != Token::End) {
                        auto name = identifier();
                        Variant variant{name.text, name.span, {}};
                        if (eat("{")) {
                            mark_previous(SyntaxLayout::List);
                            if (!at("}")) {
                                do {
                                    bool visible = visibility();
                                    auto field = identifier();
                                    need(":");
                                    auto field_type = type();
                                    variant.fields.push_back(
                                        {field.text, field_type, field.span, visible});
                                } while (eat(",") && !at("}"));
                            }
                            variant.span.end = need("}").span.end;
                        }
                        enumeration.variants.push_back(std::move(variant));
                        if (!eat(",")) {
                            break;
                        }
                    }
                    enumeration.span.end = need("}").span.end;
                    m.enumerations.push_back(std::move(enumeration));
                    continue;
                }
                if (eat("struct")) {
                    Structure structure;
                    structure.span.start = f.span.start;
                    const auto structure_name = identifier();
                    structure.name = structure_name.text;
                    expect(Pending::Kind::Structure, structure.name);
                    structure.module_name = m.name;
                    structure.public_symbol = f.public_symbol;
                    structure.target_conditions = std::move(f.target_conditions);
                    structure.generics = generic_params();
                    if (at(":")) {
                        // IS1 A2 (D706, D712): the legacy-list code is retired; `:` after a
                        // type name is only a c enum representation.
                        s.fail("E0003",
                               "legacy conformance list (`struct T: I`); write `struct T impl I`",
                               peek().span);
                    }
                    if (eat("impl")) {
                        conformance_list(m, Type{structure.name}, structure_name.span, false,
                                         structure.target_conditions);
                    }
                    mark(need("{"), SyntaxLayout::Members);
                    while (!at("}") && peek().kind != Token::End) {
                        bool visible = visibility();
                        auto name = identifier();
                        need(":");
                        auto field_type = type();
                        auto end = need(";");
                        structure.fields.push_back(
                            {name.text, field_type, {name.span.start, end.span.end}, visible});
                    }
                    structure.span.end = need("}").span.end;
                    m.structures.push_back(std::move(structure));
                    continue;
                }
                if (eat("interface")) {
                    Interface interface;
                    interface.span.start = f.span.start;
                    interface.name = identifier().text;
                    interface.module_name = m.name;
                    interface.public_symbol = f.public_symbol;
                    interface.target_conditions = std::move(f.target_conditions);
                    interface.generics = generic_params();
                    const size_t open = pos;
                    mark(need("{"), SyntaxLayout::Members);
                    while (!at("}") && peek().kind != Token::End) {
                        const size_t member_start = pos;
                        try {
                            if (eat("type")) {
                                interface.types.push_back(associated_type(false));
                                continue;
                            }
                            Function requirement;
                            requirement.span = peek().span;
                            requirement.unsafe_function = eat("unsafe");
                            need("fn");
                            auto name = identifier();
                            requirement.name = name.text;
                            signature(requirement);
                            // A requirement's `<T>` scopes its own signature only.
                            type_parameter_names.clear();
                            requirement.span.end = need(";").span.end;
                            interface.requirements.push_back(std::move(requirement));
                        } catch (const Stop&) {
                            // c2 slice 4: a failed member resyncs to the next one; the
                            // interface stays poisoned so impls and uses of it stay quiet.
                            type_parameter_names.clear();
                            recover_member(open, member_start);
                            interface.poisoned = interface.placeholder = true;
                        }
                    }
                    // An interface cut off by the end of input stays by name, poisoned (D227).
                    if (!at("}")) {
                        interface.poisoned = interface.placeholder = true;
                    }
                    m.interfaces.push_back(std::move(interface));
                    m.interfaces.back().span.end = need("}").span.end;
                    continue;
                }
                if (eat("impl")) {
                    Implementation implementation;
                    implementation.span.start = f.span.start;
                    if (f.public_symbol) {
                        s.fail("E0003", "an impl has no 'pub' modifier; mark its methods 'pub'",
                               f.span);
                    }
                    implementation.interface_span = peek().span;
                    implementation.interface_type = type();
                    implementation.interface_span.end = ts[pos - 1].span.end;
                    need("for");
                    implementation.target_span = peek().span;
                    implementation.target = type();
                    implementation.target_span.end = ts[pos - 1].span.end;
                    if (implementation.target.form != Type::Named || implementation.target.args) {
                        s.fail("E0901",
                               "impls for this type form are not implemented (name a struct, "
                               "enum or primitive)",
                               implementation.target_span);
                    }
                    implementation.target_conditions = f.target_conditions;
                    const size_t index = m.implementations.size();
                    const size_t first = m.functions.size();
                    const size_t open = pos;
                    mark(need("{"), SyntaxLayout::Members);
                    while (!at("}") && peek().kind != Token::End) {
                        const size_t member_start = pos;
                        Function method;
                        bool named = false, signed_up = false;
                        try {
                            if (eat("type")) {
                                implementation.types.push_back(associated_type(true));
                                continue;
                            }
                            method.span = peek().span;
                            method.public_symbol = visibility();
                            method.unsafe_function = eat("unsafe");
                            need("fn");
                            auto name = identifier();
                            method.name = implementation.target.name + '.' + name.text;
                            method.implementation = index;
                            method.target_conditions = f.target_conditions;
                            named = true;
                            signature(method);
                            signed_up = true;
                            struct SelfScope {
                                Parser& p;
                                ~SelfScope() {
                                    p.self_target = nullptr;
                                    p.self_types = nullptr;
                                    p.type_parameter_names.clear();
                                }
                            } scope{*this};
                            self_target = &implementation.target;
                            self_types = &implementation.types;
                            method.body = block();
                            method.span.end = method.body->span.end;
                            m.functions.push_back(std::move(method));
                        } catch (const Stop&) {
                            // c2 slice 4: resync to the next member; a method whose signature
                            // parsed keeps it (body partial), else a poisoned placeholder
                            // keeps its name so the impl reports no missing method (D227).
                            recover_member(open, member_start);
                            implementation.unnamed_failure =
                                implementation.unnamed_failure || !named;
                            if (named) {
                                method.body = std::make_unique<Stmt>();
                                method.body->kind = Stmt::Block;
                                method.body->span = {ts[pos - 1].span.end, ts[pos - 1].span.end};
                                method.span.end = ts[pos - 1].span.end;
                                if (signed_up) {
                                    method.partial_body = true;
                                } else {
                                    method.result = Type{"void"};
                                    method.parameters.clear();
                                    method.poisoned = method.placeholder = true;
                                }
                                m.functions.push_back(std::move(method));
                            }
                        }
                    }
                    for (size_t i = first; i < m.functions.size(); ++i) {
                        auto& method = m.functions[i];
                        for (auto& p : method.parameters) {
                            p.type =
                                replace_self(p.type, implementation.target, implementation.types);
                        }
                        method.result = replace_self(method.result, implementation.target,
                                                     implementation.types);
                    }
                    // Pushed before the `}`: its methods already name this index; an impl cut
                    // off by the end of input stays as a poisoned placeholder.
                    m.implementations.push_back(std::move(implementation));
                    if (!at("}")) {
                        m.implementations.back().poisoned = m.implementations.back().placeholder =
                            true;
                    }
                    m.implementations.back().span.end = need("}").span.end;
                    continue;
                }
                if (!at("fn")) {
                    if (at("var") || at("let")) {
                        GlobalDeclaration global;
                        global.span.start = declaration_start;
                        global.mutable_binding = take().text == "var";
                        global.public_symbol = f.public_symbol;
                        global.target_conditions = std::move(f.target_conditions);
                        global.name = identifier().text;
                        if (eat(":")) {
                            global.annotation = type();
                        }
                        need("=");
                        global.initializer = expr();
                        global.span.end = need(";").span.end;
                        m.globals.push_back(std::move(global));
                        continue;
                    }
                    if (eat("drop")) {
                        if (f.public_symbol) {
                            s.fail("E0003", "a destructor has no 'pub' modifier", f.span);
                        }
                        f.destructor_target = "<pending>";
                    }
                }
                if (conformance_statement_start() && f.destructor_target.empty() &&
                    f.inline_hint.empty()) {
                    // IS1 A1 (spec 20 `conformance_stmt`): `T impl I<..>;` at module scope.
                    // An item that starts with a type name: a type, then keyword `impl`.
                    const Span start = peek().span;
                    Type target = type();
                    const Span target_span{start.start, ts[pos - 1].span.end};
                    if (!eat("impl")) {
                        s.fail("E0003", "expected function or constant declaration", start);
                    }
                    if (f.public_symbol) {
                        s.fail("E0003", "a conformance statement has no 'pub'", f.span);
                    }
                    conformance_list(m, target, target_span, true, f.target_conditions);
                    need(";");
                    continue;
                }
                if (at("unsafe") && pos + 1 < ts.size() && ts[pos + 1].text == "fn") {
                    take();
                    f.unsafe_function = true;
                }
                if (!at("fn")) {
                    static const std::set<std::string> later = {
                        "enum",  "drop",    "distinct", "c",        "extern", "export", "unsafe",
                        "async", "reflect", "inline",   "noinline", "var",    "let"};
                    if (later.contains(peek().text)) {
                        s.fail("E0901",
                               "declaration feature '" + peek().text + "' is not implemented",
                               peek().span);
                    }
                    s.fail("E0003", "expected function or constant declaration", peek().span);
                }
                need("fn");
                size_t definition_qualifiers = 0;
                f.name = path(&definition_qualifiers);
                if (at(".")) {
                    // IS1 A1: `fn q::Sq.m` (module-qualified receiver) and
                    // `fn Vec3.Mul<f32>.mul` (interface qualifier) keep their paths.
                    auto tail = receiver_tail();
                    if (definition_qualifiers || tail.qualifier) {
                        f.receiver_path = Type{f.name};
                        f.conformance_qualifier = std::move(tail.qualifier);
                    }
                    f.name += '.' + tail.name.text;
                } else if (definition_qualifiers) {
                    s.fail("E0003",
                           "define functions inside their module; members use 'Type.member'",
                           {f.span.start, ts[pos - 1].span.end});
                }
                if (at(".") || at("::")) {
                    s.fail("E0003", "define a member with 'fn Type.member', inside its module",
                           peek().span);
                }
                if (!f.destructor_target.empty()) {
                    f.destructor_target = f.name;
                    f.name = "$drop." + f.name;
                } else {
                    expect(Pending::Kind::Function, f.name); // destructors are never named
                }
                signature(f);
                const size_t resyncs_before = resyncs;
                try {
                    f.body = block();
                } catch (const Stop&) {
                    type_parameter_names.clear();
                    if (f.destructor_target.empty()) {
                        partial = std::move(f);
                    }
                    throw;
                }
                type_parameter_names.clear();
                f.partial_body = resyncs != resyncs_before;
                f.span.end = f.body->span.end;
                m.functions.push_back(std::move(f));
            } catch (const Stop&) {
                recover(origin, true);
                keep_failed(m);
            }
        }
        return m;
    }
    // `<generics>(params): R fails E from p` after a function name.
    void signature(Function& f) {
        f.generics = generic_params();
        type_parameter_names.clear();
        for (const auto& g : f.generics) {
            type_parameter_names.push_back(g.name);
        }
        mark(need("("), SyntaxLayout::List);
        if (!at(")")) {
            do {
                bool mut = eat("var");
                auto name = identifier();
                need(":");
                auto ty = type();
                f.parameters.push_back({name.text, ty, name.span, mut});
            } while (eat(",") && !at(")"));
        }
        need(")");
        if (!f.destructor_target.empty() && (at(":") || at("fails"))) {
            s.fail("E0210", "a destructor has an implicit void result and cannot fail",
                   peek().span);
        }
        if (eat(":")) {
            f.result = type();
        }
        if (at("fails")) {
            take();
            f.result = Type::result(std::move(f.result), type());
        }
        if (eat("from")) {
            if (!f.destructor_target.empty()) {
                s.fail("E0210", "a destructor cannot declare a returned-borrow source", f.span);
            }
            f.borrow_from = identifier().text;
        }
    }
    // `type Name;` (interface) / `type Name = T;` (impl) after `type`.
    AssociatedType associated_type(bool defined) {
        AssociatedType a;
        auto name = identifier();
        a.name = name.text;
        a.span = name.span;
        if (defined) {
            need("=");
            a.type = type();
        }
        a.span.end = need(";").span.end;
        return a;
    }
    // IS1 A1 (spec 20 `conf_list`): `[unsafe] I<..> {, [unsafe] I<..>}` after `impl` (the
    // caller ate it), on a struct / enum head or a module-scope statement. Interface paths go
    // through type(), so its depth bound covers hostile input; no count cap (D-none).
    void conformance_list(Module& m, const Type& target, Span target_span, bool statement,
                          const std::vector<TargetPredicate>& conditions) {
        do {
            ConformanceDecl c;
            c.target = target;
            c.target_span = target_span;
            c.statement = statement;
            c.target_conditions = conditions;
            c.span.start = peek().span.start;
            c.unsafe_marker = eat("unsafe");
            c.interface_span = peek().span;
            c.interface_type = type();
            c.interface_span.end = ts[pos - 1].span.end;
            c.span.end = c.interface_span.end;
            m.conformances.push_back(std::move(c));
        } while (eat(","));
    }
    // IS1 A1: at a `<` after a receiver segment, true when its matching `>` is followed by `.`
    // (`fn Vec3.Mul<f32>.mul`), false for a method's own generics (`fn Pair.m<C>(..)`). A
    // linear token scan that stops at the first token no type-argument list holds.
    bool qualifier_follows() const {
        long long angle_depth = 0;
        for (size_t i = pos; i < ts.size(); ++i) {
            const auto& x = ts[i].text;
            if (ts[i].kind == Token::End || x == "(" || x == ")" || x == "{" || x == "}" ||
                x == ";" || x == "=") {
                return false;
            }
            if (x == "<") {
                ++angle_depth;
            } else if (!x.empty() && x.front() == '>') {
                if (x.find_first_not_of('>') != std::string::npos) {
                    return false;
                }
                angle_depth -= static_cast<long long>(x.size());
                if (angle_depth < 0) {
                    return false;
                }
                if (angle_depth == 0) {
                    return i + 1 < ts.size() && ts[i + 1].text == ".";
                }
            }
        }
        return false;
    }
    // IS1 A1 (spec 20 `receiver`): after a receiver path, `. [iface_ref .] name`. The qualifier
    // is `I`, `m::I` or `I<A>`; without one the first segment is the member name.
    struct ReceiverTail {
        std::optional<Type> qualifier;
        Token name;
    };
    ReceiverTail receiver_tail() {
        need(".");
        ReceiverTail tail;
        auto first = member_name();
        std::string path = first.text;
        bool module_qualified = false;
        while (eat("::")) {
            path += '.' + identifier().text;
            module_qualified = true;
        }
        if (!module_qualified && !at(".") && !(at("<") && qualifier_follows())) {
            tail.name = std::move(first);
            return tail;
        }
        Type qualifier{path};
        if (at("<")) {
            qualifier.args = type_arguments();
        }
        tail.qualifier = std::move(qualifier);
        need(".");
        tail.name = member_name();
        return tail;
    }
    // R4c c2: `Self` -> the impl target, `Self.Name` -> the impl's associated type, in impl
    // method signatures (spec 11). Unresolved trees: plain copies, never interned.
    static Type replace_self(const Type& t, const Type& target,
                             const std::vector<AssociatedType>& types) {
        if (t.form == Type::Named) {
            if (t.name == "Self") {
                Type spelled = target;
                spelled.self_spelled = true;
                return spelled;
            }
            const std::string& name = t.name;
            if (name.starts_with("Self.")) {
                for (const auto& a : types) {
                    if (name.substr(5) == a.name && a.type) {
                        return *a.type;
                    }
                }
            }
            return t;
        }
        Type copy = t;
        if (t.element) {
            copy.element = std::make_shared<const Type>(replace_self(*t.element, target, types));
        }
        if (t.error) {
            copy.error = std::make_shared<const Type>(replace_self(*t.error, target, types));
        }
        return copy;
    }
    void expect(Pending::Kind kind, const std::string& name) {
        pending.kind = kind;
        pending.name = name;
    }
    // After a declaration-level resync: a function whose signature parsed stays, its body
    // partial; any other named declaration leaves a poisoned placeholder (D227).
    void keep_failed(Module& m) {
        const Span span{pending.start, pos > 0 ? ts[pos - 1].span.end : pending.start};
        auto empty_body = [&] {
            auto body = std::make_unique<Stmt>();
            body->kind = Stmt::Block;
            body->span = {span.end, span.end};
            return body;
        };
        if (partial) {
            partial->partial_body = true;
            partial->body = empty_body();
            partial->span.end = span.end;
            m.functions.push_back(std::move(*partial));
            partial.reset();
            return;
        }
        switch (pending.kind) {
        case Pending::Kind::None:
            return;
        case Pending::Kind::Function: {
            Function f;
            f.name = pending.name;
            f.span = span;
            f.public_symbol = pending.visible;
            f.result = Type{"void"};
            f.body = empty_body();
            f.target_conditions = std::move(pending.conditions);
            f.poisoned = f.placeholder = true;
            m.functions.push_back(std::move(f));
            return;
        }
        case Pending::Kind::Constant: {
            Constant c{pending.name, {}, Type{}, nullptr, span, pending.visible};
            c.target_conditions = std::move(pending.conditions);
            c.poisoned = c.placeholder = true;
            m.constants.push_back(std::move(c));
            return;
        }
        case Pending::Kind::Alias: {
            TypeAlias alias{pending.name, Type{}, span, pending.visible};
            alias.target_conditions = std::move(pending.conditions);
            alias.poisoned = alias.placeholder = true;
            m.aliases.push_back(std::move(alias));
            return;
        }
        case Pending::Kind::Structure: {
            Structure structure;
            structure.name = pending.name;
            structure.module_name = m.name;
            structure.span = span;
            structure.public_symbol = pending.visible;
            structure.target_conditions = std::move(pending.conditions);
            structure.poisoned = structure.placeholder = true;
            m.structures.push_back(std::move(structure));
            return;
        }
        case Pending::Kind::Enumeration: {
            Enumeration enumeration;
            enumeration.name = pending.name;
            enumeration.module_name = m.name;
            enumeration.span = span;
            enumeration.public_symbol = pending.visible;
            enumeration.target_conditions = std::move(pending.conditions);
            enumeration.poisoned = enumeration.placeholder = true;
            m.enumerations.push_back(std::move(enumeration));
            return;
        }
        }
    }
};
Module parse(Source& source, const std::vector<Token>& tokens, SyntaxLayout* layout) {
    Parser parser(source, tokens, layout);
    auto result = parser.module();
    // Test hook (c1 review): CRUX_INTERNAL_TYPE_SCAN=1 prints the tokens the type-argument scans
    // visited, so a test can show the scan stays linear in the source.
    static const bool report = environment_value("CRUX_INTERNAL_TYPE_SCAN").value_or("") == "1";
    if (report) {
        std::cerr << "type-scan " << parser.type_scan_tokens() << '\n';
    }
    return result;
}
} // namespace crux
