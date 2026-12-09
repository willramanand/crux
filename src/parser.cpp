#include "annotations.hpp"
#include "crux.hpp"
#include "stack.hpp"

#include <atomic>
#include <cctype>
#include <deque>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>

namespace crux {
static bool alpha(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}
static bool digit(char c) {
    return c >= '0' && c <= '9';
}
// L-7 slice 1 (D1065): `reflect` is contextual (only before `struct` / `c struct`), so the
// std module path `std::reflect` is a plain name.
bool reserved_word(std::string_view word) {
    static const std::set<std::string, std::less<>> reserved = {
        "fn",       "pub",     "public", "module",   "import", "let",    "var",       "const",
        "type",     "if",      "else",   "while",    "for",    "return", "break",     "continue",
        "true",     "false",   "null",   "as",       "mut",    "own",    "move",      "new",
        "struct",   "enum",    "match",  "fails",    "try",    "defer",  "drop",      "unsafe",
        "extern",   "export",  "async",  "await",    "spawn",  "tasks",  "interface", "impl",
        "distinct", "discard", "inline", "noinline", "static"};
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
        } else if ((c == 'c' || c == 'w') && i + 1 < n && s.text[i + 1] == '"') {
            // R6a.9f (D-C262 / D-C270): `c"..."` / `w"..."` C string literals; plain escapes
            // only, no raw `c"""` form. One Text token whose text keeps the prefix.
            kind = Token::Text;
            if (s.text.compare(i + 1, 3, "\"\"\"") == 0) {
                s.fail("E0007", "a C string literal has no raw form; write c\"...\" with escapes",
                       {start, i + 4});
            }
            i = scan_plain_text(s, start + 1);
            decode_c_text(s, Token{s.text.substr(start, i - start), {start, i}, kind});
        } else if (c == 'b' && i + 1 < n && s.text[i + 1] == '"') {
            // R6a.9g (D-C280): `b"..."` byte string, a static `Slice<u8>`; no raw form (D-C282).
            kind = Token::Text;
            if (s.text.compare(i + 1, 3, "\"\"\"") == 0) {
                s.fail("E0007",
                       "a byte string literal has no raw form; write b\"...\" with escapes",
                       {start, i + 4});
            }
            i = scan_plain_text(s, start + 1);
            decode_byte_text(s, Token{s.text.substr(start, i - start), {start, i}, kind});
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
                "<<=", ">>=", "+%=", "-%=", "*%=", "::", "==", "!=",  "<=",  ">=",
                "&&",  "||",  "<<",  ">>",  "+%",  "-%", "*%", "+=",  "-=",  "*=",
                "/=",  "%=",  "&=",  "|=",  "^=",  "??", "=>", "...", "..=", ".."};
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
static std::atomic<LexHook> lex_hook{nullptr};
void set_lex_hook(LexHook hook) {
    lex_hook.store(hook);
}
// CRUX_INTERNAL_DUMP=tokens:<path> (scripts/frontend_diff.py tokens mode): one block per lex,
// `file <path> <what> <from> <count> <lexer>` (crux = through the hook, else cxx) then
// `<kind> <start> <end>` per token, `~` marking a token
// whose text is not its source bytes (End, lazy bodies). Blocks append under a lock; the script
// sorts them, so thread order does not matter.
static void dump_tokens(const Source& s, const char* what, size_t from,
                        const std::vector<Token>& tokens) {
    static const std::string path = [] {
        const auto value = environment_value("CRUX_INTERNAL_DUMP").value_or("");
        return value.starts_with("tokens:") ? value.substr(7) : std::string();
    }();
    if (path.empty() || dumps_paused()) {
        return;
    }
    std::string block = "file " + s.path + " " + what + " " + std::to_string(from) + " " +
                        std::to_string(tokens.size()) + (lex_hook.load() ? " crux\n" : " cxx\n");
    for (const auto& token : tokens) {
        const bool own = token.span.end <= s.text.size() &&
                         std::string_view(s.text).substr(
                             token.span.start, token.span.end - token.span.start) == token.text;
        block += std::to_string(static_cast<int>(token.kind)) + " " +
                 std::to_string(token.span.start) + " " + std::to_string(token.span.end) +
                 (own ? "\n" : " ~\n");
    }
    static std::mutex lock;
    const std::lock_guard<std::mutex> held(lock);
    std::ofstream out(path, std::ios::binary | std::ios::app);
    out.write(block.data(), static_cast<std::streamsize>(block.size()));
}
static std::vector<Token> lex_hooked(Source& s, size_t from, size_t to, const char* what) {
    std::vector<Token> tokens;
    if (const auto hook = lex_hook.load()) {
        tokens = std::move(*hook(s, from, to, nullptr));
    } else {
        tokens = lex_range(s, from, to, nullptr);
    }
    dump_tokens(s, what, from, tokens);
    return tokens;
}
std::vector<Token> lex(Source& s, std::vector<Trivia>* trivia) {
    size_t i = 0;
    if (s.text.starts_with("\xef\xbb\xbf")) {
        i = 3;
        if (trivia) {
            trivia->push_back({Trivia::ByteOrderMark, {0, i}});
        }
    }
    if (!trivia) {
        return lex_hooked(s, i, s.text.size(), "file");
    }
    return lex_range(s, i, s.text.size(), trivia);
}
static std::optional<std::vector<Token>> lex_skipping_cpp(Source& s,
                                                          const std::vector<Span>& skips);
std::optional<std::vector<Token>> lex_skipping(Source& s, const std::vector<Span>& skips) {
    const size_t from = s.text.starts_with("\xef\xbb\xbf") ? 3 : 0;
    const auto hook = lex_hook.load();
    auto tokens = hook ? hook(s, from, s.text.size(), &skips) : lex_skipping_cpp(s, skips);
    if (tokens) {
        dump_tokens(s, "skipping", from, *tokens);
    }
    return tokens;
}
static std::optional<std::vector<Token>> lex_skipping_cpp(Source& s,
                                                          const std::vector<Span>& skips) {
    size_t i = s.text.starts_with("\xef\xbb\xbf") ? 3 : 0;
    std::vector<Token> out;
    for (const auto& skip : skips) {
        if (skip.start < i || skip.end <= skip.start || skip.end > s.text.size() ||
            s.text[skip.start] != '{' || s.text[skip.end - 1] != '}') {
            return std::nullopt;
        }
        auto part = lex_range(s, i, skip.start, nullptr);
        // The End token sits where the scan stopped: past the span start means a comment or a
        // literal ran across it.
        if (part.back().span.start != skip.start) {
            return std::nullopt;
        }
        part.pop_back();
        if (out.empty()) {
            out = std::move(part);
        } else {
            out.insert(out.end(), std::make_move_iterator(part.begin()),
                       std::make_move_iterator(part.end()));
        }
        out.push_back({std::string(lazy_body_text), skip, Token::Symbol});
        i = skip.end;
    }
    auto rest = lex_range(s, i, s.text.size(), nullptr);
    out.insert(out.end(), std::make_move_iterator(rest.begin()),
               std::make_move_iterator(rest.end()));
    return out;
}

class Parser {
    Source& s;
    const std::vector<Token>& ts;
    SyntaxLayout* layout;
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
    // RF2.d.2 (F-030): each generic struct / enum of this file -> its parameter names, so a
    // method `fn Owner.m` (whose params are the owner's, D476) parses `B.Assoc` projections.
    // One token scan, on first need; a declaration after the method counts too.
    std::optional<std::map<std::string, std::vector<std::string>>> owner_generic_names;
    const std::vector<std::string>* owner_params(const std::string& owner) {
        if (!owner_generic_names) {
            owner_generic_names.emplace();
            for (size_t i = 0; i + 2 < ts.size(); ++i) {
                if ((ts[i].text != "struct" && ts[i].text != "enum") ||
                    ts[i + 1].kind != Token::Word || ts[i + 2].text != "<") {
                    continue;
                }
                auto& generic_names = (*owner_generic_names)[ts[i + 1].text];
                int angle_depth = 1;
                bool expect = true;
                for (size_t j = i + 3; j < ts.size() && angle_depth > 0; ++j) {
                    const auto& t = ts[j].text;
                    if (t == "{" || t == ";") {
                        break;
                    }
                    if (t == "<") {
                        ++angle_depth;
                    } else if (t == ">") {
                        --angle_depth;
                    } else if (t == ">>") {
                        angle_depth -= 2;
                    } else if (angle_depth == 1 && t == ",") {
                        expect = true;
                    } else if (angle_depth == 1 && expect && ts[j].kind == Token::Word &&
                               !((t == "linear" || t == "ref" || t == "const") &&
                                 j + 1 < ts.size() && ts[j + 1].kind == Token::Word)) {
                        generic_names.push_back(t);
                        expect = false;
                    }
                }
            }
        }
        const auto found = owner_generic_names->find(owner);
        return found == owner_generic_names->end() ? nullptr : &found->second;
    }
    // R4d d3 slice 7 (D755): the generics of the fn whose body is being parsed; a closure
    // literal whose tokens name one inherits them all (it is generic over them).
    std::vector<GenericParam> enclosing_generics;
    // R4d d2: closure literals lifted to module fns (appended after the module's own fns), and
    // the parameter / `let` names of the enclosing bodies (a closure naming one is a capture).
    std::vector<Function> closures;
    std::vector<std::string> local_names;
    size_t closure_count = 0;
    // L1: numbers the hidden locals of each range `for` (`$i1`, `$end1`, `$s1`).
    size_t hidden_loops = 0;
    size_t hidden_destructures = 0;
    // R4-4: statements a destructuring `let` adds after itself; block() splices them in.
    std::vector<S> spliced;
    // D1107: inside an `if` expression arm block, a last expression statement without `;`
    // (`{ let t = f(); t + 1 }`) is the arm's value. if_arm sets `tail_allowed` around each of
    // its direct statements (block() clears it for nested blocks); simple() / stmt() set
    // `tail_found` when they took such a tail.
    bool tail_allowed = false;
    bool tail_found = false;
    // L1 slice 5 (D628): a range value names `std::ops::Range` / `RangeInclusive` through a
    // hidden import (`$Range` / `$RangeInclusive`), added once per module that writes one.
    bool range_value_used = false;
    bool inclusive_range_used = false;
    bool text_literals = false;   // D780: a StringView text literal was parsed
    bool c_text_literals = false; // SA.5: a `c"..."` / `w"..."` literal was parsed
    // Parsing the type after `as`: a `*` there is multiplication, not a pointer suffix (D591).
    bool in_cast_type = false;
    // L4: the `@build::embed` literals made so far, in source order (Module::embeds).
    std::vector<Module::EmbedSite> embeds;
    // H5.4: conditional block statements, inner first (Module::condition_blocks).
    std::vector<Module::ConditionBlock> condition_blocks;
    // Recovery from token `origin` discards every node made at or after it.
    void drop_embeds(size_t origin) {
        const size_t from = origin < ts.size() ? ts[origin].span.start : SIZE_MAX;
        while (!embeds.empty() && embeds.back().start >= from) {
            embeds.pop_back();
        }
        // H5.4: the gated arms / blocks of the discarded nodes (select_target would touch freed
        // Stmt / Expr).
        std::erase_if(condition_blocks, [&](const auto& site) { return site.start >= from; });
    }
    // L4 (core-ergonomics.md section 4, D641, D-C217): `@build::embed("path")` -> `Slice<u8>`,
    // `@build::embed_text("path")` -> `StringView`, `@build::embed_dir("path")` ->
    // `Slice<(StringView, Slice<u8>)>`, after `@` (taken). The only built-in directives allowed in
    // expression position; the loader reads the file / directory (load_program).
    E embedding(const Token& at_sign) {
        mark(at_sign, SyntaxLayout::Prefix);
        identifier(); // `build` (expr() checked it)
        need("::");
        auto name = identifier();
        if (name.text != "embed" && name.text != "embed_text" && name.text != "embed_dir") {
            s.fail("E0801",
                   "unknown built-in '@build::" + name.text +
                       "' in an expression (only @build::embed / @build::embed_text / "
                       "@build::embed_dir)",
                   {at_sign.span.start, name.span.end});
        }
        const std::string spelled = "@build::" + name.text;
        mark(need("("), SyntaxLayout::Tight);
        if (peek().kind != Token::Text || peek().text.front() == '$') {
            s.fail("E0802", spelled + " takes one string literal path", peek().span);
        }
        auto path = take();
        if (at(",")) {
            s.fail("E0901", spelled + " options (`align = N`) land in L4 slice 2", peek().span);
        }
        need(")");
        auto e = make_expr();
        e->kind = Expr::Integer;
        if (name.text == "embed_dir") {
            e->literal = Expr::Literal::DirEntries;
            text_literals = true;
        } else if (name.text == "embed") {
            e->literal = Expr::Literal::Bytes;
        } else {
            e->literal = Expr::Literal::Text;
            text_literals = true;
        }
        e->text = decode_text(s, path);
        e->embed_pending = true;
        embeds.push_back({e.get(), at_sign.span.start});
        return e;
    }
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
    // Parser and module state a body parse may change: a body that changes none of it (and
    // holds no token a file-wide scan reads) parses alone exactly as inside its file.
    struct BodyMark {
        size_t pos, closures, closure_count, hidden_loops, hidden_destructures, embeds, conditions,
            resyncs, diagnostics, warnings;
        bool flags[4];
    };
    BodyMark body_mark() const {
        return {pos,
                closures.size(),
                closure_count,
                hidden_loops,
                hidden_destructures,
                embeds.size(),
                condition_blocks.size(),
                resyncs,
                s.diagnostics.size(),
                s.warnings.size(),
                {range_value_used, inclusive_range_used, text_literals, c_text_literals}};
    }
    bool body_unchanged(const BodyMark& mark) const {
        const BodyMark now = body_mark();
        if (now.closures != mark.closures || now.closure_count != mark.closure_count ||
            now.hidden_loops != mark.hidden_loops ||
            now.hidden_destructures != mark.hidden_destructures || now.embeds != mark.embeds ||
            now.conditions != mark.conditions || now.resyncs != mark.resyncs ||
            now.diagnostics != mark.diagnostics || now.warnings != mark.warnings ||
            !std::equal(std::begin(now.flags), std::end(now.flags), std::begin(mark.flags))) {
            return false;
        }
        // module(): the `StringView` / `CStr` / `WStr` imports scan every token; owner_params()
        // scans `struct` / `enum` heads.
        for (size_t k = mark.pos; k < now.pos && k < ts.size(); ++k) {
            const auto& t = ts[k];
            if (t.kind == Token::Word &&
                (t.text == "StringView" || t.text == "CStr" || t.text == "WStr" ||
                 t.text == "struct" || t.text == "enum")) {
                return false;
            }
        }
        return true;
    }
    // A fn whose body may be lazy: free, non-generic, synchronous, no member / test / main /
    // foreign ABI (the checker rewrites member bodies before checking them, `Self`).
    static bool portable_signature(const Function& f) {
        return f.name.find('.') == std::string::npos && f.name != "main" &&
               f.destructor_target.empty() && !f.conformance_statement && !f.receiver &&
               !f.method_type && f.generics.empty() && f.owner_generics == 0 && !f.const_fn &&
               !f.async_function && !f.generator && !f.closure && !f.test && !f.bench &&
               f.c_abi == Function::CAbi::None && !f.builtin;
    }
    bool at_lazy_body() const {
        return peek().kind == Token::Symbol && peek().text == lazy_body_text;
    }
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
    // H3.1a: the current `@` stack's non-target directives until a declaration attaches them.
    std::vector<BuiltinAnnotation> builtins;
    std::vector<UserAnnotation> user_annotations;
    std::set<std::string> import_aliases;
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
    // `std_only` (top level) receives the written `pub(std)` / `pub(pkg)` and `package` which
    // one it was; a struct field passes only `package`.
    bool visibility(std::optional<Span>* std_only = nullptr, bool* package = nullptr) {
        if (at("public")) {
            s.fail("E0003", "use 'pub' to expose a declaration; migrate legacy projects explicitly",
                   peek().span);
        }
        const auto start = peek().span;
        if (!eat("pub")) {
            return false;
        }
        // D1106: `pub(pkg)` = public to the modules of the defining package (items, methods,
        // fields).
        if (at("(") && pos + 2 < ts.size() && ts[pos + 1].text == "pkg" &&
            ts[pos + 2].text == ")") {
            if (!package) {
                s.fail("E0003", "pub(pkg) applies to declarations and struct fields only", start);
            }
            mark(take(), SyntaxLayout::Tight);
            take();
            const auto end = take().span.end;
            if (package) {
                *package = true;
            }
            if (std_only) {
                *std_only = Span{start.start, end};
            }
            return true;
        }
        // SO.2 D939: `pub(std)` = public to shipped std units only (top-level declarations).
        if (at("(") && pos + 2 < ts.size() && ts[pos + 1].text == "std" &&
            ts[pos + 2].text == ")") {
            if (!std_only) {
                s.fail("E0003", "pub(std) applies to top-level declarations only", start);
            }
            // take(), not pos += 2: the formatter's layout records taken tokens.
            mark(take(), SyntaxLayout::Tight);
            take();
            const auto end = take().span.end;
            if (std_only) {
                *std_only = Span{start.start, end};
            }
        }
        return true;
    }
    // D939: names a `pub(std)` declaration adds to the module (every collection a top-level
    // declaration lands in), recorded when the declaration's parse ends (any exit path).
    struct StdOnlyNames {
        Module& m;
        std::optional<Span> written;
        bool package = false; // D1106: `written` is a `pub(pkg)`
        size_t sizes[7];
        explicit StdOnlyNames(Module& module)
            : m(module),
              sizes{module.functions.size(),  module.constants.size(),    module.aliases.size(),
                    module.structures.size(), module.enumerations.size(), module.globals.size(),
                    module.interfaces.size()} {}
        StdOnlyNames(const StdOnlyNames&) = delete;
        StdOnlyNames& operator=(const StdOnlyNames&) = delete;
        template <class T> void add(const std::vector<T>& items, size_t from) {
            for (size_t k = from; k < items.size(); ++k) {
                Module::list(package ? m.pkg_only : m.std_only, items[k].name, *written);
            }
        }
        // Runs on every exit of the declaration branch (many `continue`s); only bad_alloc can
        // escape, which ends the compile anyway.
        // NOLINTNEXTLINE(bugprone-exception-escape)
        ~StdOnlyNames() {
            if (!written) {
                return;
            }
            add(m.functions, sizes[0]);
            add(m.constants, sizes[1]);
            add(m.aliases, sizes[2]);
            add(m.structures, sizes[3]);
            add(m.enumerations, sizes[4]);
            add(m.globals, sizes[5]);
            add(m.interfaces, sizes[6]);
        }
    };
    // c2 slice 4: a failed member of the interface / impl block opened at token `open` resyncs
    // to the next member (`fn`, `pub`, `type` between members) or the block's `}`, so later
    // members still parse in the block (Self in scope) instead of as top-level declarations.
    void recover_member(size_t open, size_t member_start) {
        drop_embeds(member_start);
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
    //
    // IS1 phase-end security review: recover() asks at every skipped token, so a fresh scan per
    // token was quadratic (`a<a<a<..`, `a::a::..`, `; a<[ ; a<[ ..`: 4 KB took 0.44 s). Each
    // path end and each `<` group's close is now computed once per parse (memo below), so all
    // calls together stay linear in the token count.
    bool conformance_statement_start() const {
        if (!statement_word(pos)) {
            return false;
        }
        size_t i = path_end(pos);
        if (i < ts.size() && ts[i].text == "<") {
            const auto [close, rem] = angle_group(i);
            if (close < 0 || rem != 0) {
                return false; // aborted, or a `>>` run closed past the group (old: depth < 0)
            }
            i = static_cast<size_t>(close) + 1;
        }
        return i < ts.size() && ts[i].text == "impl";
    }
    // H4.1b: a statement head `Name<.. P: B ..>` or `m::Name<.. P: B ..>` (a `:` right after a word
    // inside the group).
    bool bounded_statement_head() const {
        if (!statement_word(pos)) {
            return false;
        }
        const size_t open = path_end(pos);
        if (open >= ts.size() || ts[open].text != "<") {
            return false;
        }
        const long long close = angle_group(open).close;
        if (close < 0) {
            return false;
        }
        for (auto i = open + 2; i < static_cast<size_t>(close); ++i) {
            if (ts[i].text == ":" && statement_word(i - 1)) {
                return true;
            }
        }
        return false;
    }
    bool statement_word(size_t k) const {
        return k < ts.size() && ts[k].kind == Token::Word && !reserved_word(ts[k].text);
    }
    // Tokens the statement-head scans visited (CRUX_INTERNAL_TYPE_SCAN hook, `statement-scan`).
    mutable uint64_t statement_scanned = 0;
    // Index after the path `Word {:: Word}` starting at word k; memoized per chain.
    mutable std::vector<size_t> path_ends;
    size_t path_end(size_t k) const {
        if (path_ends.empty()) {
            path_ends.assign(ts.size(), 0);
        }
        std::vector<size_t> chain;
        size_t j = k;
        while (path_ends[j] == 0 && j + 2 < ts.size() && ts[j + 1].text == "::" &&
               statement_word(j + 2)) {
            chain.push_back(j);
            ++statement_scanned;
            j += 2;
        }
        const size_t end = path_ends[j] != 0 ? path_ends[j] : j + 1;
        path_ends[j] = end;
        for (const size_t c : chain) {
            path_ends[c] = end;
        }
        return end;
    }
    // The `<` group opened at token q: (index of the `>`-run token that closes it, levels that
    // run closes beyond this group), or close -1 when a terminator / unbalanced bracket / End
    // comes first. Balanced `(..)` / `[..]` inside the args (`Vec<(A, B)>`, `Holder<[u8; 4]>`);
    // `;` only directly inside `[..]`; `<` / `>` inside brackets are not angles. Every nested
    // group (angle or bracket) is a frame on an explicit stack (any depth, no recursion) and its
    // outcome depends only on the tokens after its opener, so it is memoized (close index or
    // -1) and a later scan jumps over it: each token is scanned directly by at most one angle
    // group and one bracket group. Angle frames sit below bracket frames (a `<` inside
    // brackets opens no frame of this scan; asked on its own it starts a fresh one).
    struct AngleClose {
        long long close = -2; // -2 = not computed yet
        long long rem = 0;
    };
    mutable std::vector<AngleClose> angle_closes; // per opener token: `<`, `(` or `[`
    AngleClose angle_group(size_t q0) const {
        if (angle_closes.empty()) {
            angle_closes.assign(ts.size(), AngleClose{});
        }
        if (angle_closes[q0].close != -2) {
            return angle_closes[q0];
        }
        struct Frame {
            size_t q;
            long long depth; // angle frames
            char closer;     // bracket frames: ')' / ']'; 0 = angle frame
        };
        std::vector<Frame> frames{{q0, 1, 0}};
        const auto abort_all = [&] {
            for (const auto& f : frames) {
                angle_closes[f.q] = {-1, 0};
            }
            frames.clear();
        };
        // The top frame lost `levels` at token c: close every frame that reaches depth <= 0.
        const auto drop = [&](size_t c, long long levels) {
            while (!frames.empty()) {
                frames.back().depth -= levels;
                if (frames.back().depth > 0) {
                    return;
                }
                levels = -frames.back().depth;
                angle_closes[frames.back().q] = {static_cast<long long>(c), levels};
                frames.pop_back();
            }
        };
        size_t i = q0 + 1;
        while (!frames.empty()) {
            ++statement_scanned;
            if (i >= ts.size()) {
                abort_all();
                break;
            }
            const auto& x = ts[i].text;
            const char closer = frames.back().closer;
            if (ts[i].kind == Token::End || x == "{" || x == "}" || x == "=" ||
                (x == ";" && closer != ']')) {
                abort_all();
                break;
            }
            if (x == "(" || x == "[" || (closer == 0 && x == "<")) {
                if (const auto known = angle_closes[i]; known.close == -1) {
                    abort_all();
                    break;
                } else if (known.close >= 0) {
                    i = static_cast<size_t>(known.close);
                    if (x == "<") {
                        drop(i, known.rem);
                    }
                } else if (x == "<") {
                    frames.push_back({i, 1, 0});
                } else {
                    frames.push_back({i, 0, x == "(" ? ')' : ']'});
                }
            } else if (x == ")" || x == "]") {
                if (closer != x.front()) {
                    abort_all();
                    break;
                }
                angle_closes[frames.back().q] = {static_cast<long long>(i), 0};
                frames.pop_back();
            } else if (closer != 0) {
                // inside brackets: `<` / `>` are not angles
            } else if (!x.empty() && x.front() == '>' &&
                       x.find_first_not_of('>') == std::string::npos) {
                drop(i, static_cast<long long>(x.size()));
            }
            ++i;
        }
        return angle_closes[q0];
    }
    void recover(size_t origin, bool declaration) {
        drop_embeds(origin);
        builtins.clear(); // H3.1a: a failed declaration's stack is not "unattached" (E0801)
        user_annotations.clear();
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
    // AX (D-C250): a diagnostic plus a note naming the Crux form of another language's spelling.
    [[noreturn]] void fail_note(const char* code, std::string message, Span span,
                                const char* note) {
        Diagnostic diagnostic{code, std::move(message), span, s.locate(span)};
        diagnostic.related.push_back({s.locate(span), note});
        s.fail(std::move(diagnostic));
    }
    // AX (D-C250): the note for a token other languages put where Crux expected `x`, or null.
    const char* foreign_token_note(const std::string& x) const {
        const auto& found = peek().text;
        if (found == "?") {
            return "Crux propagates an error with a prefix `try`: `let v = try f();` (no postfix "
                   "`?`)";
        }
        if (found == "!" && pos > 0 && ts[pos - 1].kind == Token::Word && pos + 1 < ts.size() &&
            ts[pos + 1].text == "(") {
            return "Crux has no macros (`name!(..)`); call a function";
        }
        if (x == "{" && found == "-" && pos + 1 < ts.size() && ts[pos + 1].text == ">") {
            return "Crux writes the result type after `:`: `fn f(x: i32): i32 { .. }`";
        }
        // SA.8 (D-C307): Zig's `errdefer f();` reads as the expression `errdefer` missing a `;`.
        if (x == ";" && pos > 0 && ts[pos - 1].text == "errdefer") {
            return "Crux has no `errdefer`: clean up through an owner's `drop`, a `defer` whose "
                   "call checks a success flag, or a `linear` guard the success path consumes";
        }
        return nullptr;
    }
    Token need(const std::string& x) {
        if (!at(x)) {
            std::string message = "expected '" + x + "', found '" + peek().text + "'";
            if (const char* note = foreign_token_note(x)) {
                fail_note("E0003", std::move(message), peek().span, note);
            }
            s.fail("E0003", std::move(message), peek().span);
        }
        return take();
    }
    void validate_identifier(const Token& token) {
        if (token.kind != Token::Word || reserved_word(token.text)) {
            if (token.text == "mut") {
                fail_note("E0003", "expected identifier", token.span,
                          "a binding that changes is `var x = ..`; `let` never reassigns (no "
                          "`let mut`)");
            }
            if (token.text == "new" && pos > 0 && &token == &ts[pos] && ts[pos - 1].text == "::") {
                fail_note("E0003", "expected identifier", token.span,
                          "type members use `.`: `Type.new()`; `::` only qualifies modules");
            }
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
    // H3.1a: an unsuffixed integer literal (`16`, `0x10`, `1_024`); nullopt otherwise.
    static std::optional<unsigned long long> literal_number(const std::string& text) {
        std::string digits;
        for (const char c : text) {
            if (c != '_') {
                digits += c;
            }
        }
        int base = 10;
        if (digits.size() > 2 && digits[0] == '0' &&
            std::isalpha(static_cast<unsigned char>(digits[1]))) {
            base = digits[1] == 'x' ? 16 : digits[1] == 'o' ? 8 : digits[1] == 'b' ? 2 : 0;
            digits.erase(0, 2);
        }
        if (base == 0 || digits.empty()) {
            return std::nullopt;
        }
        unsigned long long value = 0;
        for (const char c : digits) {
            const int digit = std::isdigit(static_cast<unsigned char>(c)) ? c - '0'
                              : std::isxdigit(static_cast<unsigned char>(c))
                                  ? std::tolower(static_cast<unsigned char>(c)) - 'a' + 10
                                  : base;
            if (digit >= base || value > (std::numeric_limits<unsigned long long>::max() -
                                          static_cast<unsigned>(digit)) /
                                             static_cast<unsigned>(base)) {
                return std::nullopt;
            }
            value = value * static_cast<unsigned>(base) + static_cast<unsigned>(digit);
        }
        return value;
    }
    static std::string directive_name(const BuiltinAnnotation& a) {
        return "@" + a.space + "::" + a.name;
    }
    // H3.1a: `@ns::name[(arg)]` of a reserved non-target namespace against the registry.
    // One literal argument at most (every schema takes <= 1), so no nesting reaches here.
    void builtin_annotation(const Token& start, const Token& space) {
        need("::");
        auto name = identifier();
        BuiltinAnnotation a{space.text, name.text, std::nullopt, std::nullopt, start.span};
        const auto* entry = annotations::find(a.space, a.name);
        if (!entry) {
            if (import_aliases.contains(space.text)) {
                const std::string note_text = "'" + space.text +
                                              "' is a reserved annotation namespace; alias the "
                                              "import (e.g. `import ... as my_" +
                                              space.text + ";`) to use user annotations from it";
                fail_note("E0801", "unknown built-in annotation '" + directive_name(a) + "'",
                          name.span, note_text.c_str());
            }
            s.fail("E0801", "unknown built-in annotation '" + directive_name(a) + "'", name.span);
        }
        for (const auto& seen : builtins) {
            if (seen.space == a.space && seen.name == a.name) {
                s.fail("E0803", "repeated directive '" + directive_name(a) + "'",
                       {start.span.start, name.span.end});
            }
        }
        a.span.end = name.span.end;
        bool parenthesized = false;
        if (at("(")) {
            parenthesized = true;
            mark(take(), SyntaxLayout::Tight);
            if (!at(")")) {
                auto argument = take();
                if (argument.kind == Token::Number) {
                    a.number = literal_number(argument.text);
                    if (!a.number) {
                        s.fail("E0802", directive_name(a) + " takes an unsuffixed integer literal",
                               argument.span);
                    }
                } else if (argument.kind == Token::Text) {
                    a.text = decode_text(s, argument);
                } else if (argument.kind == Token::Word) {
                    // H3.1b3 (D702): a const item name, `m::NAME` across modules; the checker
                    // folds it (and checks its range) before layouts.
                    std::string constant = argument.text;
                    Span constant_span = argument.span;
                    while (at("::")) {
                        take();
                        const auto part = identifier();
                        constant += "." + part.text;
                        constant_span.end = part.span.end;
                    }
                    a.constant = std::move(constant);
                    a.constant_span = constant_span;
                } else {
                    s.fail("E0802",
                           directive_name(a) + " takes an integer literal, a const name or a text",
                           argument.span);
                }
                // H7.4 / UA.1 / Test tags: FeatureList / TargetList / TagList take
                // comma-separated texts.
                while (entry &&
                       (entry->argument == annotations::Argument::FeatureList ||
                        entry->argument == annotations::Argument::TargetList ||
                        entry->argument == annotations::Argument::TagList) &&
                       a.text && at(",")) {
                    take();
                    const auto more = take();
                    if (more.kind != Token::Text) {
                        s.fail("E0802",
                               directive_name(a) +
                                   (entry->argument == annotations::Argument::TargetList
                                        ? " takes target names as texts"
                                    : entry->argument == annotations::Argument::TagList
                                        ? " takes tag names as texts"
                                        : " takes feature names as texts"),
                               more.span);
                    }
                    a.more_texts.push_back(decode_text(s, more));
                    if (a.more_texts.size() > 255) { // + the first > 256 (list bound)
                        s.fail("E0802",
                               directive_name(a) +
                                   (entry->argument == annotations::Argument::TargetList
                                        ? " takes at most 256 targets"
                                    : entry->argument == annotations::Argument::TagList
                                        ? " takes at most 256 tags"
                                        : " takes at most 256 features"),
                               more.span);
                    }
                }
                if (at(",")) {
                    s.fail("E0802", directive_name(a) + " takes at most one argument", peek().span);
                }
            }
            a.span.end = need(")").span.end;
        }
        auto bad = [&](const std::string& message) {
            s.fail("E0802", directive_name(a) + " " + message, a.span);
        };
        const bool numeric = entry->argument == annotations::Argument::PowerOfTwo ||
                             entry->argument == annotations::Argument::OptionalPowerOfTwo ||
                             entry->argument == annotations::Argument::BitWidth;
        if (a.constant) {
            if (!numeric) {
                bad("takes no const name");
            }
            builtins.push_back(std::move(a)); // range checked when the checker folds it
            return;
        }
        auto power_of_two = [&] {
            const auto n = a.number.value_or(0);
            if (!a.number || n == 0 || (n & (n - 1)) != 0 || n > annotations::max_alignment) {
                bad("takes a power of two from 1 to 2^32");
            }
        };
        switch (entry->argument) {
        case annotations::Argument::None:
            if (parenthesized) {
                bad("takes no argument");
            }
            break;
        case annotations::Argument::PowerOfTwo:
            power_of_two();
            break;
        case annotations::Argument::OptionalPowerOfTwo:
            if (parenthesized) {
                power_of_two();
            }
            break;
        case annotations::Argument::BitWidth:
            // H3.3a: 0 and widths past the field type are E0842 (checker check_bitfield).
            if (!a.number) {
                bad("takes a bit width from 1 to the field's width");
            }
            break;
        case annotations::Argument::Choice: {
            bool known = false;
            for (const auto choice : entry->choices) {
                known = known || (a.text && *a.text == choice);
            }
            if (!known) {
                std::string list;
                for (const auto choice : entry->choices) {
                    list += (list.empty() ? "\"" : ", \"") + std::string(choice) + "\"";
                }
                bad("takes one of " + list);
            }
            break;
        }
        case annotations::Argument::TargetValue:
            break; // `@target` never reaches here
        case annotations::Argument::EmbedPath:
            s.fail("E0801",
                   directive_name(a) + " is an expression (`let data = " + directive_name(a) +
                       "(\"file\");`), not a declaration directive",
                   a.span);
            break;
        case annotations::Argument::FeatureList:
            // H7.4: names are checked against the target's table by the checker (E0802).
            if (!a.text) {
                bad("takes feature names as texts: `@codegen::target_feature(\"avx2\")`");
            }
            break;
        case annotations::Argument::Symbol:
            // R6a.8: the symbol's spelling is checked with the declaration (E0603 / E0611).
            if (!a.text) {
                bad("takes the C symbol as a text: `@link::name(\"symbol\")`");
            }
            break;
        case annotations::Argument::TargetList: {
            if (!a.text) {
                bad("takes target names as texts: `@meta::annotation(\"field\")`");
            }
            std::set<std::string> seen_targets;
            auto check_target = [&](const std::string& target_text) {
                bool known = false;
                for (const auto choice : entry->choices) {
                    if (target_text == choice) {
                        known = true;
                        break;
                    }
                }
                if (!known) {
                    std::string list;
                    for (const auto choice : entry->choices) {
                        list += (list.empty() ? "\"" : ", \"") + std::string(choice) + "\"";
                    }
                    bad("takes target names from " + list + ", not \"" + target_text + "\"");
                }
                if (!seen_targets.insert(target_text).second) {
                    bad("repeated target \"" + target_text + "\"");
                }
            };
            check_target(*a.text);
            for (const auto& more : a.more_texts) {
                check_target(more);
            }
            break;
        }
        case annotations::Argument::TagList: {
            if (!a.text) {
                bad("takes tag names as texts: `@test::tag(\"slow\")`");
            }
            std::set<std::string> seen_tags;
            auto check_tag = [&](const std::string& tag_text) {
                if (tag_text.empty() || tag_text.size() > 64) {
                    bad("takes tag names of 1-64 ASCII characters (`a-z`, `A-Z`, `0-9`, `_`, `.`, "
                        "`-`)");
                }
                for (char raw_ch : tag_text) {
                    const auto ch = static_cast<unsigned char>(raw_ch);
                    const bool ok_ch = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                                       (ch >= '0' && ch <= '9') || ch == '_' || ch == '.' ||
                                       ch == '-';
                    if (!ok_ch) {
                        bad("invalid tag \"" + tag_text +
                            "\": use ASCII `a-z`, `A-Z`, `0-9`, `_`, `.`, `-`");
                    }
                }
                if (!seen_tags.insert(tag_text).second) {
                    bad("repeated tag \"" + tag_text + "\"");
                }
            };
            check_tag(*a.text);
            for (const auto& more : a.more_texts) {
                check_tag(more);
            }
            break;
        }
        }
        builtins.push_back(std::move(a));
    }
    // UA.1: `@module::Type [{ ... }]` in annotation position (initializer evaluated at compile
    // time).
    void user_annotation(const Token& start, const Token& first) {
        if (!at("::")) {
            s.fail("E0801",
                   "user annotations must be qualified (`@module::Name`), not '@" + first.text +
                       "'",
                   {start.span.start, first.span.end});
        }
        UserAnnotation ua;
        ua.path = first.text;
        ua.segment_spans.push_back(first.span);
        size_t segments = 1;
        while (at("::")) {
            take();
            auto seg = identifier();
            ua.path += '.' + seg.text;
            ua.segment_spans.push_back(seg.span);
            ++segments;
        }
        ua.path_span = {first.span.start, ua.segment_spans.back().end};
        if (at("(")) {
            s.fail("E0802",
                   "user annotation values use struct initializer syntax `@" + ua.path +
                       " { field: value }`, not positional `(...)`",
                   peek().span);
        }
        std::shared_ptr<Expr> init;
        {
            AstArenaPauseGuard pause;
            init = std::make_shared<Expr>();
            init->kind = Expr::Initializer;
            init->text = ua.path;
            init->module_segments = segments - 1;
            init->span = {start.span.start, ua.path_span.end};
            if (eat("{")) {
                initializer(*init);
                ua.span = {start.span.start, init->span.end};
            } else {
                init->rest_defaults = true;
                ua.span = {start.span.start, ua.path_span.end};
            }
        }
        ua.init = std::move(init);
        user_annotations.push_back(std::move(ua));
    }
    void attach_user_annotations(std::vector<UserAnnotation>& into) {
        into = std::move(user_annotations);
        user_annotations.clear();
    }
    // H3.1a: hand the stack's directives to a declaration of kind `target`, or E0801.
    void attach_builtins(std::vector<BuiltinAnnotation>& into, unsigned target) {
        for (const auto& a : builtins) {
            const auto* entry = annotations::find(a.space, a.name);
            if ((entry->targets & target) == 0) {
                s.fail("E0801", directive_name(a) + " attaches to " + std::string(entry->attaches),
                       a.span);
            }
        }
        // D695: a valid directive whose engine has not landed is refused, never ignored.
        for (const auto& a : builtins) {
            const auto* entry = annotations::find(a.space, a.name);
            if (const auto step = annotations::pending(*entry, target); !step.empty()) {
                s.fail("E0901",
                       "'" + directive_name(a) + "' parsed but has no layout effect yet (" +
                           std::string(step) + ")",
                       a.span);
            }
            if (a.space == "layout" && a.name == "gpu" && a.text && *a.text == "hlsl_cbuffer") {
                s.fail("E0901",
                       "'@layout::gpu(\"hlsl_cbuffer\")' parsed but has no layout effect yet "
                       "(H3.4b)",
                       a.span);
            }
        }
        into = std::move(builtins);
        builtins.clear();
    }
    // Directives left when the next declaration starts: their declaration kind took none.
    void refuse_unattached() {
        if (!builtins.empty()) {
            const auto& a = builtins.front();
            s.fail("E0801",
                   directive_name(a) + " does not attach to this declaration; it attaches to " +
                       std::string(annotations::find(a.space, a.name)->attaches),
                   a.span);
        }
        if (!user_annotations.empty()) {
            const auto& ua = user_annotations.front();
            s.fail("E0801",
                   "user annotation '@" + ua.path +
                       "' does not attach to this declaration; user annotations attach to struct, "
                       "enum, field, variant, or fn declarations",
                   ua.span);
        }
    }
    bool user_annotation_attachable() const {
        size_t at_token = pos;
        if (at_token < ts.size() && ts[at_token].text == "pub") {
            ++at_token;
            if (at_token + 2 < ts.size() && ts[at_token].text == "(" &&
                ts[at_token + 1].text == "std" && ts[at_token + 2].text == ")") {
                at_token += 3;
            }
        }
        if (at_token >= ts.size()) {
            return false;
        }
        if ((ts[at_token].text == "extern" || ts[at_token].text == "export") &&
            at_token + 2 < ts.size() && parse_abi(ts[at_token + 1].text) &&
            (ts[at_token + 2].text == "fn" ||
             (ts[at_token + 2].text == "unsafe" && at_token + 3 < ts.size() &&
              ts[at_token + 3].text == "fn"))) {
            return true;
        }
        // `[reflect] [linear] [ref] [c] struct` or `[linear] [ref] enum`
        size_t s_tok = at_token;
        if (s_tok < ts.size() && ts[s_tok].text == "reflect") {
            ++s_tok;
        }
        if (s_tok < ts.size() && ts[s_tok].text == "linear") {
            ++s_tok;
        }
        if (s_tok < ts.size() && ts[s_tok].text == "ref") {
            ++s_tok;
        }
        if (s_tok < ts.size() && ts[s_tok].text == "c" && s_tok + 1 < ts.size() &&
            ts[s_tok + 1].text == "struct") {
            ++s_tok;
        }
        if (s_tok < ts.size() && (ts[s_tok].text == "struct" || ts[s_tok].text == "enum")) {
            return true;
        }
        // `[inline|noinline] [const] [async|gen] [unsafe] fn`
        size_t f_tok = at_token;
        if (f_tok < ts.size() && (ts[f_tok].text == "inline" || ts[f_tok].text == "noinline")) {
            ++f_tok;
        }
        if (f_tok < ts.size() && ts[f_tok].text == "const") {
            ++f_tok;
        }
        if (f_tok < ts.size() && (ts[f_tok].text == "async" || ts[f_tok].text == "gen")) {
            ++f_tok;
        }
        if (f_tok < ts.size() && ts[f_tok].text == "unsafe") {
            ++f_tok;
        }
        return f_tok < ts.size() && ts[f_tok].text == "fn";
    }
    // Whether the declaration after an `@` stack can take built-in directives: `[pub] struct`,
    // `[pub] let` / `var`. Any other kind refuses the stack before it parses (E0801).
    bool directive_attachable() const {
        size_t at_token = pos;
        if (at_token < ts.size() && ts[at_token].text == "pub") {
            ++at_token;
        }
        // L-7 slice 2: `@layout::..` on a `reflect struct` / `reflect c struct` (dylib tables).
        if (at_token + 1 < ts.size() && ts[at_token].text == "reflect" &&
            (ts[at_token + 1].text == "struct" || ts[at_token + 1].text == "c")) {
            ++at_token;
        }
        if (at_token >= ts.size()) {
            return false;
        }
        // R6a.7 slice 4: `extern C let / var` takes `@link::dllimport`; R6a.8: `extern` /
        // `export C fn` and `extern C let / var` take `@link::name`.
        if ((ts[at_token].text == "extern" || ts[at_token].text == "export") &&
            at_token + 2 < ts.size() && parse_abi(ts[at_token + 1].text) &&
            (ts[at_token + 2].text == "let" || ts[at_token + 2].text == "var" ||
             ts[at_token + 2].text == "fn" || ts[at_token + 2].text == "unsafe")) {
            return true;
        }
        const auto& word = ts[at_token].text;
        const bool c_record =
            word == "c" && at_token + 1 < ts.size() &&
            (ts[at_token + 1].text == "struct" || ts[at_token + 1].text == "union");
        // D780: `[pub] ref struct` takes `@runtime::lang_item`.
        const bool ref_record =
            word == "ref" && at_token + 1 < ts.size() && ts[at_token + 1].text == "struct";
        // SA.6 slice 3: `[pub] [unsafe] fn` takes `@runtime::builtin`.
        const bool function = word == "fn" || (word == "unsafe" && at_token + 1 < ts.size() &&
                                               ts[at_token + 1].text == "fn");
        if (at_token == pos && ts[at_token].text == "test" && at_token + 1 < ts.size() &&
            ts[at_token + 1].kind == Token::Text && !ts[at_token + 1].text.empty() &&
            ts[at_token + 1].text.front() == '"') {
            return true;
        }
        // H4.3: `[pub] static NAME: T = init;` takes the Static directives.
        return word == "struct" || word == "let" || word == "var" || word == "static" ||
               word == "thread_local" || c_record || ref_record || function;
    }
    // A struct field's `@` stack: `@target` stays top-level only (E0122). H3.4a: a field of a
    // `@layout::gpu` record also takes `@layout::vec` (GpuField); elsewhere it is E0801.
    // H9.2b: a `c struct` field also takes `@link::name` (CField).
    std::vector<BuiltinAnnotation>
    field_builtins(bool gpu_record = false, bool c_record = false, bool allow_user = true,
                   std::vector<UserAnnotation>* field_users = nullptr) {
        auto conditions = target_annotations();
        if (!conditions.empty()) {
            s.fail("E0122", "target annotations attach to top-level imports and declarations",
                   conditions.front().span);
        }
        std::vector<BuiltinAnnotation> result;
        attach_builtins(result, annotations::Field | (gpu_record ? annotations::GpuField : 0U) |
                                    (c_record ? annotations::CField : 0U));
        if (field_users && allow_user) {
            attach_user_annotations(*field_users);
        } else {
            refuse_unattached();
        }
        return result;
    }
    std::vector<UserAnnotation> variant_field_annotations() {
        auto conditions = target_annotations();
        if (!conditions.empty()) {
            s.fail("E0122", "target annotations attach to top-level imports and declarations",
                   conditions.front().span);
        }
        if (!builtins.empty()) {
            refuse_unattached();
        }
        std::vector<UserAnnotation> result;
        attach_user_annotations(result);
        return result;
    }
    std::vector<TargetPredicate> target_annotations() {
        std::vector<TargetPredicate> result;
        while (eat("@")) {
            auto start = ts[pos - 1];
            mark(start, SyntaxLayout::Prefix);
            auto space = identifier();
            // H5.3b: `@build::feature("x")` / `@build::profile("x")` / `@build::test` are
            // conditions; other `@build::` directives stay built-in annotations.
            const bool build_condition =
                space.text == "build" && at("::") && pos + 1 < ts.size() &&
                (ts[pos + 1].text == "feature" || ts[pos + 1].text == "profile" ||
                 ts[pos + 1].text == "test");
            if (space.text != "target" && !build_condition) {
                if (annotations::reserved_namespace(space.text)) {
                    builtin_annotation(start, space);
                } else {
                    user_annotation(start, space);
                }
                continue;
            }
            need("::");
            if (build_condition) {
                auto name = take();
                result.push_back(condition_leaf(start, "build::" + name.text));
            } else {
                result.push_back(condition_term(start));
            }
        }
        return result;
    }
    // H5.1: one condition after `@target::` or inside a combinator: a leaf `os("linux")`,
    // `build::feature("x")` (qualified inside combinators, D-H5.1), or `any` / `all` / `not`
    // of nested conditions.
    TargetPredicate condition_term(const Token& start) {
        Guard guard(*this);
        auto name = identifier();
        std::string predicate = name.text;
        if (predicate == "build" && at("::")) {
            need("::");
            predicate += "::" + identifier().text;
        }
        if (predicate != "any" && predicate != "all" && predicate != "not") {
            return condition_leaf(start, predicate, name.span);
        }
        TargetPredicate node;
        node.kind = predicate == "any"   ? TargetPredicate::Any
                    : predicate == "all" ? TargetPredicate::All
                                         : TargetPredicate::Not;
        node.predicate = predicate;
        mark(need("("), SyntaxLayout::Tight);
        if (!at(")")) {
            do {
                node.children.push_back(condition_term(peek()));
            } while (eat(","));
        }
        auto end = need(")");
        node.span = {start.span.start, end.span.end};
        if (node.children.empty() ||
            (node.kind == TargetPredicate::Not && node.children.size() != 1)) {
            s.fail("E0122",
                   node.kind == TargetPredicate::Not
                       ? "@target::not takes exactly one condition"
                       : "@target::" + predicate + " takes at least one condition",
                   node.span);
        }
        return node;
    }
    // `predicate("value")` after its name; `name_span` = the predicate name for E0120.
    TargetPredicate condition_leaf(const Token& start, const std::string& predicate,
                                   std::optional<Span> name_span = std::nullopt) {
        if (!condition_predicate(predicate)) {
            s.fail("E0120", "unknown built-in target predicate '" + predicate + "'",
                   name_span.value_or(start.span));
        }
        if (predicate == "build::test") {
            if (at("(")) {
                s.fail("E0122", "@build::test does not take arguments", peek().span);
            }
            return {predicate, "", {start.span.start, ts[pos - 1].span.end}};
        }
        mark(need("("), SyntaxLayout::Tight);
        if (peek().kind != Token::Text) {
            s.fail("E0122", "target predicates require one compile-time string literal",
                   peek().span);
        }
        auto argument = take();
        auto value = decode_text(s, argument);
        auto end = need(")");
        if (!target_predicate_value(predicate, value)) {
            s.fail("E0121",
                   "invalid value '" + value + "' for " +
                       (predicate.starts_with("build::") ? "@" : "@target::") + predicate,
                   argument.span);
        }
        return {predicate, std::move(value), {start.span.start, end.span.end}};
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
    // D1104: one import item, flat (`a::b::X as Y`) or grouped (`a::{X, b::{Y, Z as W}}`),
    // appended to `out` as the flat imports it means (parse-time desugar: the resolver only
    // sees flat imports). `prefix` = the dotted path written before this item's group.
    // Returns true when the item held a group.
    struct ImportItem {
        std::string path, alias;
        Span span;
    };
    bool import_tree(const std::string& prefix, std::vector<ImportItem>& out) {
        Guard guard(*this);
        const auto start = peek().span.start;
        auto name = identifier().text;
        if (!prefix.empty()) {
            name = prefix + '.' + name;
        }
        while (eat("::")) {
            if (at("{")) {
                const auto open = take();
                mark(open, SyntaxLayout::List);
                if (at("}")) {
                    const auto close = take(); // resync then resumes at the `;`
                    s.fail("E0003", "an import group lists at least one name",
                           {open.span.start, close.span.end});
                }
                do {
                    import_tree(name, out);
                } while (eat(",") && !at("}"));
                need("}");
                return true;
            }
            if (at("*")) {
                s.fail("E0003", "glob imports are not supported; name each item: import a::{X, Y};",
                       peek().span);
            }
            name += '.' + identifier().text;
        }
        if (at(".")) {
            s.fail("E0003", "imports use '::'; migrate dotted module paths", peek().span);
        }
        const auto dot = name.find_last_of('.');
        auto alias = name.substr(dot == std::string::npos ? 0 : dot + 1);
        if (eat("as")) {
            alias = identifier().text;
        }
        out.push_back({std::move(name), std::move(alias), {start, ts[pos - 1].span.end}});
        return false;
    }
    Type type_head() {
        Guard guard(*this);
        if (eat("&")) {
            mark_previous(SyntaxLayout::Prefix);
            auto form = eat("mut") ? Type::MutableReference : Type::SharedReference;
            return Type::compose(form, type_head());
        }
        if (eat("&&")) {
            // CX-279: `&&T` / `&&mut T` in type position is two `&` (the lexer's longest match
            // makes one `&&` token): `& &T` / `& &mut T`, as Rust splits it.
            mark_previous(SyntaxLayout::Prefix);
            auto form = eat("mut") ? Type::MutableReference : Type::SharedReference;
            return Type::compose(Type::SharedReference, Type::compose(form, type_head()));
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
            std::shared_ptr<const Expr> length;
            {
                AstArenaPauseGuard pause;
                length = to_shared_expr(expr());
            }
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
            result = Type::array(std::move(result), 0, text);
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
                {
                    AstArenaPauseGuard pause;
                    argument.value = to_shared_expr(pattern_literal());
                }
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
        // R4d d5: a later parameter's bound may name an earlier one's associated type
        // (`<I: Iterator, F: Fn(I.Item): bool>`); the caller sets the final list after.
        const auto outer_names = type_parameter_names;
        do {
            GenericParam param;
            // D-C216: `<linear T>` admits linear arguments (a prefix, not a bound). `linear`
            // followed by a name is the prefix; a lone `linear` is a parameter named linear.
            if (at("linear") && !type_remainder && pos + 1 < ts.size() &&
                ts[pos + 1].kind == Token::Word) {
                take();
                param.linear = true;
            }
            // DF.3a (D122): `<ref T>` admits borrowed arguments; `<linear ref T>` both (the
            // order of `linear ref struct`). Same rule: a lone `ref` is a parameter named ref.
            if (at("ref") && !type_remainder && pos + 1 < ts.size() &&
                ts[pos + 1].kind == Token::Word) {
                take();
                param.ref = true;
            }
            if ((param.linear || param.ref) && at("const")) {
                s.fail("E0003",
                       param.ref ? "`ref` does not apply to const parameters"
                                 : "`linear` does not apply to const parameters",
                       peek().span);
            }
            const bool constant = !param.linear && !param.ref && eat("const");
            auto name = identifier();
            param.name = name.text;
            param.span = name.span;
            type_parameter_names.push_back(param.name);
            if (constant) {
                need(":");
                param.const_type = type();
            } else if (eat(":")) {
                do {
                    param.bounds.push_back(path());
                    const auto& bound = param.bounds.back();
                    if ((bound == "Fn" || bound == "FnMut" || bound == "FnOnce") && at("(")) {
                        // R4d d3 slice 2 (spec grammar fn_interface): `Fn(A, B): R`.
                        mark(take(), SyntaxLayout::List);
                        std::vector<Type> inputs;
                        if (!at(")")) {
                            do {
                                inputs.push_back(type());
                            } while (eat(",") && !at(")"));
                        }
                        need(")");
                        Type result{"void"};
                        if (eat(":")) {
                            result = type();
                        }
                        param.fn_bound =
                            Type::function_pointer(std::move(inputs), std::move(result), false);
                        param.bound_args.push_back(nullptr);
                        continue;
                    }
                    // c7 slice 5 (D737): `T: ops::Mul<f32>` writes interface args.
                    param.bound_args.push_back(at("<") ? type_arguments() : nullptr);
                } while (eat("+"));
            }
            // R4c c7: `Rhs = Self` default (spec grammar generic_param); interfaces only.
            if (!constant && eat("=")) {
                param.default_type = type();
            }
            params.push_back(std::move(param));
        } while (eat(",") && !at(">"));
        type_parameter_names = outer_names;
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
    // R9 step 8: parsing a `gen fn` body (`yield e;` statements).
    bool generator_body = false;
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
                            // D-C369 (H6.1b): `f<u32>` as a value ends at `;` `,` `)` `]`
                            // (no comparison does: `a < b > ;` is no expression).
                            closes = next == "(" || next == "." || next == "::" || next == "{" ||
                                     next == ";" || next == "," || next == ")" || next == "]";
                        }
                        verdicts[o.at] = closes ? 1 : 2;
                        open.pop_back();
                    }
                }
            } else if (x == "(") {
                // Only a parenthesized type: never a call such as `f(b)`.
                // R4d d2: `fn(` opens a function pointer type's parameters.
                // L2.1: `: (` opens a tuple return type (`fn(): (i32, i32)`).
                if (before != "<" && before != "," && before != "(" && before != "&" &&
                    before != "mut" && before != "own" && before != "fn" && before != ":") {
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
                // R4d d2: `fn(A): R` in a type argument (`size_of<fn(i32): i32>()`).
                // H9.2: `extern C fn(A): R` too (`lib.symbol<extern C fn(c_int): c_int>(..)`).
                const bool type_start = before == "<" || before == "," || before == "(" ||
                                        before == "&" || before == ":";
                const bool c_function =
                    i >= 2 && parse_abi(before) && ts[i - 2].text == "extern"; // H6.1: any ABI
                const bool function_type =
                    x == "fn" && ts[i + 1].text == "(" && (type_start || c_function);
                const bool extern_type = x == "extern" && parse_abi(ts[i + 1].text) && type_start;
                if (reserved_word(x) && x != "mut" && x != "own" && !pointee && !function_type &&
                    !extern_type) {
                    fail_all();
                }
            } else if ((x == ":" && before == ")" && parens >= 0) ||
                       (x == "..." && parens > 0 && (before == "," || before == "(")) ||
                       (x == "." && ts[i + 1].kind == Token::Word &&
                        (before == "Self" || std::ranges::find(type_parameter_names, before) !=
                                                 type_parameter_names.end()))) {
                // R4d d2: a function pointer type's `): R` result. H9.2: a C variadic
                // pointer type's `...` (`extern C fn(A, ...)`). RF2.d.6 (F-045): `B.Cl` an
                // associated type of a type parameter (`ArrayList<B.Cl?>.new()`).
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
    // H6.1 (spec 15): the ABI name after `extern` / `export` (`C`, `sysv64`, `win64`, `efiapi`,
    // `vectorcall`); whether the target supports it is the checker's call (E0608 there too).
    Abi abi_word(const std::string& keyword, const Token& word) {
        if (word.kind == Token::Word) {
            if (const auto abi = parse_abi(word.text)) {
                return *abi;
            }
            if (word.text == "stdcall" || word.text == "fastcall" || word.text == "thiscall" ||
                word.text == "cdecl") {
                const std::string note = "`" + word.text +
                                         "` is a 32-bit x86 convention; on x86-64 this is C: "
                                         "write `" +
                                         keyword + " C`";
                fail_note("E0608", "unsupported calling convention '" + word.text + "'", word.span,
                          note.c_str());
            }
            if (word.text == "interrupt") {
                s.fail("E0608", "calling convention 'interrupt' is not implemented yet (H6.4)",
                       word.span);
            }
        }
        s.fail("E0608",
               "unsupported calling convention '" + word.text +
                   "'; known: C, sysv64, win64, efiapi, vectorcall",
               word.span);
    }
    Type type_atom() {
        if (eat("(")) {
            // D591: `x as (u8*)` parses the pointer suffix; the checker refuses the cast.
            CastTypeScope scope(*this, false);
            if (at(")")) {
                s.fail("E0003", "empty tuple type '()' does not exist; use 'void'", peek().span);
            }
            const auto reject_named_element = [&] {
                if (peek().kind == Token::Word && !reserved_word(peek().text) &&
                    pos + 1 < ts.size() && ts[pos + 1].text == ":") {
                    fail_note("E0003", "tuple elements cannot be named", peek().span,
                              "use a struct for named fields");
                }
            };
            reject_named_element();
            auto first = type();
            if (eat(",")) {
                if (at(")")) {
                    s.fail("E0003", "tuples require at least 2 elements (no 1-tuples)",
                           peek().span);
                }
                std::vector<Type> elements;
                elements.push_back(std::move(first));
                while (!at(")")) {
                    reject_named_element();
                    elements.push_back(type());
                    if (!eat(",")) {
                        break;
                    }
                }
                need(")");
                return Type::tuple(std::move(elements));
            }
            need(")");
            return first;
        }
        bool c_abi = false;
        Abi abi = Abi::C;
        if (at("extern")) {
            // R6a.7: `extern C fn(A): R`, a C-convention code pointer; H6.1: any ABI name.
            take();
            abi = abi_word("extern", take());
            if (!at("fn")) {
                s.fail("E0003",
                       std::string("expected 'fn' after 'extern ") + abi_name(abi) + "' in a type",
                       peek().span);
            }
            c_abi = true;
        }
        if (at("fn")) {
            // R4d d2 (spec 11 Function pointers): `fn(A, B): R`; the result binds the rest of
            // the type (`fn(): i32?` returns `i32?`): parenthesize to suffix the pointer.
            take();
            mark(need("("), SyntaxLayout::List);
            std::vector<Type> params;
            bool variadic = false;
            if (!at(")")) {
                do {
                    if (at("...")) {
                        // H9.1a (D-C78): `extern C fn(A, ...)`, call-only (dlsym'd variadics).
                        const auto dots = take();
                        if (!c_abi || abi != Abi::C) {
                            s.fail("E0871",
                                   "`...` is only allowed in an `extern C fn(..)` pointer type",
                                   dots.span);
                        }
                        if (!at(")")) {
                            s.fail("E0871", "`...` must be the last parameter", peek().span);
                        }
                        variadic = true;
                        break;
                    }
                    params.push_back(type());
                } while (eat(",") && !at(")"));
            }
            need(")");
            Type result{"void"};
            if (eat(":")) {
                result = type();
            } else if (at("[") || at("?") || at("*")) {
                // D743: a suffix after `fn(..)` never applies to the pointer itself, with or
                // without a result (`fn(): i32[2]` returns `i32[2]`).
                s.fail("E0003",
                       "parenthesize a function pointer type before a suffix: write "
                       "'(fn(..))[N]'",
                       peek().span);
            }
            return Type::function_pointer(std::move(params), std::move(result), c_abi, variadic,
                                          abi);
        }
        const auto path_start = peek().span.start;
        if (const auto& word = peek().text; (word == "Fn" || word == "FnMut" || word == "FnOnce") &&
                                            pos + 1 < ts.size() && ts[pos + 1].text == "(") {
            // R4d d3 slice 3 (D748): `Fn(A): R` as a type (the referent of `&Fn(A): R`).
            const std::string kind = take().text;
            mark(need("("), SyntaxLayout::List);
            std::vector<Type> params;
            if (!at(")")) {
                do {
                    params.push_back(type());
                } while (eat(",") && !at(")"));
            }
            need(")");
            Type result{"void"};
            if (eat(":")) {
                result = type();
            }
            return Type::fn_interface_type(kind, std::move(params), std::move(result));
        }
        auto name = path();
        if (layout) {
            layout->type_paths.push_back({path_start, ts[pos - 1].span.end});
        }
        // R4c c2 (spec 11): `Self.Name` (or `T.Name` for a type parameter) names an associated
        // type. Stop before `.{` so `self: &mut T.{...}` leaves `.{` for the receiver-view parser.
        const bool rv_brace = at(".") && pos + 1 < ts.size() && ts[pos + 1].text == "{";
        if (!rv_brace && at(".") &&
            (name == "Self" ||
             std::ranges::find(type_parameter_names, name) != type_parameter_names.end())) {
            take();
            name += '.' + identifier().text;
        }
        if (at(".") && !(at(".") && pos + 1 < ts.size() && ts[pos + 1].text == "{")) {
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
    // A prefix operator's operand (`*` `&` `-` `!` `~` `move` `try` `await` `&raw`): postfix
    // calls / members / indexing only (13), so `as` (12) applies to the whole prefix expression:
    // `*p as u64` = `(*p) as u64` (spec 20 `cast_expr = unary_expression "as" type`; CX-463).
    static constexpr int prefix_operand = 13;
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
                if (at("..")) { // RF1.a (D1026): `{ a: 1, .. }` = the rest take defaults
                    take();
                    e.rest_defaults = true;
                    break;
                }
                e.field_names.push_back(identifier().text);
                need(":");
                e.args.push_back(expr());
            } while (eat(",") && !at("}"));
        }
        e.span.end = need("}").span.end;
        tree_limit(e);
    }
    static E synthetic(Expr::Kind kind, std::string text, Span span) {
        auto e = make_expr();
        e->kind = kind;
        e->text = std::move(text);
        e->span = span;
        return e;
    }
    static S hidden_binding(std::string_view name, bool mutable_binding, E value, Span span) {
        auto st = make_stmt();
        st->kind = Stmt::Binding;
        st->name = name;
        st->mutable_binding = mutable_binding;
        st->expr = std::move(value);
        st->span = span;
        return st;
    }
    static bool literal_bound(const Expr& e) {
        if (e.kind == Expr::Unary && e.text == "-") {
            return literal_bound(*e.args[0]);
        }
        return e.kind == Expr::Integer && e.literal == Expr::Literal::Number;
    }
    // L1 (core-ergonomics.md section 1, D627-D631): `for (x in a..b)` / `a..=b` and
    // `for (x in xs)` over an array or view. `loop` has consumed `for (`. A parser rewrite to a
    // counting `for` inside a Block (`range_for`), so the checker, borrow checker and lowering
    // see an ordinary index loop:
    //   range: `{ let $endN = b; var $iN = a; for (; $iN < $endN; $iN += 1) { let x = $iN; .. } }`
    //          (a literal start binds after the end, so it takes the end's type; the checker
    //          types the second hidden binding as the first, D-C264)
    //   view:  `{ let $sN = &xs[..]; var $iN: usize = 0; for (; $iN < $sN.len(); $iN += 1)
    //          { let x = &$sN[$iN]; .. } }` (the view holds the loan on xs for the whole loop)
    bool for_in_pattern_follows() const {
        if (pos >= ts.size()) {
            return false;
        }
        if (ts[pos].kind == Token::Word && pos + 1 < ts.size() &&
            (ts[pos + 1].text == "in" || ts[pos + 1].text == ",")) {
            return true;
        }
        if (ts[pos].text != "(" && ts[pos].text != "{" && !typed_struct_pattern_follows()) {
            return false;
        }
        size_t i = pos;
        int paren = 0;
        int brace = 0;
        int angle = 0;
        bool saw_delim = false;
        while (i < ts.size()) {
            const auto& txt = ts[i].text;
            if (txt == ";" || ts[i].kind == Token::End) {
                return false;
            }
            if (txt == "(") {
                ++paren;
                saw_delim = true;
            } else if (txt == ")") {
                if (paren == 0) {
                    return false;
                }
                --paren;
            } else if (txt == "{") {
                ++brace;
                saw_delim = true;
            } else if (txt == "}") {
                if (brace == 0) {
                    return false;
                }
                --brace;
            } else if (txt == "<") {
                ++angle;
            } else if (txt == ">" && angle > 0) {
                --angle;
            }
            ++i;
            if (saw_delim && paren == 0 && brace == 0 && angle == 0) {
                return i < ts.size() && ts[i].text == "in";
            }
        }
        return false;
    }
    S range_for(S loop) {
        BindingPattern pattern;
        if (at("(") || at("{") || typed_struct_pattern_follows()) {
            pattern = parse_binding_pattern(false);
        } else {
            const auto name = identifier();
            if (at(",")) {
                fail_note("E0003", "a `for` binds one pattern", peek().span,
                          "index and element: `for ((i, x) in xs.enumerate())`");
            }
            pattern.kind = BindingPattern::Kind::Name;
            pattern.name = name.text;
            pattern.span = name.span;
        }
        need("in");
        const auto tag = std::to_string(++hidden_loops);
        auto first = expr();
        const bool range = at("..") || at("..=");
        const bool inclusive = range && peek().text == "..=";
        E last;
        if (range) {
            take();
            last = expr();
        }
        const bool is_method_enum = !range && first->kind == Expr::MethodCall &&
                                    first->text == "enumerate" && first->args.size() == 1 &&
                                    !first->type_args;
        const bool is_call_enum = !range && first->kind == Expr::Call && first->args.empty() &&
                                  !first->type_args && first->text.ends_with(".enumerate") &&
                                  first->text.size() > std::string_view(".enumerate").size();
        const bool is_enumerate = is_method_enum || is_call_enum;
        if (is_method_enum) {
            first = std::move(first->args[0]);
            if (first->kind == Expr::Borrow) {
                first->parenthesized = false;
            }
        } else if (is_call_enum) {
            const size_t cut = first->text.size() - std::string_view(".enumerate").size();
            auto base = synthetic(Expr::Name, first->text.substr(0, cut), first->span);
            base->module_segments = first->module_segments;
            first = std::move(base);
        }
        const Span head{first->span.start, peek().span.start};
        need(")");
        const size_t saved_locals = local_names.size();
        collect_binding_names(pattern, local_names);
        auto user = block();
        local_names.resize(saved_locals);
        auto wrapper = make_stmt();
        wrapper->kind = Stmt::Block;
        wrapper->range_for = range;
        wrapper->for_enumerate = is_enumerate;
        wrapper->span = {loop->span.start, user->span.end};
        const auto index = "$i" + tag;
        E elem_init;
        if (range) {
            const auto end = "$end" + tag;
            const bool end_first = literal_bound(*first);
            auto start = hidden_binding(index, true, std::move(first), head);
            auto stop = hidden_binding(end, false, std::move(last), head);
            if (end_first) {
                wrapper->statements.push_back(std::move(stop));
                wrapper->statements.push_back(std::move(start));
            } else {
                wrapper->statements.push_back(std::move(start));
                wrapper->statements.push_back(std::move(stop));
            }
            auto compare = synthetic(Expr::Binary, inclusive ? "<=" : "<", head);
            compare->args.push_back(synthetic(Expr::Name, index, head));
            compare->args.push_back(synthetic(Expr::Name, end, head));
            loop->condition = std::move(compare);
            elem_init = synthetic(Expr::Name, index, pattern.span);
        } else {
            const auto view = "$s" + tag;
            // L1 slice 2 (D630): `for (x in &mut xs)` binds `x: &mut T` through an exclusive
            // view. The checker (`for_in_form`) turns the Block into the Iterator protocol
            // form when the iterable is not an array / view (D631, D-C265).
            wrapper->for_in = true;
            const bool exclusive =
                first->kind == Expr::Borrow && first->text == "&mut" && !first->parenthesized;
            if (exclusive) {
                first = std::move(first->args[0]);
            }
            wrapper->for_exclusive = exclusive;
            // A value that is not a place (`for (x in mk())`) is bound first: a view cannot
            // borrow a temporary. `&mut mk()` binds a `var`: the exclusive borrow needs a
            // mutable place.
            if (first->kind == Expr::Call || first->kind == Expr::MethodCall ||
                first->kind == Expr::ArrayLiteral || first->kind == Expr::ArrayRepeat ||
                first->kind == Expr::Try || first->kind == Expr::Match ||
                first->kind == Expr::Initializer) {
                const auto owner = "$a" + tag;
                wrapper->statements.push_back(
                    hidden_binding(owner, exclusive, std::move(first), head));
                first = synthetic(Expr::Name, owner, head);
            }
            auto all = synthetic(Expr::Index, "", head);
            all->range_index = true;
            all->args.push_back(std::move(first));
            all->args.push_back(synthetic(Expr::Integer, "0", head));
            // `&xs[..]`: a shared view, so the body may still read `xs` (a `SliceMut` / `&mut`
            // operand would otherwise keep its exclusive access).
            auto shared = synthetic(Expr::Borrow, exclusive ? "&mut" : "&", head);
            shared->args.push_back(std::move(all));
            wrapper->statements.push_back(hidden_binding(view, false, std::move(shared), head));
            auto start = hidden_binding(index, true, synthetic(Expr::Integer, "0", head), head);
            start->annotation = Type{"usize"};
            wrapper->statements.push_back(std::move(start));
            auto compare = synthetic(Expr::Binary, "<", head);
            compare->args.push_back(synthetic(Expr::Name, index, head));
            compare->args.push_back(synthetic(Expr::Call, view + ".len", head));
            loop->condition = std::move(compare);
            auto at_index = synthetic(Expr::Index, "", pattern.span);
            at_index->args.push_back(synthetic(Expr::Name, view, pattern.span));
            at_index->args.push_back(synthetic(Expr::Name, index, pattern.span));
            elem_init = synthetic(Expr::Borrow, exclusive ? "&mut" : "&", pattern.span);
            elem_init->args.push_back(std::move(at_index));
            if (is_enumerate) {
                auto pair = synthetic(Expr::Initializer, "$tuple", pattern.span);
                pair->field_names = {"0", "1"};
                pair->args.push_back(synthetic(Expr::Name, index, pattern.span));
                pair->args.push_back(std::move(elem_init));
                elem_init = std::move(pair);
            }
        }
        auto step = make_stmt();
        step->kind = Stmt::Assign;
        step->op = "+=";
        step->span = head;
        step->place = synthetic(Expr::Name, index, head);
        step->expr = synthetic(Expr::Integer, "1", head);
        loop->increment = std::move(step);
        if (inclusive) {
            // HX1.4 (L627): `a..=MAX` must not step past the end (`+= 1` overflowed: a debug
            // panic, an endless loop at release).
            const auto end = "$end" + tag;
            wrapper->statements.push_back(inclusive_range_step(
                *loop, [&](Span span) { return synthetic(Expr::Name, index, span); },
                [&](Span span) { return synthetic(Expr::Name, end, span); }, "$g" + tag, head));
        }
        auto body = make_stmt();
        body->kind = Stmt::Block;
        body->span = user->span;
        if (pattern.kind == BindingPattern::Kind::Name) {
            body->statements.push_back(
                hidden_binding(pattern.name, pattern.mut, std::move(elem_init), pattern.span));
        } else {
            const auto hidden = "$d" + std::to_string(++hidden_destructures);
            auto head_bind = hidden_binding(hidden, false, std::move(elem_init), pattern.span);
            head_bind->destructure = build_destructure_info(pattern, true);
            body->statements.push_back(std::move(head_bind));
            splice_pattern_elements(hidden, pattern, pattern.span, true, body->statements, false);
        }
        body->statements.push_back(std::move(user));
        loop->body = std::move(body);
        loop->span.end = wrapper->span.end;
        wrapper->statements.push_back(std::move(loop));
        return wrapper;
    }
    // `if let NAME = optional` (not a pattern): a plain word followed by `=`. Literal words
    // (`true` / `false` / `null`) are never a binding name: they take the pattern path, which
    // rejects them as patterns (E0003).
    bool let_name_form() {
        const auto& word = peek().text;
        return peek().kind == Token::Word && word != "_" && word != "ok" && word != "err" &&
               word != "true" && word != "false" && word != "null" && pos + 1 < ts.size() &&
               ts[pos + 1].text == "=";
    }
    // L1 (D-C221): `while let PATTERN = v { body }` is `while (true) { if let PATTERN = v { body }
    // else { break; } }` (the `if let` either form), so it keeps every `if let` / match rule and
    // `continue` re-tests the scrutinee. `loop` has consumed `while`.
    S while_let(S loop) {
        const auto let = take();
        loop->condition = synthetic(Expr::Boolean, "true", let.span);
        const auto stop = [&](Span span) {
            auto brk = make_stmt();
            brk->kind = Stmt::Break;
            brk->span = span;
            auto b = make_stmt();
            b->kind = Stmt::Block;
            b->span = span;
            b->statements.push_back(std::move(brk));
            return b;
        };
        auto inner = make_stmt();
        inner->span.start = let.span.start;
        if (let_name_form()) {
            inner->kind = Stmt::IfLet;
            inner->name = identifier().text;
            local_names.push_back(inner->name);
            need("=");
            inner->condition = expr(1, false);
            inner->body = block();
            inner->span.end = ts[pos - 1].span.end;
            inner->otherwise = stop({inner->span.end, inner->span.end});
        } else {
            inner = if_let_pattern(std::move(inner));
            auto& rest = *inner->expr->arms[1];
            if (rest.span.start != rest.span.end) {
                s.fail("E0003", "a `while let` has no `else`", rest.span);
            }
            rest.body = stop(rest.span);
        }
        if (at("else")) {
            s.fail("E0003", "a `while let` has no `else`", peek().span);
        }
        auto body = make_stmt();
        body->kind = Stmt::Block;
        body->span = inner->span;
        body->statements.push_back(std::move(inner));
        loop->body = std::move(body);
        loop->span.end = ts[pos - 1].span.end;
        return loop;
    }
    // A match value pattern bound: an integer or char / byte literal, optionally negated.
    // L8 (D-C221): `if let PATTERN = value { A } else { B }` with any match pattern is the
    // statement `match value { PATTERN => { A } _ => { B } }`, so it keeps every match rule
    // (bindings, exhaustiveness-free catch-all, borrow narrowing). `if let name = optional`
    // stays Stmt::IfLet. `st` has consumed `if let`.
    S if_let_pattern(S st) {
        auto match = make_expr();
        match->kind = Expr::Match;
        match->span.start = st->span.start;
        auto arm = make_match_arm();
        arm->span.start = peek().span.start;
        match_pattern(*arm);
        need("=");
        match->args.push_back(expr(1, false));
        const size_t outer_locals = local_names.size();
        local_names.insert(local_names.end(), arm->bindings.begin(), arm->bindings.end());
        arm->body = block(); // R8 carry: pattern bindings are capturable locals
        local_names.resize(outer_locals);
        arm->span.end = ts[pos - 1].span.end;
        auto rest = make_match_arm();
        rest->wildcard = true;
        rest->span.start = ts[pos - 1].span.end;
        if (eat("else")) {
            rest->span.start = ts[pos - 1].span.start;
            rest->body = at("if") ? stmt() : block();
        } else {
            rest->body = make_stmt();
            rest->body->kind = Stmt::Block;
            rest->body->span = {rest->span.start, rest->span.start};
        }
        rest->span.end = ts[pos - 1].span.end;
        match->arms.push_back(std::move(arm));
        match->arms.push_back(std::move(rest));
        match->span.end = ts[pos - 1].span.end;
        st->kind = Stmt::Match;
        st->if_let_pattern = true;
        st->expr = std::move(match);
        st->span.end = ts[pos - 1].span.end;
        return st;
    }
    // D1107: an `if` expression arm `{ statements.. value }`: the last statement, an expression
    // without `;`, is the arm's value (arm.expr); the statements before it stay arm.body, a
    // Block (absent when the arm is just `{ value }`). An arm without a value keeps its body
    // only, which must leave (`return` / panic) like a value match's block arm (D1068). Inside
    // the arm, `if` not followed by `(` / `let` starts a nested `if` expression.
    void if_arm(MatchArm& arm) {
        Guard guard(*this);
        auto b = make_stmt();
        b->kind = Stmt::Block;
        auto opening = need("{");
        b->span.start = opening.span.start;
        // One line when the whole chain fits and every arm is just its value, else laid out
        // like a match body; no line break after its `}` (`if c { a } else { b } + 1`).
        mark(opening, SyntaxLayout::IfArm);
        const size_t outer_locals = local_names.size();
        const bool outer_tail = tail_allowed; // a nested `if` expression is the outer arm's tail
        bool tail = false;
        while (!at("}") && peek().kind != Token::End) {
            auto origin = pos;
            try {
                tail_allowed = true;
                tail_found = false;
                const bool nested_if = at("if") && pos + 1 < ts.size() && ts[pos + 1].text != "(" &&
                                       ts[pos + 1].text != "let";
                b->statements.push_back(nested_if ? simple() : stmt());
                tail_allowed = false;
                for (auto& part : spliced) {
                    b->statements.push_back(std::move(part));
                }
                spliced.clear();
                if (tail_found) {
                    tail = true;
                    break;
                }
            } catch (const Stop&) {
                tail_allowed = false;
                spliced.clear();
                recover(origin, false);
                ++resyncs;
            }
        }
        tail_allowed = outer_tail;
        tail_found = false;
        local_names.resize(std::min(local_names.size(), outer_locals));
        b->span.end = need("}").span.end;
        arm.span.end = b->span.end;
        if (tail) {
            arm.expr = std::move(b->statements.back()->expr);
            b->statements.pop_back();
        }
        if (!tail || !b->statements.empty()) {
            arm.body = std::move(b);
        }
    }
    // D1107: `if c { a } else { b }` in expression position (`t` = the taken `if`) is the value
    // match `Expr::Match` with text "if": args = {c}, arms = {then, else (wildcard)}; the checker
    // types c as bool and dispatches on it. `else if` nests another such expression as the else
    // arm's value; `if let PATTERN = v { a } else { b }` is text "if let" with the pattern arm
    // (the `if let` statement's D-C221 form). `else` is required: the expression needs a value
    // either way.
    E if_expression(const Token& t) {
        Guard guard(*this);
        auto match = make_expr();
        match->kind = Expr::Match;
        match->text = "if";
        match->span.start = t.span.start;
        auto then = make_match_arm();
        const size_t outer_locals = local_names.size();
        if (eat("let")) {
            then->span.start = peek().span.start;
            match->text = "if let";
            if (let_name_form()) {
                // D1120: `if let name = optional { a } else { b }`: the then arm binds the
                // payload as its one binding, with no pattern (checker if_let_name).
                then->bindings.push_back(identifier().text);
            } else {
                match_pattern(*then);
            }
            need("=");
            match->args.push_back(expr(1, false));
            local_names.insert(local_names.end(), then->bindings.begin(), then->bindings.end());
        } else {
            match->args.push_back(expr(1, false));
            then->span.start = peek().span.start;
        }
        if_arm(*then);
        local_names.resize(outer_locals);
        auto otherwise = make_match_arm();
        otherwise->wildcard = true;
        if (!at("else")) {
            fail_note("E0003", "an `if` expression needs an `else` arm", peek().span,
                      "its value is needed whichever way the condition goes: `if c { a } else "
                      "{ b }`; a statement `if (c) { .. }` (at the start of a statement) needs "
                      "no `else`");
        }
        otherwise->span.start = take().span.start;
        if (at("if")) {
            const auto word = take();
            otherwise->expr = if_expression(word);
            tree_limit(*otherwise->expr);
            otherwise->span.end = otherwise->expr->span.end;
        } else {
            if_arm(*otherwise);
        }
        match->arms.push_back(std::move(then));
        match->arms.push_back(std::move(otherwise));
        match->span.end = ts[pos - 1].span.end;
        return match;
    }
    // `ok(` / `err(`: the positional result variant form (a bare `ok` stays an identifier).
    bool result_pattern_follows() const {
        return (at("ok") || at("err")) && pos + 1 < ts.size() && ts[pos + 1].text == "(";
    }
    bool sub_pattern_follows() const {
        return at("(") || at("{") || typed_struct_pattern_follows() || at("true") || at("false") ||
               at("-") || peek().kind == Token::Number || peek().kind == Token::Char || at(".") ||
               result_pattern_follows();
    }
    std::vector<MatchValuePattern> parse_value_patterns() {
        std::vector<MatchValuePattern> list;
        do {
            MatchValuePattern pattern;
            pattern.span.start = peek().span.start;
            pattern.low = pattern_literal();
            if (eat("..")) {
                pattern.exclusive = true;
                pattern.high = pattern_literal();
            } else if (eat("..=")) {
                pattern.high = pattern_literal();
            }
            pattern.span.end = ts[pos - 1].span.end;
            list.push_back(std::move(pattern));
        } while (eat("|"));
        return list;
    }
    std::shared_ptr<MatchPattern> parse_match_pattern(std::vector<std::string>& out_bindings) {
        Guard guard(*this);
        auto p = std::make_shared<MatchPattern>();
        if (eat("_")) {
            p->kind = MatchPattern::Kind::Wildcard;
            p->span = ts[pos - 1].span;
            return p;
        }
        if (eat("true") || eat("false")) {
            p->kind = MatchPattern::Kind::Bool;
            p->span = ts[pos - 1].span;
            p->bool_val = ts[pos - 1].text == "true";
            return p;
        }
        if (at("-") || peek().kind == Token::Number || peek().kind == Token::Char) {
            p->kind = MatchPattern::Kind::Value;
            p->span.start = peek().span.start;
            p->values = parse_value_patterns();
            p->span.end = ts[pos - 1].span.end;
            return p;
        }
        if (at("(")) {
            p->kind = MatchPattern::Kind::Tuple;
            const auto opening = need("(");
            mark(opening, SyntaxLayout::List);
            if (at(")")) {
                s.fail("E0003", "a tuple pattern needs at least 2 elements",
                       Span{opening.span.start, peek().span.end});
            }
            while (!at(")")) {
                if (eat("..")) {
                    p->rest = true;
                    if (eat(",") && !at(")")) {
                        s.fail("E0003", "'..' must be the last element of a tuple pattern",
                               peek().span);
                    }
                    break;
                }
                const size_t idx = p->arity++;
                auto sub = parse_match_pattern(out_bindings);
                p->entries.push_back(MatchPattern::Entry{std::to_string(idx), sub->span, sub});
                if (!eat(",")) {
                    break;
                }
            }
            const auto closing = need(")");
            p->span = {opening.span.start, closing.span.end};
            if (p->arity == 0) {
                s.fail("E0003", "expected a match pattern instead of '(..)'", p->span);
            }
            if (p->arity == 1 && !p->rest) {
                s.fail("E0003",
                       "a single-element tuple pattern is not valid (tuples have at least 2 "
                       "elements)",
                       p->span);
            }
            return p;
        }
        if (at("{") || typed_struct_pattern_follows()) {
            p->kind = MatchPattern::Kind::Struct;
            p->span.start = peek().span.start;
            if (!at("{")) {
                p->struct_type = type();
            }
            const auto opening = need("{");
            mark(opening, SyntaxLayout::List);
            while (!at("}")) {
                if (eat("..")) {
                    p->rest = true;
                    if (eat(",") && !at("}")) {
                        s.fail("E0003", "'..' must be the last item in a struct pattern",
                               peek().span);
                    }
                    break;
                }
                if (at("var")) {
                    s.fail("E0003", "match bindings are immutable (omit `var`)", peek().span);
                }
                const auto field = identifier();
                if (eat(":")) {
                    auto sub = parse_match_pattern(out_bindings);
                    p->entries.push_back(MatchPattern::Entry{field.text, field.span, sub});
                } else {
                    auto leaf = std::make_shared<MatchPattern>();
                    leaf->kind = MatchPattern::Kind::Binding;
                    leaf->span = field.span;
                    leaf->name = field.text;
                    out_bindings.push_back(field.text);
                    p->entries.push_back(MatchPattern::Entry{field.text, field.span, leaf});
                }
                if (!eat(",")) {
                    break;
                }
            }
            const auto closing = need("}");
            p->span.end = closing.span.end;
            return p;
        }
        if (result_pattern_follows()) {
            // `ok(p)` / `err(p)` / `ok()`: the payload is the variant's one `payload` field.
            p->kind = MatchPattern::Kind::Variant;
            const auto word = take();
            p->span.start = word.span.start;
            p->name = word.text;
            mark(need("("), SyntaxLayout::Tight);
            if (!at(")")) {
                auto sub = parse_match_pattern(out_bindings);
                p->entries.push_back(MatchPattern::Entry{"payload", sub->span, sub});
            }
            p->span.end = need(")").span.end;
            return p;
        }
        if (at(".")) {
            // `.v` / `.v { f, f: p }`: the same payload forms as a variant arm (D-C221).
            p->kind = MatchPattern::Kind::Variant;
            const auto dot = need(".");
            mark(dot, SyntaxLayout::Prefix);
            p->span.start = dot.span.start;
            const auto name = identifier();
            p->name = '.' + name.text;
            p->span.end = name.span.end;
            if (eat("{")) {
                mark_previous(SyntaxLayout::List);
                while (!at("}")) {
                    const auto field = identifier();
                    if (eat(":")) {
                        auto sub = parse_match_pattern(out_bindings);
                        p->entries.push_back(MatchPattern::Entry{field.text, field.span, sub});
                    } else {
                        auto leaf = std::make_shared<MatchPattern>();
                        leaf->kind = MatchPattern::Kind::Binding;
                        leaf->span = field.span;
                        leaf->name = field.text;
                        out_bindings.push_back(field.text);
                        p->entries.push_back(MatchPattern::Entry{field.text, field.span, leaf});
                    }
                    if (!eat(",")) {
                        break;
                    }
                }
                p->span.end = need("}").span.end;
            }
            return p;
        }
        if (at("var")) {
            s.fail("E0003", "match bindings are immutable (omit `var`)", peek().span);
        }
        const auto id = identifier();
        if (id.text == "_") {
            p->kind = MatchPattern::Kind::Wildcard;
            p->span = id.span;
            return p;
        }
        p->kind = MatchPattern::Kind::Binding;
        p->span = id.span;
        p->name = id.text;
        out_bindings.push_back(id.text);
        return p;
    }
    // One match arm's pattern (shared by `match` and the `if let` pattern form, D-C221).
    void match_pattern(MatchArm& arm) {
        if (eat("_")) {
            arm.wildcard = true;
        } else if (at("ok") || at("err")) {
            arm.positional = true;
            arm.variant = '.' + take().text;
            mark(need("("), SyntaxLayout::Tight);
            if (!at(")")) {
                arm.fields.push_back("payload");
                if (sub_pattern_follows()) {
                    arm.payload_patterns.push_back(parse_match_pattern(arm.bindings));
                } else {
                    arm.bindings.push_back(identifier().text);
                }
            }
            need(")");
        } else if (at("(") || at("{") || typed_struct_pattern_follows()) {
            arm.is_struct_pattern = true;
            arm.pattern = parse_match_pattern(arm.bindings);
        } else if (!at(".")) {
            // Integer / char literal, `a..=b` and half-open `a..b` (D-C220) range patterns,
            // `|`-separated (D650).
            arm.values = parse_value_patterns();
        } else {
            mark(need("."), SyntaxLayout::Prefix);
            arm.variant = '.' + identifier().text;
            if (eat("{")) {
                mark_previous(SyntaxLayout::List);
                bool has_sub = false;
                std::vector<std::shared_ptr<MatchPattern>> sub_pats;
                if (!at("}")) {
                    do {
                        const auto field = identifier();
                        arm.fields.push_back(field.text);
                        if (eat(":")) {
                            if (sub_pattern_follows()) {
                                has_sub = true;
                                auto sub = parse_match_pattern(arm.bindings);
                                sub_pats.push_back(std::move(sub));
                            } else {
                                auto b = identifier();
                                arm.bindings.push_back(b.text);
                                auto leaf = std::make_shared<MatchPattern>();
                                if (b.text == "_") {
                                    leaf->kind = MatchPattern::Kind::Wildcard;
                                } else {
                                    leaf->kind = MatchPattern::Kind::Binding;
                                    leaf->name = b.text;
                                }
                                leaf->span = b.span;
                                sub_pats.push_back(std::move(leaf));
                            }
                        } else {
                            arm.bindings.push_back(field.text);
                            auto leaf = std::make_shared<MatchPattern>();
                            leaf->kind = MatchPattern::Kind::Binding;
                            leaf->name = field.text;
                            leaf->span = field.span;
                            sub_pats.push_back(std::move(leaf));
                        }
                    } while (eat(",") && !at("}"));
                }
                need("}");
                if (has_sub) {
                    arm.payload_patterns = std::move(sub_pats);
                }
            }
        }
    }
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
        auto value = make_expr();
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
        auto unary = make_expr();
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
            auto e = make_expr();
            e->kind = Expr::Integer;
            e->literal = Expr::Literal::Text;
            text_literals = true;
            e->text = std::move(value);
            e->span = t.span;
            return e;
        };
        const auto join = [&](E left, E right) {
            auto e = make_expr();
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
            if (hole.split != hole.close) {
                // R5.9a: the raw `,alignment:format` text and its source range; a handler
                // target reads it (D614), any other use refuses it (D600).
                result->link_name = s.text.substr(hole.split, hole.close - hole.split);
                result->field_indices = {hole.split, hole.close};
            }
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
            left = closure_literal(t);
            if (lowest <= 13 && at("(")) {
                s.fail("E0003", "parenthesize a closure literal before calling it", peek().span);
            }
            return left;
        }
        if (t.text == "@" && !at("build")) {
            s.fail("E0122", "target annotations attach to top-level imports and declarations",
                   t.span);
        }
        if (t.text == "if") {
            left = if_expression(t); // D1107
        } else if (t.text == "match") {
            left = make_expr();
            left->kind = Expr::Match;
            left->args.push_back(expr(1, false));
            mark(need("{"), SyntaxLayout::Match);
            while (!at("}") && peek().kind != Token::End) {
                auto arm = make_match_arm();
                arm->span.start = peek().span.start;
                if (at_condition()) { // H5.4b gated arm
                    arm->target_conditions = gated_part("match arm");
                }
                match_pattern(*arm);
                // R8 carry: arm bindings are locals for closure capture lists (guard + body).
                const size_t outer_locals = local_names.size();
                local_names.insert(local_names.end(), arm->bindings.begin(), arm->bindings.end());
                if (eat("if")) { // L8 (D649) guard
                    arm->guard = expr(1, false);
                }
                need("=>");
                if (at("{")) {
                    arm->body = block();
                    eat(",");
                } else {
                    arm->expr = expr();
                    need(",");
                }
                local_names.resize(outer_locals);
                arm->span.end = ts[pos - 1].span.end;
                if (!arm->target_conditions.empty()) {
                    condition_blocks.push_back(
                        {{}, nullptr, left.get(), arm.get(), arm->span.start});
                }
                left->arms.push_back(std::move(arm));
            }
            need("}");
        } else if (t.text == "@") {
            left = embedding(t);
        } else if (t.text == "try") {
            left = make_expr();
            left->kind = Expr::Try;
            left->args.push_back(expr(prefix_operand, named_initializer));
        } else if (t.text == "await") {
            // R9 step 3: `try await f()` = `try (await f())` (spec 20).
            left = make_expr();
            left->kind = Expr::Await;
            left->args.push_back(expr(prefix_operand, named_initializer));
        } else if (t.text == ".") {
            mark(t, SyntaxLayout::Prefix);
            left = make_expr();
            left->kind = Expr::Variant;
            left->text = '.' + identifier().text;
            if (named_initializer && eat("{")) {
                initializer(*left);
                left->kind = Expr::Variant;
            }
        } else if (t.text == "new") {
            left = make_expr();
            left->kind = Expr::New;
            if (at("fn")) {
                // R4d d4 slice 3 (D753): `new fn [move x](..) { .. }` boxes the closure's env;
                // the checker coerces the `own Env` to `own Fn(..)`.
                auto keyword = take();
                left->args.push_back(closure_literal(keyword));
                left->span = {t.span.start, left->args[0]->span.end};
                return left;
            }
            auto value = make_expr();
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
            left = make_expr();
            left->kind = Expr::RawAddress;
            left->text = eat("mut") ? "&raw mut" : "&raw";
            left->args.push_back(expr(prefix_operand, named_initializer));
        } else if (t.text == "&" || t.text == "*" || t.text == "move") {
            if (t.text != "move") {
                mark(t, SyntaxLayout::Prefix);
            }
            left = make_expr();
            left->kind = t.text == "&"   ? Expr::Borrow
                         : t.text == "*" ? Expr::Dereference
                                         : Expr::Move;
            left->text = t.text == "&" && eat("mut") ? "&mut" : t.text;
            left->args.push_back(expr(prefix_operand, named_initializer));
        } else if (t.text == "-" || t.text == "-%" || t.text == "+" || t.text == "!" ||
                   t.text == "~") {
            mark(t, SyntaxLayout::Prefix);
            left = make_expr();
            left->kind = Expr::Unary;
            left->text = t.text;
            left->args.push_back(expr(prefix_operand, named_initializer));
        } else if (t.text == "(") {
            if (at(")")) {
                s.fail("E0003", "empty tuple literal '()' does not exist", peek().span);
            }
            const auto check_named = [&] {
                if (peek().kind == Token::Word && pos + 1 < ts.size() && ts[pos + 1].text == ":") {
                    fail_note("E0003", "tuple elements cannot be named", ts[pos + 1].span,
                              "use a struct for named fields");
                }
            };
            check_named();
            auto first = expr();
            if (eat(",")) {
                if (at(")")) {
                    s.fail("E0003", "tuples require at least 2 elements (no 1-tuples)",
                           peek().span);
                }
                mark(t, SyntaxLayout::List);
                left = make_expr();
                left->kind = Expr::Initializer;
                left->text = "$tuple";
                left->args.push_back(std::move(first));
                while (!at(")")) {
                    check_named();
                    left->args.push_back(expr());
                    if (!eat(",")) {
                        break;
                    }
                }
                need(")");
                left->field_names.reserve(left->args.size());
                for (size_t i = 0; i < left->args.size(); ++i) {
                    left->field_names.push_back(std::to_string(i));
                }
            } else {
                need(")");
                left = std::move(first);
                left->parenthesized = true;
            }
        } else if (t.text == "[") {
            mark(t, SyntaxLayout::List);
            left = make_expr();
            left->kind = Expr::ArrayLiteral;
            if (!at("]")) {
                left->args.push_back(expr());
                if (eat(";")) {
                    left->kind = Expr::ArrayRepeat;
                    AstArenaPauseGuard pause;
                    left->count = to_shared_expr(expr());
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
            left = make_expr();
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
            } else if (t.kind == Token::Text && (t.text.front() == 'c' || t.text.front() == 'w')) {
                // R6a.9f: a C string literal (static CStr / WStr, NUL appended in lowering).
                left->kind = Expr::Integer;
                left->literal = t.text.front() == 'c' ? Expr::Literal::CText : Expr::Literal::WText;
                c_text_literals = true;
                left->text = decode_c_text(s, t);
            } else if (t.kind == Token::Text && t.text.front() == 'b') {
                // R6a.9g: a byte string literal, a static `Slice<u8>` like `@build::embed`.
                left->kind = Expr::Integer;
                left->literal = Expr::Literal::Bytes;
                left->text = decode_byte_text(s, t);
            } else if (t.kind == Token::Text) {
                // A string literal: a static StringView over its decoded UTF-8 bytes (R2 step
                // 3). An Integer node like char literals, so borrow analysis sees a constant.
                left->kind = Expr::Integer;
                left->literal = Expr::Literal::Text;
                text_literals = true;
                left->text = decode_text(s, t);
            } else if (t.kind == Token::FloatNumber) {
                left->kind = Expr::Float;
            } else if (t.text == "true" || t.text == "false") {
                left->kind = Expr::Boolean;
            } else if (t.text == "null") {
                left->kind = Expr::Null;
            } else if (t.text == "try" || t.text == "spawn") {
                s.fail("E0901", "expression feature '" + t.text + "' is not implemented", t.span);
            } else if (t.kind == Token::Word) {
                validate_identifier(t);
                left->kind = Expr::Name;
                while (eat("::")) {
                    left->text += '.' + identifier().text;
                    ++left->module_segments;
                }
                if (type_arguments_follow()) {
                    left->type_args = type_arguments();
                }
            } else if (t.text == "|" || t.text == "||") {
                fail_note("E0003", "expected expression", t.span,
                          "a closure is `fn(x: i32): i32 => x + 1` (no `|x|` syntax)");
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
                if (left->kind == Expr::Variant) {
                    s.fail("E0102", "an enum variant is not callable", left->span);
                }
                if ((left->kind != Expr::Name && left->kind != Expr::Member) ||
                    left->parenthesized) {
                    // R4d d2: a call through a function pointer value (`(s.f)(x)`, `a[i](x)`):
                    // a Call with empty text, args[0] = the callee.
                    auto callee = std::move(left);
                    left = make_expr();
                    left->kind = Expr::Call;
                    left->span = callee->span;
                    left->args.push_back(std::move(callee));
                    mark(take(), SyntaxLayout::List);
                    if (!at(")")) {
                        do {
                            left->args.push_back(expr());
                        } while (eat(",") && !at(")"));
                    }
                    left->span.end = need(")").span.end;
                    tree_limit(*left);
                    continue;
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
                auto cast = make_expr();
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
            if (at(".") && lowest <= 13 && pos + 1 < ts.size() &&
                (ts[pos + 1].kind == Token::Number || ts[pos + 1].kind == Token::FloatNumber)) {
                const auto pure_digits = [](std::string_view text) {
                    return !text.empty() && std::all_of(text.begin(), text.end(), digit);
                };
                take();
                auto tok = take();
                if (tok.kind == Token::Number) {
                    if (!pure_digits(tok.text)) {
                        s.fail("E0003", "tuple element index must be a decimal integer", tok.span);
                    }
                    auto member = make_expr();
                    member->kind = Expr::Member;
                    member->text = tok.text;
                    member->span = {left->span.start, tok.span.end};
                    member->args.push_back(std::move(left));
                    tree_limit(*member);
                    left = std::move(member);
                    continue;
                }
                const auto dot = tok.text.find('.');
                const auto first =
                    dot == std::string::npos ? std::string() : tok.text.substr(0, dot);
                const auto second =
                    dot == std::string::npos ? std::string() : tok.text.substr(dot + 1);
                const bool second_ident = valid_identifier(second) || second == "new";
                if (dot == std::string::npos || !pure_digits(first) ||
                    (!pure_digits(second) && !second_ident)) {
                    s.fail("E0003", "invalid member access after '.'", tok.span);
                }
                auto outer = make_expr();
                outer->kind = Expr::Member;
                outer->text = first;
                outer->span = {left->span.start, tok.span.start + dot};
                outer->args.push_back(std::move(left));
                tree_limit(*outer);
                auto inner = make_expr();
                inner->kind = Expr::Member;
                inner->text = second;
                if (second_ident && type_arguments_follow()) {
                    inner->type_args = type_arguments();
                }
                inner->span = {outer->span.start, ts[pos - 1].span.end};
                inner->args.push_back(std::move(outer));
                tree_limit(*inner);
                left = std::move(inner);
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
                auto member = make_expr();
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
                auto index = make_expr();
                index->kind = Expr::Index;
                index->args.push_back(std::move(left));
                // L1 (D632): `xs[a..b]` / `[a..=b]` / `[..b]` / `[a..]` / `[..]` is a view of
                // the source (args = base, start [, end]; no end = to the length).
                if (at("..") || at("..=")) {
                    index->args.push_back(synthetic(Expr::Integer, "0", peek().span));
                } else {
                    index->args.push_back(expr());
                }
                if (at("..") || at("..=")) {
                    index->range_index = true;
                    const auto dots = take();
                    if (!at("]")) {
                        auto end = expr();
                        if (dots.text == "..=") {
                            auto bump = synthetic(Expr::Binary, "+", end->span);
                            bump->args.push_back(std::move(end));
                            bump->args.push_back(synthetic(Expr::Integer, "1", dots.span));
                            end = std::move(bump);
                        }
                        index->args.push_back(std::move(end));
                    } else if (dots.text == "..=") {
                        s.fail("E0003", "an inclusive range `..=` needs an end", dots.span);
                    }
                }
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
            auto binary = make_expr();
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
        auto b = make_stmt();
        b->kind = Stmt::Block;
        auto opening = need("{");
        b->span.start = opening.span.start;
        mark(opening, SyntaxLayout::Block);
        const size_t outer_locals = local_names.size();
        const bool outer_tail = std::exchange(tail_allowed, false); // D1107: nested block
        while (!at("}") && peek().kind != Token::End) {
            auto origin = pos;
            try {
                b->statements.push_back(stmt());
                for (auto& part : spliced) {
                    b->statements.push_back(std::move(part));
                }
                spliced.clear();
            } catch (const Stop&) {
                spliced.clear();
                recover(origin, false);
                ++resyncs;
            }
        }
        local_names.resize(std::min(local_names.size(), outer_locals)); // names end with the block
        tail_allowed = outer_tail;
        b->span.end = need("}").span.end;
        return b;
    }
    // L1 slice 5 (D628, D-C268): `a..b` / `a..=b` as a value (a binding / assignment value or
    // a `return`) is the initializer `$Range{start: a, end: b}` of std::ops::Range<T> (T from
    // the bounds). `for` heads and `xs[a..b]` keep their own forms.
    E value_expr() {
        auto first = expr();
        if (!at("..") && !at("..=")) {
            return first;
        }
        const auto dots = take();
        const bool inclusive = dots.text == "..=";
        (inclusive ? inclusive_range_used : range_value_used) = true;
        auto last = expr();
        auto range = synthetic(Expr::Initializer, inclusive ? "$RangeInclusive" : "$Range",
                               {first->span.start, last->span.end});
        range->field_names = {"start", "end"};
        range->args.push_back(std::move(first));
        range->args.push_back(std::move(last));
        tree_limit(*range);
        return range;
    }
    // R4-4: `let T {` / `let a::T {` / `let T<A> {` / L2.1 `let (` / L2.2 `let {` starts a
    // destructuring `let`.
    bool destructure_follows() const {
        if (!(at("let") || at("var")) || pos + 1 >= ts.size()) {
            return false;
        }
        if (ts[pos + 1].text == "(" || ts[pos + 1].text == "{") {
            return true;
        }
        if (pos + 2 >= ts.size() || ts[pos + 1].kind != Token::Word) {
            return false;
        }
        const auto& next = ts[pos + 2].text;
        return next == "{" || next == "::" || next == "<";
    }
    struct BindingPattern {
        enum class Kind { Name, Wildcard, Tuple, Struct };
        Kind kind = Kind::Name;
        Span span;
        std::string name;
        bool mut = false;
        std::optional<Type> struct_type;
        struct Field {
            std::string key;
            Span span;
            std::unique_ptr<BindingPattern> sub;
        };
        std::vector<Field> fields;
        size_t arity = 0;
        bool rest = false;
    };
    bool typed_struct_pattern_follows() const {
        return peek().kind == Token::Word && pos + 1 < ts.size() &&
               (ts[pos + 1].text == "{" || ts[pos + 1].text == "::" || ts[pos + 1].text == "<");
    }
    BindingPattern parse_binding_pattern(bool default_mut) {
        Guard guard(*this);
        BindingPattern result;
        if (at("(")) {
            result.kind = BindingPattern::Kind::Tuple;
            const auto opening = need("(");
            mark(opening, SyntaxLayout::List);
            if (at(")")) {
                s.fail("E0003", "a tuple pattern needs at least 2 elements",
                       Span{opening.span.start, peek().span.end});
            }
            while (!at(")")) {
                if (eat("..")) {
                    result.rest = true;
                    if (eat(",") && !at(")")) {
                        s.fail("E0003", "'..' must be the last element of a tuple pattern",
                               peek().span);
                    }
                    break;
                }
                const size_t idx = result.arity++;
                auto sub = parse_binding_element(default_mut);
                const Span el_span = sub.span;
                result.fields.push_back(
                    BindingPattern::Field{std::to_string(idx), el_span,
                                          std::make_unique<BindingPattern>(std::move(sub))});
                if (!eat(",")) {
                    break;
                }
            }
            const auto closing = need(")");
            result.span = {opening.span.start, closing.span.end};
            if (result.arity == 0) {
                fail_note("E0003", "use `discard expr;` instead of an empty tuple pattern",
                          result.span, "write `discard expr;` to explicitly discard a value");
            }
            if (result.arity == 1 && !result.rest) {
                s.fail("E0003",
                       "a single-element tuple pattern is not valid (tuples have at least 2 "
                       "elements)",
                       result.span);
            }
            return result;
        }
        result.kind = BindingPattern::Kind::Struct;
        const Span start = peek().span;
        if (!at("{")) {
            result.struct_type = type();
        }
        const auto opening = need("{");
        mark(opening, SyntaxLayout::List);
        while (!at("}")) {
            if (eat("..")) {
                result.rest = true;
                if (eat(",") && !at("}")) {
                    s.fail("E0003", "'..' must be the last item in a struct pattern", peek().span);
                }
                break;
            }
            const bool saw_var = eat("var");
            const auto field = identifier();
            if (eat(":")) {
                if (saw_var) {
                    s.fail("E0003", "put `var` on the bound variable name after ':'", field.span);
                }
                auto sub = parse_binding_element(default_mut);
                result.fields.push_back(BindingPattern::Field{
                    field.text, field.span, std::make_unique<BindingPattern>(std::move(sub))});
            } else {
                auto leaf = std::make_unique<BindingPattern>();
                leaf->kind = BindingPattern::Kind::Name;
                leaf->span = field.span;
                leaf->name = field.text;
                leaf->mut = saw_var || default_mut;
                result.fields.push_back(
                    BindingPattern::Field{field.text, field.span, std::move(leaf)});
            }
            if (!eat(",")) {
                break;
            }
        }
        const auto closing = need("}");
        result.span = {start.start, closing.span.end};
        return result;
    }
    BindingPattern parse_binding_element(bool default_mut) {
        if (at("(") || at("{") || typed_struct_pattern_follows()) {
            return parse_binding_pattern(default_mut);
        }
        BindingPattern el;
        if (eat("_")) {
            el.kind = BindingPattern::Kind::Wildcard;
            el.span = ts[pos - 1].span;
            return el;
        }
        if (at(".") || result_pattern_follows()) {
            s.fail("E0003",
                   "a variant pattern can fail to match: destructure it with `match` or `if let`, "
                   "not `let` / `for`",
                   peek().span);
        }
        const Span start = peek().span;
        const bool mut = eat("var") || default_mut;
        const auto id = identifier();
        if (id.text == "_") {
            el.kind = BindingPattern::Kind::Wildcard;
            el.span = id.span;
            if (mut && !default_mut) {
                s.fail("E0003", "wildcard '_' cannot be bound with 'var'", start);
            }
            return el;
        }
        el.kind = BindingPattern::Kind::Name;
        el.span = {start.start, id.span.end};
        el.name = id.text;
        el.mut = mut;
        return el;
    }
    static void collect_binding_names(const BindingPattern& bp, std::vector<std::string>& out) {
        if (bp.kind == BindingPattern::Kind::Name) {
            out.push_back(bp.name);
            return;
        }
        for (const auto& f : bp.fields) {
            if (f.sub) {
                collect_binding_names(*f.sub, out);
            }
        }
    }
    std::shared_ptr<Stmt::Destructure> build_destructure_info(const BindingPattern& bp,
                                                              bool allow_ref) {
        auto d = std::make_shared<Stmt::Destructure>();
        d->tuple = bp.kind == BindingPattern::Kind::Tuple;
        d->arity = bp.arity;
        d->rest = bp.rest;
        d->allow_ref = allow_ref;
        if (bp.struct_type) {
            d->type = *bp.struct_type;
        }
        for (const auto& f : bp.fields) {
            const bool wild = !f.sub || f.sub->kind == BindingPattern::Kind::Wildcard;
            if (d->tuple && wild) {
                continue;
            }
            if (d->tuple) {
                d->indices.push_back(std::stoul(f.key));
            }
            d->fields.push_back(f.key);
            d->spans.push_back(f.span);
            if (wild) {
                d->names.emplace_back("_");
            } else if (f.sub->kind == BindingPattern::Kind::Name) {
                d->names.push_back(f.sub->name);
            } else {
                d->names.emplace_back("$nested");
            }
        }
        return d;
    }
    void splice_pattern_elements(const std::string& hidden, const BindingPattern& bp, Span end_span,
                                 bool allow_ref, std::vector<S>& out, bool record_locals) {
        for (const auto& f : bp.fields) {
            if (!f.sub || f.sub->kind == BindingPattern::Kind::Wildcard) {
                continue;
            }
            auto member = synthetic(Expr::Member, f.key, f.span);
            member->args.push_back(synthetic(Expr::Name, hidden, f.span));
            auto moved = synthetic(Expr::Move, "move", f.span);
            moved->args.push_back(std::move(member));
            if (f.sub->kind == BindingPattern::Kind::Name) {
                auto binding =
                    hidden_binding(f.sub->name, f.sub->mut, std::move(moved), f.sub->span);
                binding->destructure_part = true;
                if (record_locals) {
                    local_names.push_back(f.sub->name);
                }
                out.push_back(std::move(binding));
            } else {
                const auto sub_hidden = "$d" + std::to_string(++hidden_destructures);
                auto sub = hidden_binding(sub_hidden, false, std::move(moved), f.span);
                sub->destructure_part = true;
                sub->destructure = build_destructure_info(*f.sub, allow_ref);
                out.push_back(std::move(sub));
                splice_pattern_elements(sub_hidden, *f.sub, f.span, allow_ref, out, record_locals);
            }
        }
        auto end = make_stmt();
        end->kind = Stmt::Discard;
        end->expr = synthetic(Expr::Name, hidden, end_span);
        end->span = end_span;
        end->destructure_part = true;
        end->destructure_end = true;
        out.push_back(std::move(end));
    }
    // R4-4 / L2: `let T { a, b: x, .. } = v;`, `let { a, b } = v;`, `let (a, b) = v;`
    // become the hidden binding `let $dN = v;` plus per-element bindings and `discard $dN;` end.
    S destructure(bool semicolon) {
        const auto keyword = take();
        const auto pattern = parse_binding_pattern(keyword.text == "var");
        std::optional<Type> annotation;
        if (eat(":")) {
            annotation = type();
        }
        need("=");
        auto value = value_expr();
        if (!semicolon) {
            s.fail("E0003", "a destructuring `let` is a statement of its own", keyword.span);
        }
        need(";");
        const Span span{keyword.span.start, ts[pos - 1].span.end};
        const auto hidden = "$d" + std::to_string(++hidden_destructures);
        auto head = hidden_binding(hidden, false, std::move(value), span);
        head->annotation = std::move(annotation);
        head->destructure = build_destructure_info(pattern, false);
        splice_pattern_elements(hidden, pattern, span, false, spliced, true);
        return head;
    }
    S simple(bool semicolon = true) {
        if (destructure_follows()) {
            return destructure(semicolon);
        }
        auto st = make_stmt();
        st->span.start = peek().span.start;
        if (at("let") || at("var")) {
            st->kind = Stmt::Binding;
            st->mutable_binding = take().text == "var";
            if (at("_")) {
                fail_note("E0003", "'let _ = ...' is not valid; use 'discard ...;'", peek().span,
                          "to ignore a value, write `discard expr;`");
            }
            st->name = identifier().text;
            local_names.push_back(st->name);
            if (eat(":")) {
                st->annotation = type();
            }
            if (at(";")) {
                s.fail("E0901", "uninitialized locals are not supported; initialize this binding",
                       peek().span);
            }
            need("=");
            st->expr = value_expr();
        } else {
            st->expr = expr();
            st->kind = Stmt::Expression;
            static const std::set<std::string> assignment = {
                "=",  "+=", "-=",  "*=",  "/=",  "%=",  "&=",
                "|=", "^=", "<<=", ">>=", "+%=", "-%=", "*%="};
            if (assignment.contains(peek().text)) {
                st->kind = Stmt::Assign;
                st->op = take().text;
                if (st->expr->kind == Expr::Initializer && st->expr->text == "$tuple") {
                    fail_note("E0106", "destructuring assignment is not supported", st->expr->span,
                              "use `swap(&mut a, &mut b)` or separate assignments");
                }
                if (st->expr->kind != Expr::Name && st->expr->kind != Expr::Member &&
                    st->expr->kind != Expr::Dereference && st->expr->kind != Expr::Index) {
                    s.fail("E0106", "assignment requires an addressable place", st->expr->span);
                }
                st->place = std::move(st->expr);
                st->expr = value_expr();
            }
        }
        if (semicolon && tail_allowed && st->kind == Stmt::Expression && at("}")) {
            tail_found = true; // D1107: an `if` expression arm's value
        } else if (semicolon) {
            if (st->kind == Stmt::Expression && at("}")) {
                fail_note("E0003", "expected ';', found '}'", peek().span,
                          "a block never yields its last expression: end it with `;`, or write "
                          "`return value;` (Crux has no implicit tail return)");
            }
            need(";");
        }
        st->span.end = ts[pos - 1].span.end;
        return st;
    }
    // H5.4: a statement starting `@target::` or `@build::feature` / `@build::profile` /
    // `@build::test`.
    bool at_condition() const {
        if (!at("@") || pos + 2 >= ts.size() || ts[pos + 2].text != "::") {
            return false;
        }
        const auto& space = ts[pos + 1].text;
        return space == "target" || (space == "build" && pos + 3 < ts.size() &&
                                     (ts[pos + 3].text == "feature" ||
                                      ts[pos + 3].text == "profile" || ts[pos + 3].text == "test"));
    }
    // H5.4b: the condition stack of a variant or match arm (built-in directives -> E0122).
    std::vector<TargetPredicate> gated_part(const char* what) {
        const size_t start = peek().span.start;
        auto conditions = target_annotations();
        if (!builtins.empty() || !user_annotations.empty()) {
            builtins.clear();
            user_annotations.clear();
            s.fail("E0122", std::string("a ") + what + " takes conditions only",
                   Span{start, peek().span.start});
        }
        return conditions;
    }
    S stmt() {
        Guard guard(*this);
        if (at("{")) {
            return block();
        }
        if (at_condition()) {
            // H5.4 (spec 16 rule 5): conditions on a block statement; no `else` (D-H5.9).
            const size_t start = peek().span.start;
            auto conditions = target_annotations();
            if (!builtins.empty() || !user_annotations.empty() || !at("{")) {
                s.fail("E0122",
                       "conditions inside a function attach to block statements only: "
                       "`@target::os(\"windows\") { .. }`",
                       at("{") ? Span{start, peek().span.start} : peek().span);
            }
            auto inner = block();
            inner->span.start = start;
            condition_blocks.push_back(
                {std::move(conditions), inner.get(), nullptr, nullptr, start});
            return inner;
        }
        if (at("unsafe") && pos + 1 < ts.size() && ts[pos + 1].text == "{") {
            const auto start = take().span.start;
            auto inner = block();
            inner->unsafe_block = true;
            inner->span.start = start;
            return inner;
        }
        auto st = make_stmt();
        st->span.start = peek().span.start;
        // L5 (core-ergonomics.md section 5, D643): `name: while (...)` / `name: for (...)`.
        if (!type_remainder && peek().kind == Token::Word && !reserved_word(peek().text) &&
            pos + 1 < ts.size() && ts[pos + 1].text == ":") {
            const auto label = take();
            take();
            if (!at("while") && !at("for") &&
                !(at("const") && pos + 1 < ts.size() && ts[pos + 1].text == "for")) {
                s.fail("E0913", "a label must precede a 'while' or 'for' loop", label.span);
            }
            st->label = label.text;
        }
        if (at("match")) {
            st->expr = expr(1, true, true);
            if (tail_allowed && at("}")) {
                st->kind = Stmt::Expression; // D1107: a match as an `if` expression arm's value
                tail_found = true;
            } else if (st->expr->kind == Expr::Match) {
                st->kind = Stmt::Match;
                eat(";");
            } else {
                st->kind = Stmt::Expression;
                need(";");
            }
        } else if (eat("if")) {
            st->kind = Stmt::If;
            if (eat("let")) {
                if (!let_name_form()) {
                    return if_let_pattern(std::move(st));
                }
                st->kind = Stmt::IfLet;
                st->name = identifier().text;
                local_names.push_back(st->name);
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
            if (at("let")) {
                return while_let(std::move(st));
            }
            mark(need("("), SyntaxLayout::Control);
            st->condition = expr();
            need(")");
            st->body = block();
        } else if (eat("for")) {
            st->kind = Stmt::For;
            mark(need("("), SyntaxLayout::Control);
            if (for_in_pattern_follows()) {
                return range_for(std::move(st));
            }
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
        } else if (at("const") && pos + 1 < ts.size() && ts[pos + 1].text == "for") {
            take(); // const
            take(); // for
            st->kind = Stmt::ConstFor;
            auto info = std::make_shared<Stmt::ConstForInfo>();
            if (at("<")) {
                info->bounds = generic_params();
                for (const auto& p : info->bounds) {
                    if (p.const_type) {
                        s.fail("E0003", "`const` parameters are not allowed on `const for`",
                               p.span);
                    }
                    if (p.default_type) {
                        s.fail("E0003", "type defaults are not allowed on `const for`", p.span);
                    }
                }
            }
            mark(need("("), SyntaxLayout::Control);
            const auto var = identifier();
            info->var_name = var.text;
            info->var_span = var.span;
            if (!eat("in")) {
                s.fail("E0003", "expected 'in' in `const for` header", peek().span);
            }
            st->expr = expr();
            need(")");
            st->const_for = std::move(info);
            const auto saved_types = type_parameter_names;
            const auto saved_locals = local_names;
            struct RestoreConstFor {
                std::vector<std::string>& types;
                std::vector<std::string> saved_t;
                std::vector<std::string>& locals;
                std::vector<std::string> saved_l;
                ~RestoreConstFor() {
                    types = std::move(saved_t);
                    locals = std::move(saved_l);
                }
            } restore{type_parameter_names, saved_types, local_names, saved_locals};
            for (const auto& p : st->const_for->bounds) {
                type_parameter_names.push_back(p.name);
            }
            local_names.push_back(st->const_for->var_name);
            st->body = block();
        } else if (eat("discard")) {
            st->kind = Stmt::Discard;
            st->expr = expr();
            need(";");
        } else if (eat("defer")) {
            st->kind = Stmt::Defer;
            st->expr = expr();
            need(";");
        } else if (generator_body && at("yield")) {
            // R9 step 8 (D652): in a `gen fn` body a statement starting with `yield` yields.
            const auto word = take();
            st->kind = Stmt::Expression;
            st->expr = make_expr();
            st->expr->kind = Expr::Await;
            st->expr->yield_value = true;
            st->expr->span = word.span;
            st->expr->args.push_back(value_expr());
            st->expr->span.end = st->expr->args[0]->span.end;
            need(";");
        } else if (eat("return")) {
            st->kind = Stmt::Return;
            if (!at(";")) {
                st->expr = value_expr();
            }
            need(";");
        } else if (at("break") || at("continue")) {
            st->kind = take().text == "break" ? Stmt::Break : Stmt::Continue;
            if (!at(";")) {
                st->label = identifier().text;
            }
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
    std::vector<Module::EmbedSite> take_embeds() {
        return std::move(embeds);
    }
    std::vector<Module::ConditionBlock> take_condition_blocks() {
        return std::move(condition_blocks);
    }
    uint64_t type_scan_tokens() const {
        return scanned;
    }
    uint64_t statement_scan_tokens() const {
        return statement_scanned;
    }
    // P3.2: the literal flags finish_module reads (the Crux parser sends the same two).
    bool parsed_text_literals() const {
        return text_literals;
    }
    bool parsed_c_text_literals() const {
        return c_text_literals;
    }
    // P2 b4 slice 2: the tokens are one fn body `{..}` + End; parses it in the state the file
    // parse had there (parameters in scope, no type parameters). Null unless the body parsed
    // to the end and portably.
    S lazy_body(const Function& f) {
        local_names.clear();
        for (const auto& p : f.parameters) {
            local_names.push_back(p.name);
        }
        type_parameter_names.clear();
        generator_body = false;
        // The file parse recorded this body as portable when it left each flag alone or found it
        // already set by an earlier fn; this parser starts with every flag false, so seed them.
        range_value_used = inclusive_range_used = text_literals = c_text_literals = true;
        const auto mark = body_mark();
        auto body = block();
        if (peek().kind != Token::End || !body_unchanged(mark)) {
            return nullptr;
        }
        return body;
    }
    Module module() {
        Module m;
        // RF1.b (D1030): `@target::os("windows") module m;` gates the whole module.
        m.target_conditions = target_annotations();
        refuse_unattached();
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
                refuse_unattached();
                // h3-1a nit: a stacked declaration starts at its first `@`, built-in or target.
                const auto declaration_start = peek().span.start;
                auto conditions = target_annotations();
                if ((!builtins.empty() && !directive_attachable()) ||
                    (!user_annotations.empty() && !user_annotation_attachable())) {
                    refuse_unattached(); // E0801 before the declaration parses (h3-1a nit)
                }
                pending.start = declaration_start;
                pending.conditions = conditions;
                const bool public_import =
                    at("pub") && pos + 1 < ts.size() && ts[pos + 1].text == "import";
                if (public_import) {
                    eat("pub");
                }
                if (eat("import")) {
                    if (declarations_started) {
                        s.fail("E0003", "imports must precede other declarations",
                               {declaration_start, peek().span.start});
                    }
                    std::vector<ImportItem> items;
                    const bool grouped = import_tree({}, items);
                    auto end = need(";").span.end;
                    for (auto& item : items) {
                        import_aliases.insert(item.alias);
                        // D1104: a grouped item spans its own text (diagnostics, the editor
                        // index); a flat import keeps the whole declaration.
                        m.imports.push_back({std::move(item.path), std::move(item.alias),
                                             grouped ? item.span : Span{declaration_start, end},
                                             conditions, public_import});
                    }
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
                if (at("test") && pos + 1 < ts.size() && ts[pos + 1].kind == Token::Text &&
                    ts[pos + 1].text.front() == '"') {
                    m.functions.push_back(
                        test_declaration(m, declaration_start, std::move(conditions)));
                    continue;
                }
                if (at("bench") && pos + 1 < ts.size() && ts[pos + 1].kind == Token::Text &&
                    ts[pos + 1].text.front() == '"') {
                    m.functions.push_back(
                        bench_declaration(m, declaration_start, std::move(conditions)));
                    continue;
                }
                Function f;
                f.span = peek().span;
                f.span.start = declaration_start;
                f.target_conditions = std::move(conditions);
                StdOnlyNames std_only(m);
                f.public_symbol = visibility(&std_only.written, &std_only.package);
                f.package_only = std_only.package;
                pending.visible = f.public_symbol;
                if (at("inline") || at("noinline")) {
                    f.inline_hint = take().text;
                    if (!at("fn")) {
                        s.fail("E0003", "inline/noinline is a single function modifier",
                               peek().span);
                    }
                }
                // L-7 slice 3: `[pub] const fn f(..)` is a function evaluable at compile time.
                if (at("const") && pos + 1 < ts.size() && ts[pos + 1].text == "fn") {
                    take();
                    f.const_fn = true;
                } else if (eat("const")) {
                    auto name = identifier();
                    if (at(".")) {
                        // R4-11 (D1011): `const T.NAME: X = v;` = a conformance's associated
                        // constant, an ordinary constant named `T.NAME`.
                        take();
                        name.text += '.' + identifier().text;
                    }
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
                    // R5c.1 slice 3 (as `fn Owner<T>.m`): the formatter keeps written owner args
                    // (E0419 in the checker), so their tokens go through the layout as type args;
                    // skip_owner_args alone moves past them unrecorded and `crux fmt` dropped them.
                    auto owner_args_at = [&]() {
                        const size_t owner_start = pos;
                        auto args = skip_owner_args();
                        if (args && layout) {
                            pos = owner_start;
                            type_arguments();
                        }
                        return args;
                    };
                    auto owner_args = owner_args_at();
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
                        std::string written = name.text;
                        while (!owner_args && eat("::")) {
                            const auto part = identifier().text;
                            owner += '.' + part;
                            written += "::" + part;
                        }
                        if (!owner_args) {
                            owner_args = owner_args_at();
                        }
                        definition.owner = Type{owner};
                        const size_t tail_start = pos;
                        auto tail = receiver_tail();
                        record_owner_args(m, owner_args, "type", written, tail_start);
                        definition.interface = std::move(tail.qualifier);
                        definition.name = tail.name.text;
                        need("=");
                        // RF2.d.6 (F-045): `type W.T = B.T;` forwards a generic owner's
                        // param's associated type (the owner's params, like a method's).
                        type_parameter_names.clear();
                        if (const auto* names = owner.find('.') == std::string::npos
                                                    ? owner_params(owner)
                                                    : nullptr) {
                            type_parameter_names = *names;
                        }
                        definition.type = type();
                        type_parameter_names.clear();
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
                // R4-13 (D948): `ref enum` / `linear enum` / `linear ref enum` (`ref` and
                // `linear` are plain words elsewhere).
                const bool linear_enum = at("linear") && pos + 1 < ts.size() &&
                                         (ts[pos + 1].text == "enum" ||
                                          (ts[pos + 1].text == "ref" && pos + 2 < ts.size() &&
                                           ts[pos + 2].text == "enum"));
                if (linear_enum) {
                    take();
                }
                const bool ref_enum =
                    at("ref") && pos + 1 < ts.size() && ts[pos + 1].text == "enum";
                if (ref_enum) {
                    take();
                }
                if (eat("enum")) {
                    Enumeration enumeration;
                    enumeration.ref_enum = ref_enum;
                    enumeration.linear = linear_enum;
                    enumeration.span.start = f.span.start;
                    const auto enumeration_name = identifier();
                    enumeration.name = enumeration_name.text;
                    expect(Pending::Kind::Enumeration, enumeration.name);
                    enumeration.module_name = m.name;
                    enumeration.public_symbol = f.public_symbol;
                    enumeration.target_conditions = std::move(f.target_conditions);
                    attach_user_annotations(enumeration.user_annotations);
                    enumeration.generics = generic_params();
                    if (eat(":")) {
                        const size_t repr_start = peek().span.start;
                        enumeration.repr_type = type();
                        enumeration.repr_span = {repr_start, ts[pos - 1].span.end};
                    }
                    if (eat("impl")) {
                        conformance_list(m, Type{enumeration.name}, enumeration_name.span, false,
                                         enumeration.target_conditions, m.enumerations.size(),
                                         true);
                    }
                    mark(need("{"), SyntaxLayout::Enum);
                    while (!at("}") && peek().kind != Token::End) {
                        // H5.4b: `@build::feature("d3d12") d3d12 { .. },` gates one variant;
                        // UA.1: user annotations may attach to variants too.
                        std::vector<TargetPredicate> variant_conditions;
                        std::vector<UserAnnotation> variant_users;
                        const size_t variant_start = peek().span.start;
                        if (at("@")) {
                            variant_conditions = target_annotations();
                            if (!builtins.empty()) {
                                refuse_unattached();
                            }
                            attach_user_annotations(variant_users);
                        }
                        auto name = identifier();
                        Variant variant{name.text, name.span, {}};
                        if (!variant_conditions.empty() || !variant_users.empty()) {
                            variant.span.start = variant_start;
                            variant.target_conditions = std::move(variant_conditions);
                            variant.user_annotations = std::move(variant_users);
                        }
                        if (at("wraps")) {
                            // R4b b3 (spec 8): contextual `name wraps E` = one field `cause: E`.
                            auto keyword = need("wraps");
                            auto cause = type();
                            variant.fields.push_back({"cause", cause, keyword.span, true});
                            variant.wraps = true;
                        } else if (eat("{")) {
                            mark_previous(SyntaxLayout::List);
                            if (!at("}")) {
                                do {
                                    auto field_users = variant_field_annotations();
                                    bool visible = visibility();
                                    auto field = identifier();
                                    need(":");
                                    auto field_type = type();
                                    variant.fields.push_back(
                                        {field.text, field_type, field.span, visible});
                                    variant.fields.back().user_annotations = std::move(field_users);
                                } while (eat(",") && !at("}"));
                            }
                            variant.span.end = need("}").span.end;
                        } else if (eat("=")) {
                            {
                                AstArenaPauseGuard pause;
                                variant.discriminant = to_shared_expr(expr());
                            }
                            variant.span.end = variant.discriminant->span.end;
                            if (at("wraps") || at("{")) {
                                s.fail("E0003",
                                       "a variant with a discriminant cannot have payload fields",
                                       peek().span);
                            }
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
                if (eat("distinct")) {
                    // H3.1c (spec section 5, section 20 `distinct`): `[pub] distinct D: T;` = a
                    // record of one hidden field `repr: T` the checker / lowering treat as T.
                    Structure structure;
                    structure.distinct = true;
                    structure.span.start = f.span.start;
                    const auto distinct_name = identifier();
                    structure.name = distinct_name.text;
                    expect(Pending::Kind::Structure, structure.name);
                    structure.module_name = m.name;
                    structure.public_symbol = f.public_symbol;
                    structure.target_conditions = std::move(f.target_conditions);
                    attach_builtins(structure.annotations, 0); // no directive attaches (E0801)
                    need(":");
                    const auto repr_start = peek().span.start;
                    auto repr = type();
                    const auto end = need(";");
                    structure.fields.push_back({"repr", repr, {repr_start, end.span.start}, false});
                    structure.span.end = end.span.end;
                    m.structures.push_back(std::move(structure));
                    continue;
                }
                // R6a.7 slice 3 (spec 14): `c enum E[: T] [impl I] { a = 1, .. }` = an open
                // distinct E: T (D-C240: T = c_int unless spelled); `c opaque N;` = an
                // incomplete C type (pointer use only).
                const bool c_enum = at("c") && pos + 1 < ts.size() && ts[pos + 1].text == "enum";
                const bool c_opaque =
                    at("c") && pos + 1 < ts.size() && ts[pos + 1].text == "opaque";
                if (c_enum || c_opaque) {
                    take();
                    take();
                    Structure structure;
                    structure.distinct = c_enum;
                    structure.c_enum = c_enum;
                    structure.c_opaque = c_opaque;
                    structure.span.start = f.span.start;
                    const auto declared = identifier();
                    structure.name = declared.text;
                    expect(Pending::Kind::Structure, structure.name);
                    structure.module_name = m.name;
                    structure.public_symbol = f.public_symbol;
                    structure.target_conditions = std::move(f.target_conditions);
                    attach_builtins(structure.annotations, 0); // no directive attaches (E0801)
                    if (c_opaque) {
                        structure.span.end = need(";").span.end;
                        m.structures.push_back(std::move(structure));
                        continue;
                    }
                    Span repr_span = declared.span;
                    Type repr{"c_int"};
                    if (eat(":")) {
                        const auto repr_start = peek().span.start;
                        repr = type();
                        repr_span = {repr_start, ts[pos - 1].span.end};
                    }
                    structure.fields.push_back({"repr", repr, repr_span, false});
                    if (eat("impl")) {
                        conformance_list(m, Type{structure.name}, declared.span, false,
                                         structure.target_conditions, m.structures.size());
                    }
                    mark(need("{"), SyntaxLayout::Enum);
                    while (!at("}") && peek().kind != Token::End) {
                        const auto member = identifier();
                        need("=");
                        std::string value;
                        if (at("-")) {
                            mark(take(), SyntaxLayout::Prefix);
                            value = "-";
                        }
                        const auto number = take();
                        if (number.kind != Token::Number) {
                            s.fail("E0003", "a c enum constant takes an integer literal",
                                   number.span);
                        }
                        value += number.text;
                        structure.c_enum_members.push_back(
                            {member.text, value, {member.span.start, number.span.end}});
                        if (!eat(",")) {
                            break;
                        }
                    }
                    structure.span.end = need("}").span.end;
                    m.structures.push_back(std::move(structure));
                    continue;
                }
                // L-7 slice 1 (spec 13): `reflect struct` / `reflect c struct`.
                const bool reflect_struct = at("reflect") && pos + 1 < ts.size() &&
                                            (ts[pos + 1].text == "struct" ||
                                             (ts[pos + 1].text == "c" && pos + 2 < ts.size() &&
                                              ts[pos + 2].text == "struct"));
                if (reflect_struct) {
                    take();
                }
                // H3.1b2 (D-C57): `c struct` = a struct with target C layout; H3.1b3: `c union`
                // = the same record with every member at offset 0.
                const bool c_struct =
                    at("c") && pos + 1 < ts.size() && ts[pos + 1].text == "struct";
                const bool c_union = at("c") && pos + 1 < ts.size() && ts[pos + 1].text == "union";
                // R4b b6 (D113): `ref struct` = a struct that may hold borrows (`ref` is a plain
                // word elsewhere).
                // DF.4a (spec 9 Linear): `linear struct` / `linear ref struct` (`linear` is a
                // plain word elsewhere).
                const bool linear_struct = at("linear") && pos + 1 < ts.size() &&
                                           (ts[pos + 1].text == "struct" ||
                                            (ts[pos + 1].text == "ref" && pos + 2 < ts.size() &&
                                             ts[pos + 2].text == "struct"));
                if (linear_struct) {
                    take();
                }
                const bool ref_struct =
                    at("ref") && pos + 1 < ts.size() && ts[pos + 1].text == "struct";
                if (c_struct || c_union || ref_struct) {
                    take();
                }
                if (c_union) {
                    take(); // `union` is a plain word outside `c union`
                }
                if (c_union || eat("struct")) {
                    Structure structure;
                    structure.c_layout = c_struct || c_union;
                    structure.c_union = c_union;
                    structure.reflect = reflect_struct;
                    structure.ref_struct = ref_struct;
                    structure.linear = linear_struct;
                    structure.span.start = f.span.start;
                    const auto structure_name = identifier();
                    structure.name = structure_name.text;
                    expect(Pending::Kind::Structure, structure.name);
                    structure.module_name = m.name;
                    structure.public_symbol = f.public_symbol;
                    structure.target_conditions = std::move(f.target_conditions);
                    attach_builtins(structure.annotations, c_union    ? annotations::CUnion
                                                           : c_struct ? annotations::CStruct
                                                                      : annotations::Struct);
                    if (c_union) {
                        refuse_unattached();
                    } else {
                        attach_user_annotations(structure.user_annotations);
                    }
                    structure.generics = generic_params();
                    if (reflect_struct && !structure.generics.empty()) {
                        s.fail("E0901", "reflect of a generic struct is not implemented",
                               structure_name.span);
                    }
                    if (at(":")) {
                        // IS1 A2 (D706, D712): the legacy-list code is retired; `:` after a
                        // type name is only a c enum representation.
                        s.fail("E0003",
                               "legacy conformance list (`struct T: I`); write `struct T impl I`",
                               peek().span);
                    }
                    if (eat("impl")) {
                        conformance_list(m, Type{structure.name}, structure_name.span, false,
                                         structure.target_conditions, m.structures.size());
                    }
                    mark(need("{"), SyntaxLayout::Members);
                    // RF2.d.2 (F-030): field types may project the struct's params (`B.Device`).
                    type_parameter_names.clear();
                    for (const auto& g : structure.generics) {
                        type_parameter_names.push_back(g.name);
                    }
                    const bool gpu_record =
                        std::any_of(structure.annotations.begin(), structure.annotations.end(),
                                    [](const BuiltinAnnotation& a) {
                                        return a.space == "layout" && a.name == "gpu";
                                    });
                    while (!at("}") && peek().kind != Token::End) {
                        std::vector<UserAnnotation> field_users;
                        auto field_annotations = field_builtins(gpu_record, c_struct && !c_union,
                                                                !c_union, &field_users);
                        bool package = false;
                        bool visible = visibility(nullptr, &package);
                        auto name = identifier();
                        need(":");
                        auto field_type = type();
                        E default_value;
                        if (at("=")) { // RF1.a: `name: T = const_expr;` (spec section 9)
                            if (!structure.generics.empty()) {
                                s.fail("E0901",
                                       "field defaults on a generic struct are not supported yet",
                                       peek().span);
                            }
                            take();
                            default_value = expr();
                        }
                        auto end = need(";");
                        structure.fields.push_back(
                            {name.text, field_type, {name.span.start, end.span.end}, visible});
                        structure.fields.back().package_only = package;
                        structure.fields.back().annotations = std::move(field_annotations);
                        structure.fields.back().user_annotations = std::move(field_users);
                        if (default_value) {
                            structure.fields.back().has_default = true;
                            const Span at = default_value->span;
                            m.constants.push_back({default_constant_name(structure.name, name.text),
                                                   {},
                                                   field_type,
                                                   std::move(default_value),
                                                   at,
                                                   false});
                            m.constants.back().target_conditions = structure.target_conditions;
                        }
                    }
                    type_parameter_names.clear();
                    structure.span.end = need("}").span.end;
                    m.structures.push_back(std::move(structure));
                    continue;
                }
                // R5.7b (D840): `unsafe interface I` (implementing it is the unsafe act).
                const bool unsafe_interface =
                    at("unsafe") && pos + 1 < ts.size() && ts[pos + 1].text == "interface";
                if (unsafe_interface) {
                    take();
                }
                if (eat("interface")) {
                    Interface interface;
                    interface.unsafe_interface = unsafe_interface;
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
                                const size_t head = ts[pos - 1].span.start;
                                interface.types.push_back(associated_type(false));
                                interface.types.back().head = head;
                                continue;
                            }
                            // R4-11 (D1011): `const NAME: T;` (each conformance gives it).
                            if (eat("const")) {
                                AssociatedConst c;
                                c.head = ts[pos - 1].span.start;
                                auto name = identifier();
                                c.name = name.text;
                                c.span = name.span;
                                need(":");
                                c.type = type();
                                if (at("=")) {
                                    s.fail("E0901",
                                           "a default value for an interface constant is not "
                                           "supported; each conformance writes `const T." +
                                               c.name + ": .. = ..;`",
                                           peek().span);
                                }
                                c.span.end = need(";").span.end;
                                interface.constants.push_back(std::move(c));
                                continue;
                            }
                            // DF.3b (D124): `ref type X;` lets a conformance's X borrow.
                            if (at("ref") && pos + 1 < ts.size() && ts[pos + 1].text == "type") {
                                const size_t head = ts[pos].span.start;
                                take();
                                take();
                                interface.types.push_back(associated_type(false));
                                interface.types.back().ref = true;
                                interface.types.back().head = head;
                                continue;
                            }
                            Function requirement;
                            requirement.span = peek().span;
                            requirement.unsafe_function = eat("unsafe");
                            need("fn");
                            auto name = identifier();
                            requirement.name = name.text;
                            signature(requirement);
                            if (!requirement.parameters.empty() &&
                                requirement.parameters.back().params) {
                                s.fail("E0901",
                                       "a `params` interface requirement is not supported yet",
                                       requirement.parameters.back().span);
                            }
                            if (requirement.receiver_view_written) {
                                s.fail("E0901",
                                       "interface requirements cannot declare a receiver view",
                                       requirement.receiver_view_span);
                            }
                            if (at("{")) {
                                requirement.body = block();
                                requirement.has_default_body = true;
                                requirement.span.end = requirement.body->span.end;
                            } else {
                                requirement.span.end = need(";").span.end;
                            }
                            // A requirement's `<T>` scopes its own signature/body, keeping
                            // interface generics.
                            type_parameter_names.clear();
                            for (const auto& g : interface.generics) {
                                type_parameter_names.push_back(g.name);
                            }
                            interface.requirements.push_back(std::move(requirement));
                        } catch (const Stop&) {
                            // c2 slice 4: a failed member resyncs to the next one; the
                            // interface stays poisoned so impls and uses of it stay quiet.
                            type_parameter_names.clear();
                            for (const auto& g : interface.generics) {
                                type_parameter_names.push_back(g.name);
                            }
                            recover_member(open, member_start);
                            interface.poisoned = interface.placeholder = true;
                        }
                    }
                    type_parameter_names.clear();
                    // An interface cut off by the end of input stays by name, poisoned (D227).
                    if (!at("}")) {
                        interface.poisoned = interface.placeholder = true;
                    }
                    m.interfaces.push_back(std::move(interface));
                    m.interfaces.back().span.end = need("}").span.end;
                    continue;
                }
                bool c_storage = false; // R6a.7 slice 4: `extern C let / var`
                if ((at("extern") || at("export")) && pos + 1 < ts.size() &&
                    ts[pos + 1].kind == Token::Word) {
                    // R6a.1 (spec 14): `extern C fn f(..): R;` / `export C [unsafe] fn f(..) {..}`.
                    // H6.1: `extern <abi> fn` / `export <abi> fn`, any ABI name (spec 15).
                    const auto keyword = take();
                    const auto abi_token = take();
                    f.abi = abi_word(keyword.text, abi_token);
                    c_storage = keyword.text == "extern" && (at("let") || at("var"));
                    if (c_storage && f.abi != Abi::C) {
                        s.fail("E0610",
                               "C storage takes no calling convention: write `extern C " +
                                   peek().text + "`",
                               abi_token.span);
                    }
                    if (!c_storage && !at("fn") &&
                        !(at("unsafe") && pos + 1 < ts.size() && ts[pos + 1].text == "fn")) {
                        s.fail("E0610",
                               "`" + keyword.text + ' ' + abi_token.text + ' ' + peek().text +
                                   "` is not implemented; only C functions and `extern C let / "
                                   "var` are",
                               peek().span);
                    }
                    f.c_abi =
                        keyword.text == "extern" ? Function::CAbi::Extern : Function::CAbi::Export;
                    // Spec 14: an imported call needs an unsafe block, scalars included.
                    f.unsafe_function = f.c_abi == Function::CAbi::Extern;
                    if (!c_storage) {
                        attach_builtins(f.annotations, annotations::CFunction); // R6a.8
                        attach_user_annotations(f.user_annotations);
                    }
                }
                if (!at("fn")) {
                    // R8.5 (spec 12 rule 8): `[pub] thread_local static NAME: T = init;`, one
                    // copy per thread (T need not be Share; no cleanup, E0862).
                    bool per_thread = false;
                    if (at("thread_local") && pos + 1 < ts.size() && ts[pos + 1].text == "static" &&
                        !c_storage) {
                        take();
                        per_thread = true;
                    }
                    if (at("static") && !c_storage) {
                        // H4.3 (spec 12 rule 8): `[pub] static NAME: T = init;`, one global the
                        // program shares; T Share + constant init are checked (E0862).
                        GlobalDeclaration global;
                        global.span.start = declaration_start;
                        take();
                        global.is_static = true;
                        global.per_thread = per_thread;
                        global.public_symbol = f.public_symbol;
                        global.target_conditions = std::move(f.target_conditions);
                        attach_builtins(global.annotations, annotations::Static);
                        for (const auto& a : global.annotations) {
                            if (a.space == "link") {
                                s.fail("E0901",
                                       "@link:: directives on a static are not implemented (H6.2)",
                                       a.span);
                            }
                        }
                        global.name = identifier().text;
                        need(":");
                        global.annotation = type();
                        need("=");
                        global.initializer = expr();
                        global.span.end = need(";").span.end;
                        m.globals.push_back(std::move(global));
                        continue;
                    }
                    if (at("var") || at("let")) {
                        GlobalDeclaration global;
                        global.span.start = declaration_start;
                        global.mutable_binding = take().text == "var";
                        global.public_symbol = f.public_symbol;
                        global.target_conditions = std::move(f.target_conditions);
                        attach_builtins(global.annotations, annotations::Static);
                        for (const auto& a : global.annotations) {
                            if (a.space == "layout" && a.name == "align") {
                                // H4.3: only a `static` has storage to align.
                                s.fail("E0801",
                                       "'@layout::align' attaches to a `static`, not a module "
                                       "let / var",
                                       a.span);
                            }
                            if (!c_storage && a.space == "link" && a.name == "name") {
                                // Spec 15: `@link::name` only on `export` / `extern` items.
                                s.fail("E0801",
                                       "@link::name attaches to extern / export C fn, extern C "
                                       "let / var",
                                       a.span);
                            }
                        }
                        global.name = identifier().text;
                        if (eat(":")) {
                            global.annotation = type();
                        }
                        global.c_extern = c_storage;
                        if (c_storage) {
                            // Spec 14: an imported declaration names its C type and has no
                            // initializer (the storage is defined by the C side).
                            if (!global.annotation) {
                                s.fail("E0603",
                                       "an `extern C " +
                                           std::string(global.mutable_binding ? "var" : "let") +
                                           "` needs its C type: `name: T;`",
                                       peek().span);
                            }
                            if (at("=")) {
                                s.fail("E0603",
                                       "an imported C global has no initializer; the C side "
                                       "defines it",
                                       peek().span);
                            }
                            global.span.end = need(";").span.end;
                            m.globals.push_back(std::move(global));
                            continue;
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
                    // H4.1b (D-H4.2): `Name<T: B, ..>` = a bounded head (marker conditions);
                    // the checker refuses it on any interface but Share / Transfer.
                    std::vector<GenericParam> bounded;
                    Type target;
                    if (bounded_statement_head()) {
                        target = Type{path()};
                        bounded = generic_params();
                    } else {
                        target = type();
                    }
                    const Span target_span{start.start, ts[pos - 1].span.end};
                    if (!eat("impl")) {
                        s.fail("E0003", "expected function or constant declaration", start);
                    }
                    if (f.public_symbol) {
                        s.fail("E0003", "a conformance statement has no 'pub'", f.span);
                    }
                    const size_t first = m.conformances.size();
                    conformance_list(m, target, target_span, true, f.target_conditions);
                    for (size_t k = first; k < m.conformances.size(); ++k) {
                        m.conformances[k].statement_generics = bounded;
                    }
                    need(";");
                    continue;
                }
                bool written_unsafe = false;
                if (at("unsafe") && pos + 1 < ts.size() && ts[pos + 1].text == "fn") {
                    take();
                    f.unsafe_function = true;
                    written_unsafe = true;
                }
                if (at("async") && pos + 1 < ts.size() && ts[pos + 1].text == "fn") {
                    take();
                    f.async_function = true;
                } else if (at("gen") && pos + 1 < ts.size() && ts[pos + 1].text == "fn") {
                    // R9 step 8 (D652): `gen` is a word only before `fn`.
                    take();
                    f.async_function = true;
                    f.generator = true;
                }
                if (!at("fn")) {
                    // SA.11 (D-C305): Rust's `impl I for T` / `unsafe impl` is no item: the plain
                    // E0003 plus the AX note naming the Crux conformance form.
                    if (at("impl") ||
                        (at("unsafe") && pos + 1 < ts.size() && ts[pos + 1].text == "impl")) {
                        fail_note("E0003", "expected function or constant declaration", peek().span,
                                  "a conformance is declared on the type: `struct T impl I { .. }` "
                                  "(or the statement `T impl I;`, `impl unsafe I` for an unsafe "
                                  "interface) with each method at module scope as `fn T.m`");
                    }
                    static const std::set<std::string> later = {
                        "enum",    "drop",   "c",        "extern", "export", "unsafe",
                        "reflect", "inline", "noinline", "var",    "let"};
                    if (later.contains(peek().text)) {
                        s.fail("E0901",
                               "declaration feature '" + peek().text + "' is not implemented",
                               peek().span);
                    }
                    s.fail("E0003", "expected function or constant declaration", peek().span);
                }
                if (f.c_abi == Function::CAbi::None) {
                    // SA.6 slice 3 (D-C296): `@runtime::builtin` on a plain fn.
                    attach_builtins(f.annotations, annotations::Function);
                    if (!f.destructor_target.empty()) {
                        refuse_unattached();
                    } else {
                        attach_user_annotations(f.user_annotations);
                    }
                    f.builtin = std::ranges::any_of(f.annotations, [](const auto& a) {
                        return a.space == "runtime" && a.name == "builtin";
                    });
                    for (const auto& a : f.annotations) {
                        if (a.space == "codegen" && a.name == "target_feature" && a.text) {
                            f.target_features.push_back(*a.text);
                            f.target_features.insert(f.target_features.end(), a.more_texts.begin(),
                                                     a.more_texts.end());
                        }
                    }
                }
                need("fn");
                size_t definition_qualifiers = 0;
                f.name = path(&definition_qualifiers);
                const size_t owner_start = pos;
                auto owner_args = skip_owner_args();
                std::vector<std::string> respell;
                if (owner_args && !layout && bare_owner_params(owner_start, respell)) {
                    // RF2.d.3 (D1071): `fn List<T>.clear` on `struct List<linear T>` narrows
                    // the member to non-linear T; the checker keeps E0419 for any other owner.
                    const size_t after = pos;
                    pos = owner_start;
                    f.owner_bounds_span = peek().span;
                    f.owner_bounds = generic_params();
                    pos = after;
                } else if (owner_args && bounded_owner_args(owner_start)) {
                    // R5c.1 (D-R5c.11): `fn Slice<T: ops::Eq>.contains` re-spells the owner's
                    // params to add bounds; the checker matches them against the owner.
                    pos = owner_start;
                    f.owner_bounds_span = peek().span;
                    f.owner_bounds = generic_params();
                    owner_args.reset();
                } else if (owner_args && layout) {
                    // R5c.1 slice 3: the formatter keeps a plain `fn Owner<T>.m` (E0419 in the
                    // checker) as written, so its tokens go through the layout as type args
                    // (fmt-cx `type_arguments`).
                    pos = owner_start;
                    type_arguments();
                }
                if (at(".")) {
                    // IS1 A1: `fn q::Sq.m` (module-qualified receiver) and
                    // `fn Vec3.Mul<f32>.mul` (interface qualifier) keep their paths.
                    const size_t tail_start = pos;
                    auto tail = receiver_tail();
                    record_owner_args(m, owner_args, "fn", f.name, tail_start);
                    if (owner_args && !respell.empty()) {
                        m.explicit_owner_args.back().respell = std::move(respell);
                    }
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
                local_names.clear();
                for (const auto& p : f.parameters) {
                    local_names.push_back(p.name);
                }
                if (f.c_abi == Function::CAbi::Extern && (at("{") || at("=>"))) {
                    // H6.1 (spec 15): the body form `extern <abi> fn f(..) {..}` is a local Crux
                    // fn with a foreign convention (a callback / thunk), safe to call unless
                    // written `unsafe`.
                    f.c_abi = Function::CAbi::Local;
                    f.unsafe_function = written_unsafe;
                }
                if (f.c_abi == Function::CAbi::Extern || f.builtin) {
                    // No body: the symbol comes from another object / library (or the compiler,
                    // `@runtime::builtin`). An empty block keeps passes that walk bodies
                    // uniform; checker + lowering skip it.
                    if (at("{") || at("=>")) {
                        s.fail("E0603", "a `@runtime::builtin` fn has no body; end it with ';'",
                               peek().span);
                    }
                    auto end = need(";");
                    auto empty = make_stmt();
                    empty->kind = Stmt::Block;
                    empty->span = end.span;
                    f.body = std::move(empty);
                    type_parameter_names.clear();
                    f.span.end = end.span.end;
                    m.functions.push_back(std::move(f));
                    continue;
                }
                const size_t resyncs_before = resyncs;
                generator_body = f.generator;
                try {
                    if (at_lazy_body() && portable_signature(f)) {
                        // P2 b4 slice 2: a body the lexer skipped (lex_skipping).
                        const auto skipped = take();
                        auto empty = make_stmt();
                        empty->kind = Stmt::Block;
                        empty->span = skipped.span;
                        f.body = std::move(empty);
                        f.lazy_body = skipped.span;
                        f.body_portable = true;
                    } else if (at("=>")) {
                        f.body = expression_body(f);
                    } else {
                        const auto mark = body_mark();
                        f.body = block();
                        f.body_portable = portable_signature(f) && body_unchanged(mark);
                    }
                } catch (const Stop&) {
                    generator_body = false;
                    type_parameter_names.clear();
                    if (f.destructor_target.empty()) {
                        partial = std::move(f);
                    }
                    throw;
                }
                generator_body = false;
                type_parameter_names.clear();
                f.partial_body = resyncs != resyncs_before;
                f.span.end = f.body->span.end;
                m.functions.push_back(std::move(f));
            } catch (const Stop&) {
                recover(origin, true);
                keep_failed(m);
            }
        }
        refuse_unattached();
        // R4d d3 slice 4: literal order (`$closure<N>`), so an enclosing closure's body checks
        // (and rewrites the nested literal) before the nested one, which finishes parsing first.
        std::ranges::stable_sort(closures, {}, [](const Function& f) {
            return std::stoul(f.name.substr(std::string_view("$closure").size()));
        });
        for (auto& closure : closures) {
            m.functions.push_back(std::move(closure));
        }
        closures.clear();
        if (range_value_used) {
            m.imports.push_back({"std.ops.Range", "$Range", {}, {}, false});
        }
        if (inclusive_range_used) {
            m.imports.push_back({"std.ops.RangeInclusive", "$RangeInclusive", {}, {}, false});
        }
        return m;
    }
    // L3 (D637, D640): `test "name" [panics Pxxxx] { body }` at module scope. The name is one
    // plain string literal without control characters (the runner lists names one per line,
    // D-C226); the expected panic code is `P` + four digits.
    Function test_declaration(const Module& m, size_t start,
                              std::vector<TargetPredicate> conditions) {
        Function f;
        f.test = true;
        f.span = {start, start};
        f.target_conditions = std::move(conditions);
        attach_builtins(f.annotations, annotations::Test);
        for (const auto& a : f.annotations) {
            if (a.space == "test" && a.name == "serial") {
                f.test_serial = true;
            } else if (a.space == "test" && a.name == "tag" && a.text) {
                f.test_tags.push_back(*a.text);
                f.test_tags.insert(f.test_tags.end(), a.more_texts.begin(), a.more_texts.end());
            }
        }
        take(); // `test`
        const auto literal = take();
        f.test_name = decode_text(s, literal);
        if (f.test_name.empty() || std::ranges::any_of(f.test_name, [](char c) {
                return static_cast<unsigned char>(c) < 0x20 || c == 0x7f;
            })) {
            s.fail("E0880", "a test name is a non-empty string without control characters",
                   literal.span);
        }
        if (eat("panics")) {
            const auto code = take();
            const bool valid = code.kind == Token::Word && code.text.size() == 5 &&
                               code.text[0] == 'P' &&
                               std::all_of(code.text.begin() + 1, code.text.end(),
                                           [](char c) { return c >= '0' && c <= '9'; });
            if (!valid) {
                s.fail("E0880", "expected a panic code such as P0001 after 'panics'", code.span);
            }
            f.test_panics = code.text;
        }
        size_t tests = 0;
        for (const auto& other : m.functions) {
            tests += other.test ? 1 : 0;
            if (other.test && other.test_name == f.test_name) {
                s.fail("E0880", "duplicate test name '" + f.test_name + "' in this module",
                       literal.span);
            }
        }
        f.name = "$test" + std::to_string(tests);
        const size_t resyncs_before = resyncs;
        f.body = block();
        f.partial_body = resyncs != resyncs_before;
        f.span.end = f.body->span.end;
        return f;
    }
    // VG (G1b): `bench "name" (b: &mut test::Bencher) { body }` at module scope.
    Function bench_declaration(const Module& m, size_t start,
                               std::vector<TargetPredicate> conditions) {
        Function f;
        f.bench = true;
        f.span = {start, start};
        f.target_conditions = std::move(conditions);
        take(); // `bench`
        const auto literal = take();
        f.test_name = decode_text(s, literal);
        if (f.test_name.empty() || std::ranges::any_of(f.test_name, [](char c) {
                return static_cast<unsigned char>(c) < 0x20 || c == 0x7f;
            })) {
            s.fail("E0880", "a bench name is a non-empty string without control characters",
                   literal.span);
        }
        size_t benches = 0;
        for (const auto& other : m.functions) {
            benches += other.bench ? 1 : 0;
            if (other.bench && other.test_name == f.test_name) {
                s.fail("E0880", "duplicate bench name '" + f.test_name + "' in this module",
                       literal.span);
            }
        }
        f.name = "$bench" + std::to_string(benches);
        signature(f);
        if (!f.generics.empty() || f.parameters.size() != 1 || f.result.form != Type::Named ||
            f.result.name != "void") {
            s.fail("E0880",
                   "a bench takes one parameter `(b: &mut test::Bencher)` and returns void",
                   literal.span);
        }
        const auto saved_locals = local_names;
        local_names.push_back(f.parameters[0].name);
        const size_t resyncs_before = resyncs;
        try {
            f.body = block();
        } catch (...) {
            local_names = saved_locals;
            type_parameter_names.clear();
            throw;
        }
        local_names = saved_locals;
        type_parameter_names.clear();
        f.partial_body = resyncs != resyncs_before;
        f.span.end = f.body->span.end;
        return f;
    }
    // `<generics>(params): R fails E from p` after a function name.
    // R4b b2 (spec 4): `=> expr;` means exactly `{ return expr; }`, or `{ expr; }` for a plain
    // void (or `never`) result; a `fails` fn returns its Result (`=> ok(v)`, `=> call()`).
    // R4d d2 (spec 11 Closures, stage 1): `fn(a: A): R { .. }` / `fn(a: A): R => e` lifts to a
    // private module fn `$closure<N>`; the expression is a Name of it (a named fn value, so it
    // coerces to `fn(A): R`). Names of enclosing params / locals are recorded for the checker's
    // capture error (captures are d3).
    E closure_literal(const Token& t) {
        // R4d d4 (D751): `fn [move a, move b](..)` moves (copies, when copyable) each named
        // enclosing binding into the closure's env; only `move` entries exist (spec 11).
        std::vector<std::string> moves;
        if (eat("[")) {
            while (!at("]")) {
                if (!eat("move")) {
                    s.fail("E0003",
                           "a closure capture list holds only 'move name' entries (other "
                           "captures borrow implicitly)",
                           peek().span);
                }
                const auto name = identifier();
                if (std::ranges::find(local_names, name.text) == local_names.end()) {
                    s.fail("E0100",
                           "closure capture '" + name.text +
                               "' names no enclosing parameter or local",
                           name.span);
                }
                if (std::ranges::find(moves, name.text) != moves.end()) {
                    s.fail("E0003", "closure captures '" + name.text + "' twice", name.span);
                }
                moves.push_back(name.text);
                if (!eat(",")) {
                    break;
                }
            }
            need("]");
        }
        if (!at("(") && !at("<")) {
            s.fail("E0003", "expected '(' after 'fn' in a closure literal", peek().span);
        }
        Function f;
        f.closure_moves = std::move(moves);
        f.name = "$closure" + std::to_string(closure_count++);
        f.span = t.span;
        f.closure = true;
        f.closure_outer = local_names;
        auto saved_types = type_parameter_names;
        const auto saved_locals = local_names;
        auto outer_generics = enclosing_generics;
        const size_t first_token = pos;
        signature(f);
        if (!f.generics.empty()) {
            s.fail("E0003", "a closure cannot declare type parameters; use a named fn", t.span);
        }
        if (!f.parameters.empty() && f.parameters.back().params) {
            s.fail("E0124", "a closure cannot take a `params` parameter; use a named fn",
                   f.parameters.back().span);
        }
        type_parameter_names = std::move(saved_types);
        enclosing_generics = outer_generics;
        for (const auto& p : f.parameters) {
            // A capture the parameter shadows would be silently dropped by the checker scan.
            if (std::ranges::find(f.closure_moves, p.name) != f.closure_moves.end()) {
                s.fail("E0100", "closure capture '" + p.name + "' is shadowed by a parameter",
                       p.span);
            }
            local_names.push_back(p.name);
        }
        if (at("=>")) {
            f.body = expression_body(f, true);
        } else if (at("{")) {
            f.body = block();
        } else {
            s.fail("E0003", "expected a closure body: '{ .. }' or '=> expression'", peek().span);
        }
        local_names = saved_locals;
        // d3 slice 7 (D755): a literal naming an enclosing type parameter (`fn(y: T): T`) is
        // generic over all of them; the checker makes a capturing one generic too.
        for (size_t i = first_token; i < pos && f.generics.empty(); ++i) {
            if (ts[i].kind == Token::Word &&
                std::ranges::any_of(outer_generics,
                                    [&](const GenericParam& g) { return g.name == ts[i].text; })) {
                f.generics = outer_generics;
            }
        }
        f.span.end = f.body->span.end;
        auto name = make_expr();
        name->kind = Expr::Name;
        name->text = f.name;
        name->span = f.span;
        closures.push_back(std::move(f));
        return name;
    }
    S expression_body(Function& f, bool closure = false) {
        auto arrow = need("=>");
        if (at("{")) {
            s.fail("E0003", "an expression body cannot be a block; use a block body without '=>'",
                   peek().span);
        }
        auto statement = make_stmt();
        statement->span.start = peek().span.start;
        const bool plain_void = f.result.form == Type::Named && !f.result.args &&
                                (f.result.name == "void" || f.result.name == "never");
        statement->kind = plain_void ? Stmt::Expression : Stmt::Return;
        statement->expr = expr();
        // A closure's `=> e` ends with the expression (the enclosing statement owns the `;`).
        const auto end = closure ? statement->expr->span.end : need(";").span.end;
        statement->span.end = end;
        auto b = make_stmt();
        b->kind = Stmt::Block;
        b->span = {arrow.span.start, end};
        b->statements.push_back(std::move(statement));
        f.expression_body = true;
        return b;
    }
    void signature(Function& f) {
        std::string sealed_owner_name;
        const std::vector<std::string>* implicit_owner_names = nullptr;
        if (!f.closure) {
            std::string owner = f.name.starts_with("$drop.") ? f.name.substr(6) : f.name;
            const auto dot = owner.find('.');
            owner = dot == std::string::npos ? std::string() : owner.substr(0, dot);
            if (!owner.empty()) {
                implicit_owner_names = owner_params(owner);
                if (!implicit_owner_names && !f.conformance_statement && !f.conformance_qualifier &&
                    f.destructor_target.empty() &&
                    (owner == "Slice" || owner == "SliceMut" || owner == "Option")) {
                    sealed_owner_name = owner;
                }
            }
        }
        type_parameter_names.clear();
        if (implicit_owner_names) {
            type_parameter_names.insert(type_parameter_names.end(), implicit_owner_names->begin(),
                                        implicit_owner_names->end());
        } else if (!sealed_owner_name.empty()) {
            type_parameter_names.push_back("T");
        }
        f.generics = generic_params();
        enclosing_generics.clear();
        if (!sealed_owner_name.empty()) {
            if (!f.owner_bounds.empty()) {
                enclosing_generics = f.owner_bounds;
            } else {
                GenericParam t;
                t.name = "T";
                t.span = f.span;
                enclosing_generics.push_back(std::move(t));
            }
        }
        enclosing_generics.insert(enclosing_generics.end(), f.generics.begin(), f.generics.end());
        type_parameter_names.clear();
        for (const auto& g : f.generics) {
            type_parameter_names.push_back(g.name);
        }
        // RF2.d.2 (F-030): a method's implicit owner params (`fn Core.get(..): &B.Device`).
        if (implicit_owner_names) {
            type_parameter_names.insert(type_parameter_names.end(), implicit_owner_names->begin(),
                                        implicit_owner_names->end());
        } else if (!sealed_owner_name.empty()) {
            type_parameter_names.push_back("T");
        }
        mark(need("("), SyntaxLayout::List);
        if (!at(")")) {
            do {
                if (at("...")) {
                    // H9.1a (spec 14, D-C65): `...` ends an `extern C fn` import's parameters;
                    // Crux defines no variadic C functions (va_list deferred, E0871).
                    const auto dots = take();
                    if (f.c_abi != Function::CAbi::Extern) {
                        s.fail("E0871",
                               "`...` is only allowed on an `extern C fn` import (Crux defines "
                               "no C variadic functions; take a `params name: Slice<T>` or a "
                               "`Slice` parameter instead)",
                               dots.span);
                    }
                    f.c_variadic = true;
                    if (!at(")")) {
                        s.fail("E0871", "`...` must be the last parameter", peek().span);
                    }
                    break;
                }
                // R5.8a (D615): `params` is contextual: a keyword only before a parameter name.
                const bool variadic = at("params") && pos + 1 < ts.size() && !type_remainder &&
                                      ts[pos + 1].kind == Token::Word &&
                                      !reserved_word(ts[pos + 1].text);
                if (!f.parameters.empty() && f.parameters.back().params) {
                    s.fail("E0124", "a `params` parameter must be the last parameter",
                           f.parameters.back().span);
                }
                if (variadic) {
                    take();
                }
                bool mut = eat("var");
                auto name = identifier();
                need(":");
                auto ty = type();
                if (at(".") && pos + 1 < ts.size() && ts[pos + 1].text == "{") {
                    if (!f.parameters.empty() || name.text != "self") {
                        s.fail("E0102",
                               "a field-scoped receiver view `.{..}` is only allowed on the "
                               "`self` parameter",
                               peek().span);
                    }
                    if (!ty.reference()) {
                        s.fail("E0201",
                               "a field-scoped receiver view `.{..}` requires `self: &T` or "
                               "`self: &mut T`",
                               peek().span);
                    }
                    if (f.receiver_view_written) {
                        s.fail("E0003", "duplicate receiver view", peek().span);
                    }
                    const size_t rv_start = take().span.start; // '.'
                    const Token open = need("{");
                    mark(open, SyntaxLayout::List);
                    f.receiver_view_written = true;
                    f.receiver_view_span = {rv_start, open.span.end};
                    if (!at("}")) {
                        do {
                            bool explicit_shared = false;
                            bool explicit_mut = false;
                            if (eat("&")) {
                                mark_previous(SyntaxLayout::Prefix);
                                explicit_shared = true;
                            } else if (eat("mut")) {
                                explicit_mut = true;
                            }
                            if (ty.form == Type::SharedReference && explicit_mut) {
                                s.fail("E0201",
                                       "cannot request exclusive field access in a shared "
                                       "'&T.{...}' receiver view",
                                       ts[pos - 1].span);
                            }
                            std::string entry =
                                (ty.form == Type::MutableReference && !explicit_shared) ? "mut:"
                                                                                        : "&:";
                            entry += identifier().text;
                            while (eat(".")) {
                                entry += '.';
                                entry += identifier().text;
                            }
                            f.receiver_view_entries.push_back(std::move(entry));
                        } while (eat(",") && !at("}"));
                    }
                    const Token close = need("}");
                    f.receiver_view_span.end = close.span.end;
                }
                if (variadic && !(ty.slice() && ty.form == Type::SharedReference)) {
                    s.fail("E0124",
                           ty.slice() ? "a `params` parameter cannot be `SliceMut<T>` (the "
                                        "caller's temp array is invisible; take an explicit "
                                        "`SliceMut<T>` parameter)"
                                      : "a `params` parameter must have type `Slice<T>`",
                           name.span);
                }
                f.parameters.push_back({name.text, ty, name.span, mut});
                f.parameters.back().params = variadic;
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
            // R4b b7: `from self.text` names a field path of a ref struct input.
            while (eat(".")) {
                f.borrow_from_fields.push_back(identifier().text);
            }
            // R4-14 (D949): `from a, b` = the union of the listed inputs' loans.
            while (eat(",")) {
                f.borrow_from_more.push_back(identifier().text);
                if (!f.borrow_from_fields.empty() || at(".")) {
                    s.fail("E0204", "a 'from' field path requires a single source", f.span);
                }
            }
        }
    }
    // `type Name;` (interface) / `type Name = T;` (impl) after `type`.
    AssociatedType associated_type(bool defined) {
        AssociatedType a;
        auto name = identifier();
        a.name = name.text;
        a.span = name.span;
        if (!defined && eat(":")) {
            // R4-2 (D1013): `type Name: B1 + B2;` = the bounds of a parameter named Name.
            GenericParam bound;
            bound.name = a.name;
            bound.span = name.span;
            do {
                bound.bounds.push_back(path());
                bound.bound_args.push_back(at("<") ? type_arguments() : nullptr);
            } while (eat("+"));
            a.bound.push_back(std::move(bound));
        }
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
                          const std::vector<TargetPredicate>& conditions,
                          std::optional<size_t> owner = {}, bool owner_enumeration = false) {
        do {
            ConformanceDecl c;
            c.owner = owner;
            c.owner_enumeration = owner_enumeration;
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
    // IS1 A8 (D727): `fn Holder<T>.I<A>.m` / `type Holder<T>.I<A>.Name` write owner args the
    // member takes implicitly (D476). Bounded lookahead (depth <= 64, stops at `;` `{` `}` `(`
    // `=` or the end): a balanced `<..>` followed by `.` is skipped and recorded; the checker
    // rejects it (E0419) naming the owner's declaration. Anything else is left to the caller.
    // R5c.1 (D-R5c.11): whether the owner args skipped from `from` (at `<`) to `pos` bound a
    // parameter (`<T: B>`, a `:` at depth 1): a bounded member head, not E0419's case.
    // D1071: whether tokens [from, pos) are `<A, B>`, names only (a bare re-spell).
    bool bare_owner_params(size_t from, std::vector<std::string>& names) const {
        names.clear();
        if (pos < from + 3 || ts[from].text != "<" || ts[pos - 1].text != ">") {
            return false;
        }
        for (size_t i = from + 1; i + 1 < pos; ++i) {
            const bool name_slot = (i - from) % 2 == 1;
            if (name_slot ? ts[i].kind != Token::Word : ts[i].text != ",") {
                names.clear();
                return false;
            }
            if (name_slot) {
                names.push_back(ts[i].text);
            }
        }
        if ((pos - from) % 2 == 0) {
            names.clear();
            return false;
        }
        return true;
    }
    bool bounded_owner_args(size_t from) const {
        int nesting = 0;
        for (size_t i = from; i < pos; ++i) {
            const auto& t = ts[i].text;
            nesting += t == "<" ? 1 : t == ">" ? -1 : t == ">>" ? -2 : 0;
            if (nesting == 1 && t == ":") {
                return true;
            }
        }
        return false;
    }
    std::optional<Span> skip_owner_args() {
        if (!at("<")) {
            return std::nullopt;
        }
        constexpr int max_depth = 64;
        int nesting = 0;
        for (size_t i = pos; i < ts.size() && ts[i].kind != Token::End; ++i) {
            const auto& t = ts[i].text;
            if (t == "<") {
                ++nesting;
            } else if (t == ">") {
                --nesting;
            } else if (t == ">>") {
                nesting -= 2;
            } else if (t == ";" || t == "{" || t == "}" || t == "(" || t == "=") {
                return std::nullopt;
            }
            if (nesting > max_depth || nesting < 0) {
                return std::nullopt;
            }
            if (nesting == 0) {
                if (i + 1 >= ts.size() || ts[i + 1].text != ".") {
                    return std::nullopt;
                }
                const Span span{ts[pos].span.start, ts[i].span.end};
                pos = i + 1;
                return span;
            }
        }
        return std::nullopt;
    }
    // The written text of tokens [from, pos) (`.I<A, B>.m`), for E0419's suggestion: one space
    // wherever the source has a gap (whitespace / comments / newlines) or after ',' (`[u8; 4]`).
    std::string written_tokens(size_t from) const {
        std::string text;
        for (size_t i = from; i < pos; ++i) {
            if (i > from && (ts[i].span.start > ts[i - 1].span.end || ts[i - 1].text == ",")) {
                text += ' ';
            }
            text += ts[i].text;
        }
        return text;
    }
    void record_owner_args(Module& m, std::optional<Span> args, const std::string& keyword,
                           const std::string& owner, size_t tail_start) {
        if (args) {
            std::string path; // a module path as written: `q::Holder` (paths parse dotted)
            for (const char c : owner) {
                path += c == '.' ? std::string("::") : std::string(1, c);
            }
            m.explicit_owner_args.push_back(
                {path, keyword + ' ' + path + written_tokens(tail_start), *args, {}});
        }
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
    void expect(Pending::Kind kind, const std::string& name) {
        pending.kind = kind;
        pending.name = name;
    }
    // After a declaration-level resync: a function whose signature parsed stays, its body
    // partial; any other named declaration leaves a poisoned placeholder (D227).
    void keep_failed(Module& m) {
        const Span span{pending.start, pos > 0 ? ts[pos - 1].span.end : pending.start};
        auto empty_body = [&] {
            auto body = make_stmt();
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
S inclusive_range_step(Stmt& loop, const std::function<E(Span)>& counter,
                       const std::function<E(Span)>& end, const std::string& flag, Span head) {
    const auto make = [&](Expr::Kind kind, std::string text) {
        auto e = make_expr();
        e->kind = kind;
        e->text = std::move(text);
        e->span = head;
        return e;
    };
    const auto block = [&](S inner) {
        auto st = make_stmt();
        st->kind = Stmt::Block;
        st->span = head;
        st->statements.push_back(std::move(inner));
        return st;
    };
    auto both = make(Expr::Binary, "&&");
    both->args.push_back(make(Expr::Name, flag));
    both->args.push_back(std::move(loop.condition));
    loop.condition = std::move(both);
    auto below = make(Expr::Binary, "<");
    below->args.push_back(counter(head));
    below->args.push_back(end(head));
    auto stop = make_stmt();
    stop->kind = Stmt::Assign;
    stop->op = "=";
    stop->span = head;
    stop->place = make(Expr::Name, flag);
    stop->expr = make(Expr::Boolean, "false");
    auto step = make_stmt();
    step->kind = Stmt::If;
    step->span = head;
    step->condition = std::move(below);
    step->body = block(std::move(loop.increment));
    step->otherwise = block(std::move(stop));
    loop.increment = std::move(step);
    auto binding = make_stmt();
    binding->kind = Stmt::Binding;
    binding->name = flag;
    binding->mutable_binding = true;
    binding->expr = make(Expr::Boolean, "true");
    binding->span = head;
    return binding;
}

namespace {
// R6a.4e slice 2 (D851): `fn main(): T fails E` (T = void or an integer, SO.2 D-B4) keeps
// its body as `$main`; a synthesized `fn main(): T` (i32 for void) runs it and on `err(e)` does
// `discard $io.eprintln($"error: {e}"); return 1;` (hidden `import std::io as $io`), so E
// must be a hole type (`description()` for named types, D851). Every node spans `main`.
void failing_main(Module& m, bool& text_literals) {
    auto user = std::ranges::find_if(m.functions, [](const Function& f) {
        return f.name == "main" && f.result.form == Type::Result && f.parameters.empty() &&
               f.generics.empty() && !f.receiver && !f.poisoned && f.result.element &&
               (f.result.element->name == "void" ||
                (f.result.element->form == Type::Named && f.result.element->integer()));
    });
    if (user == m.functions.end()) {
        return;
    }
    const Span span = user->span;
    const Type result = *user->result.element;
    const bool status = result.name != "void";
    user->name = "$main";
    m.imports.push_back({"std.io", "$io", span, {}, false});
    const auto node = [&](Expr::Kind kind, std::string text) {
        auto e = make_expr();
        e->kind = kind;
        e->text = std::move(text);
        e->span = span;
        return e;
    };
    const auto statement = [&](Stmt::Kind kind, E expr) {
        auto st = make_stmt();
        st->kind = kind;
        st->span = span;
        st->expr = std::move(expr);
        return st;
    };
    const auto block = [&](std::vector<S> statements) {
        auto b = make_stmt();
        b->kind = Stmt::Block;
        b->span = span;
        b->statements = std::move(statements);
        return b;
    };
    const auto arm = [&](const char* variant, const char* binding, S body) {
        auto a = make_match_arm();
        a->span = span;
        a->variant = variant;
        a->positional = true;
        if (binding) {
            a->fields.push_back("payload");
            a->bindings.push_back(binding);
        }
        a->body = std::move(body);
        return a;
    };
    auto text = node(Expr::Integer, "error: ");
    text->literal = Expr::Literal::Text;
    text_literals = true;
    auto message = node(Expr::Binary, "+");
    message->interpolation = true;
    message->args.push_back(std::move(text));
    message->args.push_back(node(Expr::Name, "$e"));
    auto print = node(Expr::Call, "$io.eprintln");
    print->module_segments = 1;
    print->args.push_back(std::move(message));
    std::vector<S> failed;
    failed.push_back(statement(Stmt::Discard, std::move(print)));
    failed.push_back(statement(Stmt::Return, node(Expr::Integer, "1")));
    std::vector<S> done;
    done.push_back(
        statement(Stmt::Return, status ? node(Expr::Name, "$v") : node(Expr::Integer, "0")));
    auto match = node(Expr::Match, "");
    match->args.push_back(node(Expr::Call, "$main"));
    match->arms.push_back(arm(".ok", status ? "$v" : nullptr, block(std::move(done))));
    match->arms.push_back(arm(".err", "$e", block(std::move(failed))));
    std::vector<S> body;
    body.push_back(statement(Stmt::Match, std::move(match)));
    Function wrapper;
    wrapper.name = "main";
    wrapper.span = span;
    wrapper.result = status ? result : Type{"i32"};
    wrapper.body = block(std::move(body));
    m.functions.push_back(std::move(wrapper));
}
} // namespace
void finish_module(Module& m, const std::vector<Token>& tokens, bool text_literals,
                   bool c_text_literals, bool layout) {
    // A layout parse (formatter, probe) sees the source as written: no synthesized wrapper,
    // whose nodes span `main` and would add a statement end there.
    if (!layout) {
        failing_main(m, text_literals);
    }
    // D780: a StringView text literal (plain, `$"..."` pieces, `@build::embed_text`) or the
    // name `StringView` loads the lang item's leaf module by a hidden import (like `$Range`).
    // Annotation arguments, `c"..."` / `b"..."` and `@build::embed` bytes load nothing.
    if (m.name != "std.string.view" &&
        (text_literals || std::ranges::any_of(tokens, [](const Token& t) {
             return t.kind == Token::Word && t.text == "StringView";
         }))) {
        m.imports.push_back({"std.string.view", "$text", {}, {}, false});
    }
    // SA.5 (D785): a `c"..."` / `w"..."` literal or the name `CStr` / `WStr` loads the
    // leaf std::ffi::cstr the same way (not std::ffi: no allocator / collections).
    if (m.name != "std.ffi.cstr" &&
        (c_text_literals || std::ranges::any_of(tokens, [](const Token& t) {
             return t.kind == Token::Word && (t.text == "CStr" || t.text == "WStr");
         }))) {
        m.imports.push_back({"std.ffi.cstr", "$ctext", {}, {}, false});
    }
}
static std::atomic<ParseHook> parse_hook{nullptr};
static std::atomic<LazyBodyHook> lazy_body_hook{nullptr};
void set_parse_hook(ParseHook file, LazyBodyHook lazy) {
    parse_hook.store(file);
    lazy_body_hook.store(lazy);
}
bool parse_hooked() {
    return parse_hook.load() != nullptr;
}
// Test hook (c1 review): CRUX_INTERNAL_TYPE_SCAN=1 prints the tokens the type-argument scans
// visited, so a test can show the scan stays linear in the source (C++ parser only).
static bool type_scan_report() {
    static const bool report = environment_value("CRUX_INTERNAL_TYPE_SCAN").value_or("") == "1";
    return report;
}
CxxParse parse_unfinished(Source& source, const std::vector<Token>& tokens) {
    auto arena = std::make_shared<AstArena>();
    CxxParse result;
    {
        AstArenaScope scope(arena.get());
        Parser parser(source, tokens, nullptr);
        result.module = parser.module();
        result.module.embeds = parser.take_embeds();
        result.module.condition_blocks = parser.take_condition_blocks();
        result.text_literals = parser.parsed_text_literals();
        result.c_text_literals = parser.parsed_c_text_literals();
    }
    result.module.arena = std::move(arena);
    return result;
}
S parse_lazy_cxx(Source& source, const std::vector<Token>& tokens, const Function& f) {
    Parser parser(source, tokens, nullptr);
    return parser.lazy_body(f);
}
Module parse(Source& source, const std::vector<Token>& tokens, SyntaxLayout* layout) {
    if (!layout && !type_scan_report()) {
        if (const auto hook = parse_hook.load()) {
            if (auto hooked = hook(source, tokens)) {
                dump_module(source, *hooked, "file");
                return std::move(*hooked);
            }
        }
    }
    auto arena = std::make_shared<AstArena>();
    Module result;
    {
        AstArenaScope scope(arena.get());
        Parser parser(source, tokens, layout);
        result = parser.module();
        result.embeds = parser.take_embeds();
        result.condition_blocks = parser.take_condition_blocks();
        finish_module(result, tokens, parser.parsed_text_literals(),
                      parser.parsed_c_text_literals(), layout != nullptr);
        if (type_scan_report()) {
            std::cerr << "type-scan " << parser.type_scan_tokens() << '\n';
            std::cerr << "statement-scan " << parser.statement_scan_tokens() << '\n';
        }
    }
    result.arena = std::move(arena);
    if (!layout) {
        dump_module(source, result, "file");
    }
    return result;
}
bool parse_lazy_body(Source& source, Function& f) {
    const Span span = f.lazy_body;
    if (span.end <= span.start || span.end > source.text.size()) {
        return false;
    }
    const size_t diagnostics = source.diagnostics.size(), warnings = source.warnings.size();
    S body;
    try {
        const auto tokens = lex_hooked(source, span.start, span.end, "lazy");
        if (tokens.back().span.start == span.end) {
            std::optional<S> hooked;
            if (const auto hook = lazy_body_hook.load()) {
                hooked = hook(source, tokens, f);
            }
            body = hooked ? std::move(*hooked) : parse_lazy_cxx(source, tokens, f);
        }
    } catch (const Stop&) {
        body = nullptr;
    }
    if (!body || source.diagnostics.size() != diagnostics || source.warnings.size() != warnings ||
        body->span.start != span.start || body->span.end != span.end) {
        source.diagnostics.resize(diagnostics);
        source.warnings.resize(warnings);
        return false;
    }
    f.body = std::move(body);
    f.lazy_body = {};
    dump_lazy_body(source, f);
    return true;
}
} // namespace crux
