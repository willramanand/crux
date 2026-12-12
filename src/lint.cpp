// Lints (warnings that never change the exit code): `cruxc check --lint` and the editor.
// W0920 (D-C219): counting C-style `for` that `for (i in a..b)` says the same way.
// W0921 (D935): redundant `x as T` cast.
// W0922 (D1105): unused explicit `import`.
// W0923-W0929: bad-practice and receiver-view lints suppressed by intentionality comments/docs.

#include "crux.hpp"
#include "diagnostic_render.hpp"

#include <algorithm>
#include <cctype>
#include <initializer_list>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace crux {
namespace {

bool word_byte(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
}

char lower_ascii(char c) {
    return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
}

std::string to_lower_ascii(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        out.push_back(lower_ascii(c));
    }
    return out;
}

std::string_view text_of(const Source& source, Span span) {
    if (span.end > source.text.size() || span.start >= span.end) {
        return {};
    }
    return std::string_view{source.text}.substr(span.start, span.end - span.start);
}

struct SourceIndex {
    SourceIndex() = default;
    SourceIndex(const SourceIndex&) = delete;
    SourceIndex& operator=(const SourceIndex&) = delete;
    SourceIndex(SourceIndex&&) = delete;
    SourceIndex& operator=(SourceIndex&&) = delete;
    ~SourceIndex() = default;
    std::vector<Span> comments;
    std::unordered_map<std::string_view, std::vector<Span>> code_words;
};

size_t skip_quoted_literal(std::string_view text, size_t pos, char quote) {
    const size_t n = text.size();
    ++pos;
    while (pos < n) {
        if (text[pos] == '\\' && pos + 1 < n) {
            pos += 2;
            continue;
        }
        if (text[pos] == quote) {
            return pos + 1;
        }
        ++pos;
    }
    return n;
}

void scan_source(std::string_view text, SourceIndex& index) {
    const size_t n = text.size();
    size_t i = 0;
    while (i < n) {
        if (text[i] == '/' && i + 1 < n && text[i + 1] == '/') {
            const size_t start = i;
            i += 2;
            while (i < n && text[i] != '\n') {
                ++i;
            }
            index.comments.push_back({start, i});
            continue;
        }
        if (text[i] == '/' && i + 1 < n && text[i + 1] == '*') {
            const size_t start = i;
            i += 2;
            while (i + 1 < n && !(text[i] == '*' && text[i + 1] == '/')) {
                ++i;
            }
            i = (i + 1 < n) ? i + 2 : n;
            index.comments.push_back({start, i});
            continue;
        }
        if (text[i] == '"' || text[i] == '\'') {
            i = skip_quoted_literal(text, i, text[i]);
            continue;
        }
        if (word_byte(text[i]) && std::isdigit(static_cast<unsigned char>(text[i])) == 0) {
            const size_t start = i;
            while (i < n && word_byte(text[i])) {
                ++i;
            }
            index.code_words[text.substr(start, i - start)].push_back({start, i});
            continue;
        }
        ++i;
    }
}

size_t line_start_of(std::string_view text, size_t offset) {
    if (offset > text.size()) {
        offset = text.size();
    }
    if (offset == 0) {
        return 0;
    }
    const size_t nl = text.rfind('\n', offset - 1);
    return nl == std::string_view::npos ? 0 : nl + 1;
}

size_t line_end_of(std::string_view text, size_t offset) {
    if (offset >= text.size()) {
        return text.size();
    }
    const size_t nl = text.find('\n', offset);
    return nl == std::string_view::npos ? text.size() : nl;
}

bool only_ws_or_statement_delim(std::string_view slice) {
    for (const char c : slice) {
        if (c != ' ' && c != '\t' && c != '\r' && c != ';' && c != ',' && c != ')' && c != '}') {
            return false;
        }
    }
    return true;
}

bool line_is_blank(std::string_view line) {
    for (const char c : line) {
        if (c != ' ' && c != '\t' && c != '\r') {
            return false;
        }
    }
    return true;
}

void collect_comments_overlapping(const SourceIndex& index, Span range, std::vector<Span>& out) {
    if (range.start >= range.end) {
        return;
    }
    for (const auto& c : index.comments) {
        if (c.end <= range.start) {
            continue;
        }
        if (c.start >= range.end) {
            break;
        }
        out.push_back(c);
    }
}

bool contains_word_prefix(std::string_view lower_text, std::string_view needle) {
    if (needle.empty()) {
        return false;
    }
    size_t pos = 0;
    while ((pos = lower_text.find(needle, pos)) != std::string_view::npos) {
        if (pos == 0 || !word_byte(lower_text[pos - 1])) {
            return true;
        }
        ++pos;
    }
    return false;
}

bool comment_allows(std::string_view raw_comment, std::string_view lower_code,
                    std::string_view rule_name,
                    std::initializer_list<std::string_view> extra_keywords) {
    const std::string lower = to_lower_ascii(raw_comment);
    const std::string allow_code = "allow(" + std::string(lower_code) + ")";
    const std::string allow_rule = "allow(" + std::string(rule_name) + ")";
    if (lower.find(allow_code) != std::string::npos ||
        lower.find(allow_rule) != std::string::npos ||
        lower.find("allow(all)") != std::string::npos || contains_word_prefix(lower, "nolint") ||
        lower.find("lint:ignore") != std::string::npos ||
        lower.find("crux:allow") != std::string::npos) {
        return true;
    }
    static constexpr std::string_view kGeneralMarkers[] = {
        "intentional", "deliberate", "by design", "on purpose", "expected",
    };
    for (const auto marker : kGeneralMarkers) {
        if (contains_word_prefix(lower, marker)) {
            return true;
        }
    }
    for (const auto kw : extra_keywords) {
        if (contains_word_prefix(lower, kw)) {
            return true;
        }
    }
    return false;
}

bool has_intentional_comment(const Source& source, const SourceIndex& index, Span target,
                             std::string_view code, std::string_view rule_name,
                             std::initializer_list<std::string_view> extra_keywords,
                             Span doc_span = {}) {
    const std::string_view text = source.text;
    const std::string lower_code = to_lower_ascii(code);
    if (doc_span.end <= text.size() && doc_span.start < doc_span.end) {
        if (comment_allows(text.substr(doc_span.start, doc_span.end - doc_span.start), lower_code,
                           rule_name, extra_keywords)) {
            return true;
        }
    }
    if (target.start >= target.end || target.end > text.size()) {
        return false;
    }

    std::vector<Span> candidate_comments;
    const size_t ls = line_start_of(text, target.start);
    const size_t first_le = line_end_of(text, target.start);
    const size_t end_le = line_end_of(text, target.end);

    // 1. Same-line leading comments (`/* unused */ x: i32`) and comments inside `target`.
    collect_comments_overlapping(index, {ls, target.end}, candidate_comments);
    // 2. Trailing comment on the first line of `target` (e.g. multi-line `fn unused() { // keep`).
    collect_comments_overlapping(index, {target.start, first_le}, candidate_comments);
    // 3. Trailing comment after `target.end` on its ending line (`let x = 1; // keep`).
    for (const auto& c : index.comments) {
        if (c.start < target.end) {
            continue;
        }
        if (c.start > end_le) {
            break;
        }
        if (only_ws_or_statement_delim(text.substr(target.end, c.start - target.end))) {
            candidate_comments.push_back(c);
        }
    }

    // 4. Contiguous comment lines (or `@attr` lines directly beneath comments) above
    // `target.start`.
    size_t cursor = ls;
    while (cursor > 0) {
        const size_t prev_end = cursor - 1;
        const size_t prev_start = line_start_of(text, prev_end);
        const std::string_view line = text.substr(prev_start, prev_end - prev_start);
        if (line_is_blank(line)) {
            break;
        }
        size_t non_ws = 0;
        while (non_ws < line.size() && (line[non_ws] == ' ' || line[non_ws] == '\t')) {
            ++non_ws;
        }
        if (non_ws < line.size() && line[non_ws] == '@') {
            cursor = prev_start;
            continue;
        }
        std::vector<Span> on_line;
        collect_comments_overlapping(index, {prev_start, prev_end}, on_line);
        if (on_line.empty()) {
            break;
        }
        // Only treat the line as a pure comment line when nothing precedes the first comment except
        // ws.
        bool code_before_comment = false;
        const size_t first_c = on_line.front().start;
        if (first_c > prev_start) {
            code_before_comment = !line_is_blank(text.substr(prev_start, first_c - prev_start));
        }
        if (code_before_comment) {
            break;
        }
        candidate_comments.insert(candidate_comments.end(), on_line.begin(), on_line.end());
        cursor = prev_start;
    }

    for (const auto& c : candidate_comments) {
        if (c.end <= text.size() && c.start < c.end &&
            comment_allows(text.substr(c.start, c.end - c.start), lower_code, rule_name,
                           extra_keywords)) {
            return true;
        }
    }
    return false;
}

Span find_ident_span(const Source& source, Span range, std::string_view name) {
    if (name.empty() || range.end > source.text.size() || range.start >= range.end) {
        return range;
    }
    const std::string_view text = source.text;
    size_t i = range.start;
    while (i < range.end) {
        if (text[i] == '/' && i + 1 < range.end && text[i + 1] == '/') {
            i += 2;
            while (i < range.end && text[i] != '\n') {
                ++i;
            }
            continue;
        }
        if (text[i] == '/' && i + 1 < range.end && text[i + 1] == '*') {
            i += 2;
            while (i + 1 < range.end && !(text[i] == '*' && text[i + 1] == '/')) {
                ++i;
            }
            i = (i + 1 < range.end) ? i + 2 : range.end;
            continue;
        }
        if (text[i] == '"' || text[i] == '\'') {
            i = std::min(skip_quoted_literal(text, i, text[i]), range.end);
            continue;
        }
        if (word_byte(text[i]) && std::isdigit(static_cast<unsigned char>(text[i])) == 0) {
            const size_t start = i;
            while (i < range.end && word_byte(text[i])) {
                ++i;
            }
            if (text.substr(start, i - start) == name) {
                return {start, i};
            }
            continue;
        }
        ++i;
    }
    return range;
}

Span find_decl_name_span(const Source& source, Span range, std::string_view decl_name,
                         std::string_view kw) {
    std::string_view short_name = decl_name;
    if (const size_t dot = decl_name.rfind('.'); dot != std::string_view::npos) {
        short_name = decl_name.substr(dot + 1);
    }
    Span search = range;
    if (!kw.empty() && range.end <= source.text.size() && range.start < range.end) {
        const Span kw_span = find_ident_span(source, range, kw);
        if (kw_span.end < range.end && kw_span.end - kw_span.start == kw.size()) {
            search.start = kw_span.end;
        }
    }
    // For methods `fn [q::]Type<T>.name`, advance past `.` if one appears before `(`.
    if (decl_name.find('.') != std::string_view::npos && search.end <= source.text.size()) {
        const std::string_view slice = source.text;
        for (size_t i = search.start; i < search.end && slice[i] != '(' && slice[i] != '{'; ++i) {
            if (slice[i] == '.') {
                search.start = i + 1;
                break;
            }
        }
    }
    return find_ident_span(source, search, short_name);
}

bool contains_as_keyword(std::string_view text) {
    size_t i = 0;
    const size_t n = text.size();
    while (i < n) {
        if (text[i] == '"' || text[i] == '\'') {
            i = skip_quoted_literal(text, i, text[i]);
            continue;
        }
        if (text[i] == '/' && i + 1 < n && text[i + 1] == '/') {
            i += 2;
            while (i < n && text[i] != '\n') {
                ++i;
            }
            continue;
        }
        if (text[i] == '/' && i + 1 < n && text[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(text[i] == '*' && text[i + 1] == '/')) {
                ++i;
            }
            i = (i + 1 < n) ? i + 2 : n;
            continue;
        }
        if (word_byte(text[i]) && std::isdigit(static_cast<unsigned char>(text[i])) == 0) {
            const size_t start = i;
            while (i < n && word_byte(text[i])) {
                ++i;
            }
            if (text.substr(start, i - start) == "as") {
                return true;
            }
            continue;
        }
        ++i;
    }
    return false;
}

bool integer_fits(Wide value, int bits, bool is_signed) {
    if (bits <= 0 || bits > 128) {
        return false;
    }
    if (!is_signed) {
        if (value < Wide{0}) {
            return false;
        }
        const Wide max_u = (Wide{1} << bits) - Wide{1};
        return value <= max_u;
    }
    const Wide half = Wide{1} << (bits - 1);
    return value >= -half && value <= half - Wide{1};
}

bool is_std_math_int_clamp(const Expr& expr) {
    if ((expr.kind != Expr::Call && expr.kind != Expr::MethodCall) || !expr.type.integer() ||
        expr.args.size() != 3 || !expr.args[0] || !expr.args[1] || !expr.args[2]) {
        return false;
    }
    const std::string_view type_name = expr.type.name.str();
    const std::string expected_link = "crux_fn_std.math$" + std::string(type_name) + ".clamp";
    if (expr.link_name == expected_link) {
        return true;
    }
    if (!expr.link_name.empty()) {
        return false;
    }
    return expr.text == "clamp" || expr.text == (std::string(type_name) + ".clamp") ||
           expr.text.ends_with("." + std::string(type_name) + ".clamp");
}

bool expr_is_nonneg(const Expr& expr, int depth = 0) {
    if (depth > 16) {
        return false;
    }
    if (expr.constant) {
        return *expr.constant >= Wide{0};
    }
    if (expr.type.integer() && !expr.type.signed_int()) {
        return true;
    }
    if (is_std_math_int_clamp(expr) && expr.args[1]->constant && expr.args[2]->constant &&
        *expr.args[1]->constant >= Wide{0} && *expr.args[1]->constant <= *expr.args[2]->constant) {
        return true;
    }
    if (expr.kind == Expr::Cast && expr.args.size() == 1 && expr.args[0]) {
        const Type& inner = expr.args[0]->type;
        if (inner.integer() && !inner.signed_int() && expr.type.integer() &&
            expr.type.bits() >= inner.bits()) {
            return true;
        }
    }
    if (expr.kind == Expr::Binary && expr.args.size() == 2 && expr.args[0] && expr.args[1]) {
        if (expr.text == "&") {
            return (expr.args[0]->constant && *expr.args[0]->constant >= Wide{0}) ||
                   (expr.args[1]->constant && *expr.args[1]->constant >= Wide{0});
        }
        if (expr.text == "|") {
            return expr_is_nonneg(*expr.args[0], depth + 1) &&
                   expr_is_nonneg(*expr.args[1], depth + 1);
        }
    }
    return false;
}

bool expr_fits_integer(const Expr& expr, int dst_bits, bool dst_signed, int depth = 0) {
    if (depth > 16 || dst_bits <= 0 || dst_bits > 128) {
        return false;
    }
    if (expr.constant) {
        return integer_fits(*expr.constant, dst_bits, dst_signed);
    }
    if (expr.kind == Expr::Cast && expr.args.size() == 1 && expr.args[0]) {
        const Type& inner = expr.args[0]->type;
        if (inner.integer() && expr.type.integer() && expr.type.bits() >= inner.bits() &&
            (!inner.signed_int() || expr.type.signed_int())) {
            if (expr_fits_integer(*expr.args[0], dst_bits, dst_signed, depth + 1)) {
                return true;
            }
        }
    }
    if (is_std_math_int_clamp(expr) && expr.args[1]->constant && expr.args[2]->constant &&
        *expr.args[1]->constant <= *expr.args[2]->constant &&
        integer_fits(*expr.args[1]->constant, dst_bits, dst_signed) &&
        integer_fits(*expr.args[2]->constant, dst_bits, dst_signed)) {
        return true;
    }
    if (expr.kind == Expr::Binary && expr.args.size() == 2 && expr.args[0] && expr.args[1]) {
        if (expr.text == "&") {
            if ((expr.args[0]->constant && *expr.args[0]->constant >= Wide{0} &&
                 integer_fits(*expr.args[0]->constant, dst_bits, dst_signed)) ||
                (expr.args[1]->constant && *expr.args[1]->constant >= Wide{0} &&
                 integer_fits(*expr.args[1]->constant, dst_bits, dst_signed))) {
                return true;
            }
        } else if (expr.text == "|") {
            return expr_is_nonneg(*expr.args[0]) && expr_is_nonneg(*expr.args[1]) &&
                   expr_fits_integer(*expr.args[0], dst_bits, dst_signed, depth + 1) &&
                   expr_fits_integer(*expr.args[1], dst_bits, dst_signed, depth + 1);
        } else if (expr.text == ">>") {
            const Type& lhs = expr.args[0]->type;
            if (lhs.integer() && !lhs.signed_int() && lhs.bits() > 0 && expr.args[1]->constant &&
                *expr.args[1]->constant >= Wide{0}) {
                const int src_bits = lhs.bits();
                const int sh = (*expr.args[1]->constant >= Wide{src_bits})
                                   ? src_bits
                                   : static_cast<int>(*expr.args[1]->constant);
                const int rem = src_bits - sh;
                return dst_signed ? (rem < dst_bits) : (rem <= dst_bits);
            }
        } else if (expr.text == "%") {
            const Type& lhs = expr.args[0]->type;
            if (lhs.integer() && !lhs.signed_int() && expr.args[1]->constant &&
                *expr.args[1]->constant > Wide{0}) {
                return integer_fits(*expr.args[1]->constant - Wide{1}, dst_bits, dst_signed);
            }
        }
    }
    if (depth > 0 && expr.type.integer()) {
        const bool src_signed = expr.type.signed_int();
        const int src_bits = expr.type.bits();
        if (src_bits > 0 && ((src_signed == dst_signed && src_bits <= dst_bits) ||
                             (!src_signed && dst_signed && src_bits < dst_bits))) {
            return true;
        }
    }
    return false;
}

void collect_used_symbols_expr(const Expr* e, std::unordered_set<int>& used);

void collect_used_symbols_stmt(const Stmt* st, std::unordered_set<int>& used) {
    if (!st) {
        return;
    }
    collect_used_symbols_expr(st->expr.get(), used);
    collect_used_symbols_expr(st->condition.get(), used);
    collect_used_symbols_expr(st->place.get(), used);
    collect_used_symbols_stmt(st->init.get(), used);
    collect_used_symbols_stmt(st->increment.get(), used);
    collect_used_symbols_stmt(st->body.get(), used);
    collect_used_symbols_stmt(st->otherwise.get(), used);
    for (const auto& s : st->statements) {
        collect_used_symbols_stmt(s.get(), used);
    }
}

void collect_used_symbols_expr(const Expr* e, std::unordered_set<int>& used) {
    if (!e) {
        return;
    }
    if (e->kind == Expr::Name && e->symbol >= 0) {
        used.insert(e->symbol);
    }
    if (e->count) {
        collect_used_symbols_expr(e->count.get(), used);
    }
    for (const auto& a : e->args) {
        collect_used_symbols_expr(a.get(), used);
    }
    for (const auto& arm : e->arms) {
        collect_used_symbols_expr(arm->guard.get(), used);
        collect_used_symbols_expr(arm->expr.get(), used);
        collect_used_symbols_stmt(arm->body.get(), used);
    }
}

// A block under `@target::..` / `@build::..` conditions: the parser starts its span at the
// `@`. Target selection keeps an active one as a plain Block, so the source is the only mark.
bool condition_gated_block(const Source& source, const Stmt& st) {
    return st.kind == Stmt::Block && st.span.start < source.text.size() &&
           source.text[st.span.start] == '@';
}

// Whether `st` diverges on every target: a gated block's `return` holds on this target
// only, so the code after it still runs on the others (no W0926 there).
bool stmt_terminates(const Source& source, const Stmt& st) {
    switch (st.kind) {
    case Stmt::Return:
    case Stmt::Break:
    case Stmt::Continue:
        return true;
    case Stmt::Block:
        if (st.range_for || st.for_in || condition_gated_block(source, st)) {
            return false;
        }
        return std::ranges::any_of(st.statements, [&](const S& inner) {
            return inner && stmt_terminates(source, *inner);
        });
    case Stmt::If:
        return st.body && st.otherwise && stmt_terminates(source, *st.body) &&
               stmt_terminates(source, *st.otherwise);
    case Stmt::Expression:
    case Stmt::Discard:
    case Stmt::Binding:
    case Stmt::Assign:
    case Stmt::Match:
        return st.expr && st.expr->terminates;
    default:
        return false;
    }
}

void add_pattern_binding_spans(const Source& source, const MatchArm& arm, std::string_view name,
                               Span& out_span) {
    // Pattern bindings lie between `arm.span.start` and `=>` inside `arm.span`.
    Span search = arm.span;
    if (search.end <= source.text.size() && search.start < search.end) {
        const std::string_view text = source.text;
        const size_t arrow = text.find("=>", search.start);
        if (arrow != std::string_view::npos && arrow < search.end) {
            search.end = arrow;
        }
    }
    out_span = find_ident_span(source, search, name);
}

bool literal_bound(const Expr& e) {
    if (e.kind == Expr::Unary && e.text == "-" && e.args.size() == 1) {
        return literal_bound(*e.args[0]);
    }
    return e.kind == Expr::Integer && e.literal == Expr::Literal::Number;
}

// The local a place expression is rooted at (`xs`, `s.items`, `*p`), else nullptr.
const Expr* root_name(const Expr* e) {
    while (e) {
        if (e->kind == Expr::Name) {
            return e;
        }
        if ((e->kind == Expr::Member || e->kind == Expr::Dereference || e->kind == Expr::Borrow ||
             e->kind == Expr::Index || e->kind == Expr::Length || e->kind == Expr::PlaceValue) &&
            !e->args.empty()) {
            e = e->args[0].get();
            continue;
        }
        return nullptr;
    }
    return nullptr;
}

// The local a non-literal simple bound reads (`n`, `s.n`, `xs.len()`, `b.len()`), else nullptr.
// A len call is rooted at its first argument, not at the call itself.
const Expr* bound_root(const Expr& e) {
    if (e.kind == Expr::Name || e.kind == Expr::Member) {
        return root_name(&e);
    }
    const bool len = e.kind == Expr::Length ||
                     ((e.kind == Expr::Call || e.kind == Expr::MethodCall) &&
                      (e.text == "len" || e.text.ends_with(".len")) && e.args.size() == 1);
    return len && !e.args.empty() ? root_name(e.args[0].get()) : nullptr;
}

// A bound the range form may evaluate once instead of per test: a literal, a local / field
// read, or a `len()` of one. Returns the root local name ("" for a literal), nullopt otherwise.
std::optional<std::string> simple_bound(const Expr& e) {
    if (literal_bound(e)) {
        return std::string{};
    }
    const auto* root = bound_root(e);
    return root ? std::optional<std::string>{root->text} : std::nullopt;
}

// Locals the body may change: assigned places, `&mut` borrows, method receivers.
struct Touched {
    std::vector<std::string> names;
    bool calls = false; // any call: an aliased bound (`&mut`, pointer) may change through it
    void add(const Expr* place) {
        if (const auto* root = root_name(place)) {
            names.push_back(root->text);
        }
    }
    bool has(std::string_view name) const {
        for (const auto& n : names) {
            if (n == name) {
                return true;
            }
        }
        return false;
    }
    void expr(const Expr* e) {
        if (!e) {
            return;
        }
        if (e->kind == Expr::Call || e->kind == Expr::MethodCall) {
            calls = true;
        }
        if ((e->kind == Expr::Borrow && e->text.starts_with("&mut")) ||
            (e->kind == Expr::RawAddress && e->text == "&raw mut") ||
            (e->kind == Expr::MethodCall && !e->args.empty())) {
            add(e->args[0].get());
        }
        for (const auto& a : e->args) {
            expr(a.get());
        }
        for (const auto& arm : e->arms) {
            expr(arm->guard.get());
            expr(arm->expr.get());
            stmt(arm->body.get());
        }
    }
    void stmt(const Stmt* st) {
        if (!st) {
            return;
        }
        if (st->kind == Stmt::Assign) {
            add(st->place.get());
        }
        expr(st->expr.get());
        expr(st->condition.get());
        expr(st->place.get());
        for (const auto& s : st->statements) {
            stmt(s.get());
        }
        stmt(st->body.get());
        stmt(st->otherwise.get());
        stmt(st->init.get());
        stmt(st->increment.get());
    }
};

std::vector<Span> merge_inactive_spans(const std::vector<Span>& spans) {
    std::vector<Span> out;
    out.reserve(spans.size());
    for (const Span s : spans) {
        if (s.start < s.end) {
            out.push_back(s);
        }
    }
    std::ranges::sort(out, [](Span a, Span b) { return a.start < b.start; });
    size_t write = 0;
    for (const Span s : out) {
        if (write == 0 || s.start > out[write - 1].end) {
            out[write++] = s;
        } else if (s.end > out[write - 1].end) {
            out[write - 1].end = s.end;
        }
    }
    out.resize(write);
    return out;
}

struct Linter {
    const Program& program;
    const Source& source;
    const SourceIndex& index;
    const std::unordered_set<const Function*>& conformance_fns;
    std::vector<Span> merged_inactive;
    std::vector<Diagnostic>& out;
    std::unordered_set<int> used_symbols;
    Span current_fn_span = {};

    bool is_inactive(Span s) const {
        if (s.start >= s.end || merged_inactive.empty()) {
            return false;
        }
        const auto it = std::upper_bound(merged_inactive.begin(), merged_inactive.end(), s.start,
                                         [](size_t pos, Span span) { return pos < span.start; });
        if (it == merged_inactive.begin()) {
            return false;
        }
        const Span prev = *(it - 1);
        return prev.start <= s.start && s.end <= prev.end;
    }

    bool used_in_inactive_block(std::string_view name) const {
        const auto it = index.code_words.find(name);
        if (it == index.code_words.end()) {
            return false;
        }
        for (const auto& s : it->second) {
            if (s.start >= current_fn_span.start && s.end <= current_fn_span.end &&
                is_inactive(s)) {
                return true;
            }
        }
        return false;
    }

    void emit(std::string code, std::string message, Span span,
              std::optional<std::string> fix = std::nullopt) {
        Diagnostic d;
        d.code = std::move(code);
        d.message = std::move(message);
        d.span = span;
        d.location = source.locate(d.span);
        d.fix = std::move(fix);
        out.push_back(std::move(d));
    }

    void counting_for(const Stmt& st) {
        const auto* init = st.init.get();
        const auto* cond = st.condition.get();
        const auto* step = st.increment.get();
        if (!init || !cond || !step || !st.body || init->kind != Stmt::Binding ||
            !init->mutable_binding || !init->expr || cond->kind != Expr::Binary ||
            (cond->text != "<" && cond->text != "<=") || cond->args.size() != 2 ||
            step->kind != Stmt::Assign || !step->place || !step->expr) {
            return;
        }
        const auto& name = init->name;
        const auto one = [](const Expr& e) {
            return e.kind == Expr::Integer && e.literal == Expr::Literal::Number && e.text == "1";
        };
        const auto named = [&](const Expr& e) { return e.kind == Expr::Name && e.text == name; };
        // `i += 1` (the checker makes its value `<place> + 1`) or `i = i + 1`.
        const auto& value = *step->expr;
        const bool plus_one = value.kind == Expr::Binary && value.text == "+" &&
                              value.args.size() == 2 && one(*value.args[1]);
        const bool steps_one = step->op == "+="  ? one(value) || plus_one
                               : step->op == "=" ? plus_one && named(*value.args[0])
                                                 : false;
        if (name.starts_with('$') || !named(*cond->args[0]) || !named(*step->place) || !steps_one) {
            return;
        }
        const auto& start = *init->expr;
        const auto& stop = *cond->args[1];
        const auto start_root = simple_bound(start);
        const auto stop_root = simple_bound(stop);
        if (!start_root || !stop_root) {
            return;
        }
        // D-C264: the range counts in the non-literal bound's type (both literal = i32), so
        // the rewrite keeps `i`'s type only when every non-literal bound already has it.
        const auto& type = init->type;
        if (!type.integer()) {
            return;
        }
        const bool start_literal = start_root->empty(), stop_literal = stop_root->empty();
        if (start_literal && stop_literal ? !(type == Type{"i32"})
                                          : (!start_literal && !(start.type == type)) ||
                                                (!stop_literal && !(stop.type == type))) {
            return;
        }
        Touched touched;
        touched.stmt(st.body.get());
        if (touched.has(name) || (!stop_literal && touched.has(*stop_root))) {
            return;
        }
        // A bound read through a mutable reference / pointer can change inside any call that
        // is handed the same reference (`bump(p)` with `p.n`), which the names above miss.
        if (!stop_literal) {
            const auto* root = bound_root(stop);
            if (!root) {
                return;
            }
            const auto& root_type = root->type;
            if (root_type.pointer() || (touched.calls && (root_type.contains_mutable_borrow() ||
                                                          root_type.contains_ref_struct()))) {
                return;
            }
        }
        // The head's parentheses: `(` after `for` (a label comes before it), `)` before the body.
        const auto open = source.text.find('(', st.span.start);
        const auto body = st.body->span.start;
        if (open == std::string::npos || body > source.text.size() || open >= body) {
            return;
        }
        auto close = source.text.rfind(')', body);
        if (close == std::string::npos || close <= open) {
            return;
        }
        const auto first = text_of(source, start.span), last = text_of(source, stop.span);
        if (first.empty() || last.empty()) {
            return;
        }
        std::string fix = "(";
        fix.append(name).append(" in ").append(first);
        fix.append(cond->text == "<=" ? "..=" : "..").append(last).append(")");
        emit("W0920", "counting `for` loop: write `for " + fix + "`", {open, close + 1}, fix);
    }

    void check_unused_binding(std::string_view name, int symbol, Span stmt_span, Span id_span) {
        if (name.empty() || name[0] == '_' || name[0] == '$' || symbol < 0 ||
            used_symbols.contains(symbol) || used_in_inactive_block(name)) {
            return;
        }
        static constexpr std::initializer_list<std::string_view> kUnusedVarWords = {
            "unused", "keep",  "kept",        "guard", "raii",  "drop",
            "hold",   "alive", "placeholder", "todo",  "fixme", "debug",
        };
        if (has_intentional_comment(source, index, stmt_span, "W0923", "unused_variable",
                                    kUnusedVarWords)) {
            return;
        }
        std::optional<std::string> fix;
        if (text_of(source, id_span) == name) {
            fix = "_" + std::string(name);
        }
        emit("W0923", "unused variable `" + std::string(name) + "`", id_span, std::move(fix));
    }

    void check_lossy_cast(const Expr& e) {
        if (e.redundant_cast || e.dyn_interface != nullptr || e.args.size() != 1) {
            return;
        }
        const auto whole = text_of(source, e.span);
        if (whole.empty() || !contains_as_keyword(whole)) {
            return;
        }
        const Type& src = e.args[0]->type;
        const Type& dst = e.type;
        if (src.form == Type::Parameter || dst.form == Type::Parameter) {
            return;
        }
        if ((src.bits() == 0 && !src.pointer()) || (dst.bits() == 0 && !dst.pointer())) {
            return;
        }
        if (dst.integer() && expr_fits_integer(*e.args[0], dst.bits(), dst.signed_int())) {
            return;
        }
        std::string reason;
        if (src.integer() && dst.integer()) {
            const bool lossless =
                (src.signed_int() == dst.signed_int() && dst.bits() >= src.bits()) ||
                (!src.signed_int() && dst.signed_int() && dst.bits() > src.bits());
            if (lossless) {
                return;
            }
            if (dst.bits() < src.bits() && src.signed_int() != dst.signed_int()) {
                reason = "narrowing and sign-changing";
            } else if (dst.bits() < src.bits()) {
                reason = "narrowing";
            } else {
                reason = "sign-changing";
            }
        } else if (src.floating() && dst.integer()) {
            reason = "truncating float-to-integer";
        } else if (src.floating() && dst.floating() && dst.bits() < src.bits()) {
            reason = "narrowing float";
        } else if ((src.pointer() && dst.integer()) || (src.integer() && dst.pointer())) {
            reason = "pointer/integer";
        } else {
            return;
        }
        static constexpr std::initializer_list<std::string_view> kCastWords = {
            "truncat",    "wrap",  "lossy", "narrow",  "sign",   "clamped", "clamp", "bounded",
            "bounds",     "range", "fits",  "checked", "safe",   "safety",  "bit",   "reinterp",
            "provenance", "ffi",   "abi",   "c_int",   "c_size", "syscall", "win32", "posix",
        };
        if (has_intentional_comment(source, index, e.span, "W0925", "lossy_cast", kCastWords)) {
            return;
        }
        emit("W0925",
             reason + " cast `" + display_diagnostic_type(program, src) + " as " +
                 display_diagnostic_type(program, dst) + "`",
             e.span);
    }

    void check_discarded_error(const Expr& e) {
        if (e.args.empty()) {
            return;
        }
        Type scrut = e.args[0]->type;
        if (scrut.reference() && scrut.element) {
            scrut = *scrut.element;
        }
        if (scrut.form != Type::Result || !scrut.error || scrut.error->name == "void") {
            return;
        }
        static constexpr std::initializer_list<std::string_view> kDiscardErrWords = {
            "ignore",    "ignored",  "discard",  "best-effort", "best effort", "ok to fail",
            "non-fatal", "nonfatal", "fallback", "harmless",    "benign",      "suppress",
            "swallow",   "silent",   "shutdown", "cleanup",     "teardown",
        };
        for (const auto& arm : e.arms) {
            if (!arm || !arm->positional || (arm->variant != ".err" && arm->variant != "err")) {
                continue;
            }
            bool discarded = false;
            if (!arm->payload_patterns.empty() && arm->payload_patterns[0] &&
                arm->payload_patterns[0]->kind == MatchPattern::Kind::Wildcard) {
                discarded = true;
            } else if (arm->payload_patterns.empty() && arm->bindings.size() == 1) {
                const auto& b = arm->bindings[0];
                if (b == "_" || (b.size() > 1 && b[0] == '_' && arm->symbols.size() == 1 &&
                                 arm->symbols[0] >= 0 && !used_symbols.contains(arm->symbols[0]))) {
                    discarded = true;
                }
            }
            if (!discarded) {
                continue;
            }
            if (has_intentional_comment(source, index, arm->span, "W0928", "discarded_error",
                                        kDiscardErrWords) ||
                has_intentional_comment(source, index, e.span, "W0928", "discarded_error",
                                        kDiscardErrWords)) {
                continue;
            }
            emit("W0928",
                 "discarded error payload of type `" +
                     display_diagnostic_type(program, *scrut.error) +
                     "` without comment explaining why failure is safe to ignore",
                 arm->span);
        }
    }

    void stmt(const Stmt* st) {
        if (!st) {
            return;
        }
        if (st->kind == Stmt::For) {
            counting_for(*st);
        } else if (st->kind == Stmt::Binding && !st->destructure_end) {
            Span search = st->span;
            if (st->expr && st->expr->span.start > search.start &&
                st->expr->span.start < search.end) {
                search.end = st->expr->span.start;
            }
            if (!st->destructure_part) {
                const Span let_kw =
                    find_ident_span(source, search, st->mutable_binding ? "var" : "let");
                if (let_kw.end < search.end &&
                    text_of(source, let_kw) == (st->mutable_binding ? "var" : "let")) {
                    search.start = let_kw.end;
                }
            }
            check_unused_binding(st->name, st->symbol, st->span,
                                 find_ident_span(source, search, st->name));
        } else if (st->kind == Stmt::IfLet) {
            Span search = st->span;
            if (st->condition && st->condition->span.start > search.start &&
                st->condition->span.start < search.end) {
                search.end = st->condition->span.start;
            }
            const Span let_kw = find_ident_span(source, search, "let");
            if (let_kw.end < search.end && text_of(source, let_kw) == "let") {
                search.start = let_kw.end;
            }
            check_unused_binding(st->name, st->symbol, st->span,
                                 find_ident_span(source, search, st->name));
        } else if (st->kind == Stmt::Block && !st->range_for && !st->for_in) {
            static constexpr std::initializer_list<std::string_view> kUnreachWords = {
                "unreachable", "dead",  "stub",     "placeholder", "todo",
                "fixme",       "debug", "fallback", "defensive",   "exhaustive",
            };
            bool ended = false;
            for (const auto& s : st->statements) {
                if (!s || is_inactive(s->span)) {
                    continue;
                }
                if (ended) {
                    if (s->span.start < s->span.end && !s->destructure_end &&
                        !s->destructure_part &&
                        !has_intentional_comment(source, index, s->span, "W0926",
                                                 "unreachable_code", kUnreachWords)) {
                        emit("W0926", "unreachable code after diverging statement", s->span);
                    }
                    return;
                }
                stmt(s.get());
                if (stmt_terminates(source, *s)) {
                    ended = true;
                }
            }
            return;
        }
        for (const auto& s : st->statements) {
            stmt(s.get());
        }
        stmt(st->body.get());
        stmt(st->otherwise.get());
        stmt(st->init.get());
        stmt(st->increment.get());
        lambda(st->expr.get());
        lambda(st->condition.get());
        lambda(st->place.get());
    }
    // SO.2 slice 2: W0921, `x as T` where the argument / returned value already converts to T
    // (same type or lossless widening, D935); the fix is the operand alone.
    void redundant_cast(const Expr& e) {
        const auto operand = text_of(source, e.args[0]->span);
        const auto whole = text_of(source, e.span);
        if (operand.empty() || whole.empty()) {
            return;
        }
        emit("W0921",
             "redundant `as " + display_diagnostic_type(program, e.type) +
                 "`: the value already converts here",
             e.span, std::string(operand));
    }
    // Match arms hold statement bodies and pattern bindings.
    void lambda(const Expr* e) {
        if (!e) {
            return;
        }
        if (e->redundant_cast) {
            redundant_cast(*e);
        } else if (e->kind == Expr::Cast) {
            check_lossy_cast(*e);
        } else if (e->kind == Expr::Match) {
            check_discarded_error(*e);
        }
        if (e->count) {
            lambda(e->count.get());
        }
        for (const auto& arm : e->arms) {
            if (!arm) {
                continue;
            }
            for (size_t i = 0; i < arm->bindings.size() && i < arm->symbols.size(); ++i) {
                Span id_span = arm->span;
                add_pattern_binding_spans(source, *arm, arm->bindings[i], id_span);
                check_unused_binding(arm->bindings[i], arm->symbols[i], arm->span, id_span);
            }
            lambda(arm->guard.get());
            lambda(arm->expr.get());
            stmt(arm->body.get());
        }
        for (const auto& a : e->args) {
            lambda(a.get());
        }
    }

    static bool rv_entry_covered_by(const ReceiverView& view, const ReceiverViewEntry& entry) {
        for (const auto& allow : view.entries) {
            if (allow.field_indices.size() <= entry.field_indices.size() &&
                std::equal(allow.field_indices.begin(), allow.field_indices.end(),
                           entry.field_indices.begin()) &&
                (allow.exclusive || !entry.exclusive)) {
                return true;
            }
        }
        return false;
    }

    void check_receiver_view(const Function& f) {
        if (!f.public_symbol || !f.receiver_view_written || !f.exported_receiver_view.active ||
            !f.inferred_receiver_view.active ||
            f.receiver_view_span.end <= f.receiver_view_span.start) {
            return;
        }
        // Only suggest narrowing when the body itself respects the written view.
        for (const auto& used : f.inferred_receiver_view.entries) {
            if (!rv_entry_covered_by(f.exported_receiver_view, used)) {
                return;
            }
        }
        bool strictly_wider = false;
        for (const auto& allow : f.exported_receiver_view.entries) {
            if (!rv_entry_covered_by(f.inferred_receiver_view, allow)) {
                strictly_wider = true;
                break;
            }
        }
        if (!strictly_wider) {
            return;
        }
        static constexpr std::initializer_list<std::string_view> kReceiverViewWords = {
            "future", "compat", "reserved", "api", "contract", "interface", "stable", "keep",
        };
        if (has_intentional_comment(source, index, f.receiver_view_span, "W0929", "receiver_view",
                                    kReceiverViewWords, f.doc) ||
            has_intentional_comment(source, index, f.span, "W0929", "receiver_view",
                                    kReceiverViewWords, f.doc)) {
            return;
        }
        const std::string narrowed = format_receiver_view(program, f, f.inferred_receiver_view);
        if (narrowed.empty()) {
            return;
        }
        emit("W0929",
             "receiver view is wider than needed by method body; narrow to `" + narrowed + "`",
             f.receiver_view_span, narrowed);
    }

    void check_function(const Function& f) {
        if (f.instance || f.poisoned || f.partial_body) {
            return;
        }
        current_fn_span = f.span;
        check_receiver_view(f);
        used_symbols.clear();
        collect_used_symbols_stmt(f.body.get(), used_symbols);

        const bool skip_params =
            f.builtin || f.default_body_template || f.c_abi != Function::CAbi::None ||
            !f.destructor_target.empty() || f.conformance_statement.has_value() ||
            !f.also_implements.empty() || f.conformance_qualifier.has_value() ||
            f.has_default_body || f.bound_interface != nullptr || f.dyn_interface != nullptr ||
            f.async_body != nullptr || conformance_fns.contains(&f);
        if (!skip_params && f.body) {
            static constexpr std::initializer_list<std::string_view> kUnusedParamWords = {
                "unused", "ignored", "ignore",      "callback", "abi",  "signature", "interface",
                "trait",  "stub",    "placeholder", "reserved", "todo", "fixme",     "future",
            };
            for (const auto& p : f.parameters) {
                if (p.name.empty() || p.name == "self" || p.name[0] == '_' || p.name[0] == '$' ||
                    p.symbol < 0 || used_symbols.contains(p.symbol) ||
                    used_in_inactive_block(p.name)) {
                    continue;
                }
                if (has_intentional_comment(source, index, p.span, "W0924", "unused_parameter",
                                            kUnusedParamWords, f.doc)) {
                    continue;
                }
                const Span id_span = find_ident_span(source, p.span, p.name);
                std::optional<std::string> fix;
                if (text_of(source, id_span) == p.name) {
                    fix = "_" + p.name;
                }
                emit("W0924", "unused parameter `" + p.name + "`", id_span, std::move(fix));
            }
        }
        stmt(f.body.get());
    }
};

void dead_items(const Unit& unit, const SourceIndex& index,
                const std::unordered_set<const Function*>& conformance_fns,
                std::vector<Diagnostic>& out) {
    const Source& source = *unit.source;
    const auto has_external_use = [&](std::string_view name, Span item_span) {
        std::string_view short_name = name;
        if (const size_t dot = name.rfind('.'); dot != std::string_view::npos) {
            short_name = name.substr(dot + 1);
        }
        const auto it = index.code_words.find(short_name);
        if (it == index.code_words.end()) {
            return false;
        }
        for (const auto& ref_span : it->second) {
            if (ref_span.end <= item_span.start || ref_span.start >= item_span.end) {
                return true;
            }
        }
        return false;
    };

    static constexpr std::initializer_list<std::string_view> kDeadWords = {
        "dead",   "unused",     "keep", "kept",  "future", "planned", "reserved", "debug",
        "helper", "diagnostic", "todo", "fixme", "test",   "ffi",     "abi",      "linker",
    };

    for (const auto& f : unit.module.functions) {
        if (f.public_symbol || f.package_only || f.name == "main" || f.name.empty() ||
            f.name[0] == '_' || f.name[0] == '$' || f.test || f.bench || f.panic_hook ||
            f.c_abi != Function::CAbi::None || !f.destructor_target.empty() ||
            f.conformance_statement.has_value() || !f.also_implements.empty() ||
            f.conformance_qualifier.has_value() || f.has_default_body || f.default_body_template ||
            f.closure || f.instance || f.builtin || f.async_body != nullptr || f.poisoned ||
            f.placeholder || f.partial_body || conformance_fns.contains(&f) ||
            unit.module.is_std_only(f.name) || unit.module.is_pkg_only(f.name)) {
            continue;
        }
        if (has_external_use(f.name, f.span) ||
            has_intentional_comment(source, index, f.span, "W0927", "dead_code", kDeadWords,
                                    f.doc)) {
            continue;
        }
        Diagnostic d;
        d.code = "W0927";
        d.message = "unused private function `" + f.name + "`";
        d.span = find_decl_name_span(source, f.span, f.name, "fn");
        d.location = source.locate(d.span);
        out.push_back(std::move(d));
    }

    for (const auto& c : unit.module.constants) {
        if (c.public_symbol || c.name.empty() || c.name[0] == '_' || c.name[0] == '$' ||
            c.poisoned || c.placeholder || unit.module.is_std_only(c.name) ||
            unit.module.is_pkg_only(c.name)) {
            continue;
        }
        if (has_external_use(c.name, c.span) ||
            has_intentional_comment(source, index, c.span, "W0927", "dead_code", kDeadWords,
                                    c.doc)) {
            continue;
        }
        Diagnostic d;
        d.code = "W0927";
        d.message = "unused private constant `" + c.name + "`";
        d.span = find_decl_name_span(source, c.span, c.name, "const");
        d.location = source.locate(d.span);
        out.push_back(std::move(d));
    }

    for (const auto& g : unit.module.globals) {
        if (g.public_symbol || g.c_extern || g.name.empty() || g.name[0] == '_' ||
            g.name[0] == '$' || g.poisoned || unit.module.is_std_only(g.name) ||
            unit.module.is_pkg_only(g.name)) {
            continue;
        }
        if (has_external_use(g.name, g.span) ||
            has_intentional_comment(source, index, g.span, "W0927", "dead_code", kDeadWords,
                                    g.doc)) {
            continue;
        }
        Diagnostic d;
        d.code = "W0927";
        d.message = "unused private global `" + g.name + "`";
        d.span = find_decl_name_span(source, g.span, g.name, g.is_static ? "static" : "");
        d.location = source.locate(d.span);
        out.push_back(std::move(d));
    }
}

} // namespace

namespace {
// D1105: W0922, an explicit `import` whose binding the module never names. Conservative (no
// false positives): a binding counts as used when its name appears as a word anywhere after
// the import header (bodies, types, comments and doc links, string and interpolation text,
// and every inactive `@target` block, which the check never saw), except right after a `.`
// (a member), or when a method resolved through the imported module (an impl or conformance
// statement there, `Unit::implicit_import_uses`). `pub import` re-exports are never flagged.
// The scan runs only when linting, so builds pay nothing.
void collect_linked_modules_stmt(const Stmt* st, std::unordered_set<std::string_view>& out);

void collect_linked_modules_expr(const Expr* e, std::unordered_set<std::string_view>& out) {
    if (!e) {
        return;
    }
    std::string_view link = e->link_name.str();
    for (const std::string_view prefix : {"crux_fn_", "crux_const_", "crux_static_"}) {
        if (link.starts_with(prefix)) {
            link.remove_prefix(prefix.size());
            if (const size_t dollar = link.find('$'); dollar != std::string_view::npos) {
                out.insert(link.substr(0, dollar));
            }
            break;
        }
    }
    collect_linked_modules_expr(e->count.get(), out);
    for (const auto& a : e->args) {
        collect_linked_modules_expr(a.get(), out);
    }
    for (const auto& arm : e->arms) {
        if (arm) {
            collect_linked_modules_expr(arm->guard.get(), out);
            collect_linked_modules_expr(arm->expr.get(), out);
            collect_linked_modules_stmt(arm->body.get(), out);
        }
    }
}

void collect_linked_modules_stmt(const Stmt* st, std::unordered_set<std::string_view>& out) {
    if (!st) {
        return;
    }
    collect_linked_modules_expr(st->expr.get(), out);
    collect_linked_modules_expr(st->condition.get(), out);
    collect_linked_modules_expr(st->place.get(), out);
    collect_linked_modules_stmt(st->init.get(), out);
    collect_linked_modules_stmt(st->increment.get(), out);
    collect_linked_modules_stmt(st->body.get(), out);
    collect_linked_modules_stmt(st->otherwise.get(), out);
    for (const auto& s : st->statements) {
        collect_linked_modules_stmt(s.get(), out);
    }
}

void unused_imports(const Program& program, const Unit& unit, std::vector<Diagnostic>& out) {
    const auto& text = unit.source->text;
    const auto& imports = unit.module.imports;
    // Written imports only: the parser's own (`$io`, `$Range`) and the CLI's test-module
    // imports carry no or borrowed spans.
    const auto written = [&](const Import& import) {
        return !import.alias.empty() && import.alias.front() != '$' &&
               !import.alias.starts_with("__crux") && import.span.start < import.span.end &&
               import.span.end <= text.size();
    };
    size_t header = 0;
    for (const auto& import : imports) {
        if (written(import)) {
            header = std::max(header, import.span.end);
        }
    }
    if (header == 0) {
        return;
    }
    std::unordered_set<std::string_view> named;
    const std::string_view all(text);
    for (size_t i = header; i < all.size();) {
        if (!word_byte(all[i])) {
            ++i;
            continue;
        }
        const size_t start = i;
        while (i < all.size() && word_byte(all[i])) {
            ++i;
        }
        if (std::isdigit(static_cast<unsigned char>(all[start])) || all[start - 1] == '.') {
            continue;
        }
        named.insert(all.substr(start, i - start));
    }
    std::unordered_set<std::string_view> linked_modules;
    for (const auto& f : unit.module.functions) {
        if (!f.instance && !f.poisoned) {
            collect_linked_modules_stmt(f.body.get(), linked_modules);
        }
    }
    for (const auto& c : unit.module.constants) {
        collect_linked_modules_expr(c.expr.get(), linked_modules);
    }
    for (const auto& g : unit.module.globals) {
        collect_linked_modules_expr(g.initializer.get(), linked_modules);
    }
    const auto implicit = [&](size_t dependency) {
        const auto& dep_mod = program.units[dependency]->module;
        return linked_modules.contains(dep_mod.name) ||
               std::ranges::find(unit.implicit_import_uses, &dep_mod) !=
                   unit.implicit_import_uses.end();
    };
    for (const auto& import : imports) {
        if (import.public_symbol || !written(import) || named.contains(import.alias)) {
            continue;
        }
        if (const auto module = unit.imports.find(import.alias);
            module != unit.imports.end() &&
            (implicit(module->second) ||
             // The import may be what links the module's C exports into the program.
             std::ranges::any_of(
                 program.units[module->second]->module.functions,
                 [](const Function& f) { return f.c_abi == Function::CAbi::Export; }))) {
            continue;
        }
        if (const auto symbol = unit.imported_symbols.find(import.alias);
            symbol != unit.imported_symbols.end() && implicit(symbol->second.unit)) {
            continue;
        }
        std::string spelled;
        for (const char c : import.path) {
            spelled += c == '.' ? std::string("::") : std::string(1, c);
        }
        Diagnostic d;
        d.code = "W0922";
        d.message = "unused import `" + spelled + "`";
        if (import.alias != spelled.substr(spelled.rfind(':') + 1)) {
            d.message += " (as `" + import.alias + "`)";
        }
        d.span = import.span;
        d.location = unit.source->locate(d.span);
        // A flat import declaration goes whole; one name of a group has no fix (D1105).
        // (A flat import's span is its whole declaration, through the `;`.)
        if (all[import.span.end - 1] == ';') {
            d.fix = std::string{};
        }
        out.push_back(std::move(d));
    }
}
} // namespace
std::vector<Diagnostic> lint(const Program& program, const Source* only) {
    std::vector<Diagnostic> out;
    if (program.units.empty()) {
        return out;
    }
    const auto& package = program.units[0]->package_id;
    std::unordered_set<const Function*> conformance_fns;
    for (const auto& entry : program.conformance_methods) {
        if (entry.second.first) {
            conformance_fns.insert(entry.second.first);
        }
    }
    for (const auto& unit : program.units) {
        if (unit->package_id != package || (only && unit->source != only) ||
            (unit->shipped_std && !program.units[0]->shipped_std)) {
            continue;
        }
        SourceIndex index;
        scan_source(unit->source->text, index);
        Linter linter{program,
                      *unit->source,
                      index,
                      conformance_fns,
                      merge_inactive_spans(unit->inactive_spans),
                      out,
                      {}};
        for (const auto& f : unit->module.functions) {
            linter.check_function(f);
        }
        for (const auto& c : unit->module.constants) {
            linter.lambda(c.expr.get());
        }
        for (const auto& g : unit->module.globals) {
            linter.lambda(g.initializer.get());
        }
        // The shipped std is linted only when it is the package being checked.
        unused_imports(program, *unit, out);
        dead_items(*unit, index, conformance_fns, out);
    }
    return out;
}

} // namespace crux
