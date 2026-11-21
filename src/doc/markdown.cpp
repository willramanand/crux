#include "doc/markdown.hpp"

#include "utf8.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// A line-for-line port of scripts/build_manual.py's Converter: each function names the Python
// method it mirrors, and regexes are spelled out as scans with the same match rules (Python `\s`
// / `\w`; a non-ASCII byte counts as a word character, D322).
namespace crux::doc {
namespace {

struct Failure {
    size_t line;
    std::string message;
};

bool space(char c) {
    auto u = static_cast<unsigned char>(c);
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f' ||
           (u >= 0x1c && u <= 0x1f);
}

bool word(char c) {
    auto u = static_cast<unsigned char>(c);
    return u >= 0x80 || std::isalnum(u) || c == '_';
}

bool digit(char c) {
    return c >= '0' && c <= '9';
}

std::string_view lstrip(std::string_view text) {
    while (!text.empty() && space(text.front())) {
        text.remove_prefix(1);
    }
    return text;
}

std::string_view strip(std::string_view text) {
    text = lstrip(text);
    while (!text.empty() && space(text.back())) {
        text.remove_suffix(1);
    }
    return text;
}

std::vector<std::string_view> split_words(std::string_view text) {
    std::vector<std::string_view> words;
    size_t at = 0;
    while (at < text.size()) {
        while (at < text.size() && space(text[at])) {
            ++at;
        }
        size_t end = at;
        while (end < text.size() && !space(text[end])) {
            ++end;
        }
        if (end > at) {
            words.push_back(text.substr(at, end - at));
        }
        at = end;
    }
    return words;
}

// html.escape(text, quote)
std::string escape(std::string_view text, bool quote) {
    std::string out;
    out.reserve(text.size());
    for (char c : text) {
        switch (c) {
        case '&':
            out += "&amp;";
            break;
        case '<':
            out += "&lt;";
            break;
        case '>':
            out += "&gt;";
            break;
        case '"':
            out += quote ? "&quot;" : "\"";
            break;
        case '\'':
            out += quote ? "&#x27;" : "'";
            break;
        default:
            out += c;
        }
    }
    return out;
}

// Code point ranges (>= 0x80) Python's str.isprintable() rejects, sorted (D349).
constexpr std::array<uint32_t, 2> nonprintable[] = {
#include "doc/nonprintable.inc"
};

// Python repr() of a plain string, for error messages.
std::string repr(std::string_view text) {
    char quote =
        text.find('\'') != std::string_view::npos && text.find('"') == std::string_view::npos
            ? '"'
            : '\'';
    static constexpr char hex[] = "0123456789abcdef";
    std::string out(1, quote);
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        auto byte = static_cast<unsigned char>(c);
        if (byte >= 0x80) {
            // D349: a code point Python's isprintable() rejects escapes as `\xhh` / `\uhhhh` /
            // `\Uhhhhhhhh`; printable ones (and invalid bytes) pass through.
            const auto* bytes = reinterpret_cast<const unsigned char*>(text.data()) + i;
            const auto scalar = crux_utf8_decode(bytes, text.size() - i);
            if (scalar.width == 0) {
                out += c;
                continue;
            }
            const uint32_t cp = scalar.value;
            const auto* range = std::upper_bound(
                std::begin(nonprintable), std::end(nonprintable), cp,
                [](uint32_t value, const std::array<uint32_t, 2>& r) { return value < r[0]; });
            if (range != std::begin(nonprintable) && cp <= (*std::prev(range))[1]) {
                const int digits = cp < 0x100 ? 2 : cp < 0x10000 ? 4 : 8;
                out += digits == 2 ? "\\x" : digits == 4 ? "\\u" : "\\U";
                for (int shift = (digits - 1) * 4; shift >= 0; shift -= 4) {
                    out += hex[(cp >> shift) & 15];
                }
            } else {
                out.append(text.substr(i, scalar.width));
            }
            i += scalar.width - 1;
            continue;
        }
        if (c == '\\' || c == quote) {
            out += '\\';
            out += c;
        } else if (c == '\t') {
            out += "\\t";
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\r') {
            out += "\\r";
        } else if (byte < 0x20 || byte == 0x7f) {
            out += "\\x";
            out += hex[byte >> 4];
            out += hex[byte & 15];
        } else {
            out += c;
        }
    }
    return out + quote;
}

std::string without_marks(std::string_view text) {
    std::string out;
    for (char c : text) {
        if (c != '`' && c != '*') {
            out += c;
        }
    }
    return out;
}

// slug(): `[^a-z0-9]+` -> `-` on the lowercased text, `-` trimmed, empty -> "section".
std::string slug(std::string_view text) {
    std::string out;
    bool dash = false;
    for (char c : text) {
        auto lower = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if ((lower >= 'a' && lower <= 'z') || digit(lower)) {
            if (dash && !out.empty()) {
                out += '-';
            }
            dash = false;
            out += lower;
        } else {
            dash = true;
        }
    }
    return out.empty() ? "section" : out;
}

std::string html_name(std::string_view md_name) {
    return md_name == "README.md" ? "index.html"
                                  : std::string(md_name.substr(0, md_name.size() - 3)) + ".html";
}

bool raw_html(std::string_view text) {
    static constexpr std::array<std::string_view, 36> tags = {
        "a",   "abbr",    "b",   "blockquote", "br",  "code",   "details", "div",    "em",
        "h1",  "h2",      "h3",  "h4",         "h5",  "h6",     "hr",      "i",      "img",
        "kbd", "li",      "ol",  "p",          "pre", "script", "span",    "strong", "style",
        "sub", "summary", "sup", "table",      "td",  "th",     "tr",      "u",      "ul"};
    for (size_t at = text.find('<'); at != std::string_view::npos; at = text.find('<', at + 1)) {
        if (text.substr(at, 4) == "<!--") {
            return true;
        }
        size_t name = at + 1 + (at + 1 < text.size() && text[at + 1] == '/');
        for (auto tag : tags) {
            if (name + tag.size() >= text.size()) {
                continue;
            }
            bool same = true;
            for (size_t i = 0; i < tag.size(); ++i) {
                same = same && std::tolower(static_cast<unsigned char>(text[name + i])) == tag[i];
            }
            char next = text[name + tag.size()];
            if (same && (space(next) || next == '/' || next == '>')) {
                return true;
            }
        }
    }
    return false;
}

// Converter.emphasis: `\*\*(?!\s)(.+?)(?<!\s)\*\*` -> strong, then
// `(?<![\w*])\*(?![\s*])(.+?)(?<![\s*])\*(?![\w*])` -> em.
// A closer test never looks at the opener, so once a scan from `i` finds none, no later opener
// can close either: `no_strong` / `no_em` stop the rescans that made `*a *a *a ...` quadratic.
std::string emphasis(std::string_view text) {
    std::string strong;
    bool no_strong = false, no_em = false;
    for (size_t i = 0; i < text.size();) {
        if (!no_strong && text.substr(i, 2) == "**" && i + 2 < text.size() && !space(text[i + 2])) {
            size_t j = i + 3;
            while (j + 1 < text.size() &&
                   !(text[j] == '*' && text[j + 1] == '*' && !space(text[j - 1]))) {
                ++j;
            }
            if (j + 1 < text.size()) {
                strong += "<strong>" + std::string(text.substr(i + 2, j - i - 2)) + "</strong>";
                i = j + 2;
                continue;
            }
            no_strong = true;
        }
        strong += text[i++];
    }
    std::string_view s = strong;
    auto closes = [&](size_t j) {
        return s[j] == '*' && !space(s[j - 1]) && s[j - 1] != '*' &&
               (j + 1 == s.size() || (!word(s[j + 1]) && s[j + 1] != '*'));
    };
    std::string out;
    for (size_t i = 0; i < s.size();) {
        if (!no_em && s[i] == '*' && (i == 0 || (!word(s[i - 1]) && s[i - 1] != '*')) &&
            i + 1 < s.size() && !space(s[i + 1]) && s[i + 1] != '*') {
            size_t j = i + 2;
            while (j < s.size() && !closes(j)) {
                ++j;
            }
            if (j < s.size()) {
                out += "<em>" + std::string(s.substr(i + 1, j - i - 1)) + "</em>";
                i = j + 1;
                continue;
            }
            no_em = true;
        }
        out += s[i++];
    }
    return out;
}

// Replaces `\0<n>\0` placeholders with held[n].
std::string unhold(std::string_view text, const std::vector<std::string>& held) {
    std::string out;
    for (size_t i = 0; i < text.size();) {
        if (text[i] == '\0') {
            size_t end = text.find('\0', i + 1);
            out += held[std::stoul(std::string(text.substr(i + 1, end - i - 1)))];
            i = end + 1;
        } else {
            out += text[i++];
        }
    }
    return out;
}

std::string hold(std::vector<std::string>& held, std::string html) {
    held.push_back(std::move(html));
    return '\0' + std::to_string(held.size() - 1) + '\0';
}

struct LinkMatch {
    std::string_view label, target;
    size_t end;
};

// The two forward scans of LINK_RE, answered without rescanning (a `[` run with no closing `]`, or
// `[a](bbbb[a](bbbb...` without a `)`, rescanned to the end of the text per `[`: quadratic).
// Memory is one index per `]` and per backtick, never a table per input byte.
// `close(i)` = where a label scan starting at `i` ends (first `]` outside a backtick pair; `npos` =
// none or an unpaired backtick): the nearest `]` or backtick at or after `i`, and a backtick
// answers with the memoized result of the scan from the next backtick on (`tick_close_`).
// `stop(i)` = first `)` or space at or after `i`: a binary search over their indexes, right for
// queries in any order (match_link asks at `close(pos + 1) + 2`, which can be smaller for a later
// `[` whose label scan ends inside an earlier one's backtick pair).
class LinkScan {
  public:
    explicit LinkScan(std::string_view text) {
        for (size_t i = 0; i < text.size(); ++i) {
            if (text[i] == ']') {
                closers_.push_back(i);
            } else if (text[i] == '`') {
                ticks_.push_back(i);
            }
            if (text[i] == ')' || space(text[i])) {
                stops_.push_back(i);
            }
        }
        tick_close_.assign(ticks_.size(), std::string_view::npos);
        for (size_t k = ticks_.size(); k-- > 0;) {
            tick_close_[k] =
                k + 1 < ticks_.size() ? close(ticks_[k + 1] + 1) : std::string_view::npos;
        }
    }

    size_t close(size_t from) const {
        auto closer = std::lower_bound(closers_.begin(), closers_.end(), from);
        auto tick = std::lower_bound(ticks_.begin(), ticks_.end(), from);
        const size_t closer_at = closer == closers_.end() ? std::string_view::npos : *closer;
        const size_t tick_at = tick == ticks_.end() ? std::string_view::npos : *tick;
        if (closer_at < tick_at) {
            return closer_at;
        }
        if (tick_at == std::string_view::npos) {
            return std::string_view::npos; // both npos: no `]` and no backtick left
        }
        return tick_close_[static_cast<size_t>(tick - ticks_.begin())];
    }

    size_t stop(size_t from) const {
        auto found = std::lower_bound(stops_.begin(), stops_.end(), from);
        return found == stops_.end() ? std::string_view::npos : *found;
    }

  private:
    std::vector<size_t> closers_, ticks_, tick_close_, stops_;
};

// LINK_RE `\[((?:[^\]`]|`[^`]*`)+)\]\(([^)\s]+)\)` anchored at `pos`.
std::optional<LinkMatch> match_link(std::string_view text, size_t pos, const LinkScan& scan) {
    const size_t at = scan.close(pos + 1);
    if (at == std::string_view::npos || at == pos + 1 || at + 1 >= text.size() ||
        text[at + 1] != '(') {
        return std::nullopt;
    }
    const size_t target = at + 2, stop = scan.stop(target);
    if (stop == target || stop >= text.size() || text[stop] != ')') {
        return std::nullopt;
    }
    return LinkMatch{text.substr(pos + 1, at - pos - 1), text.substr(target, stop - target),
                     stop + 1};
}

struct Marker {
    size_t indent;
    bool ordered;
    std::string_view rest;
};

// `^(\s*)([-*]|\d+\.)\s+(.*)$`
std::optional<Marker> match_marker(std::string_view line) {
    size_t at = 0;
    while (at < line.size() && space(line[at])) {
        ++at;
    }
    size_t indent = at;
    bool ordered = false;
    if (at < line.size() && (line[at] == '-' || line[at] == '*')) {
        ++at;
    } else if (at < line.size() && digit(line[at])) {
        while (at < line.size() && digit(line[at])) {
            ++at;
        }
        if (at >= line.size() || line[at] != '.') {
            return std::nullopt;
        }
        ++at, ordered = true;
    } else {
        return std::nullopt;
    }
    if (at >= line.size() || !space(line[at])) {
        return std::nullopt;
    }
    while (at < line.size() && space(line[at])) {
        ++at;
    }
    return Marker{indent, ordered, line.substr(at)};
}

class Converter {
  public:
    Converter(std::string_view text, const MarkdownOptions& options) : options_(options) {
        std::string normal;
        for (size_t i = 0; i < text.size(); ++i) {
            if (!(text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n')) {
                normal += text[i];
            }
        }
        for (size_t at = 0;;) {
            size_t end = normal.find('\n', at);
            lines_.push_back(normal.substr(at, end - at));
            if (end == std::string::npos) {
                break;
            }
            at = end + 1;
        }
    }

    std::string convert() {
        std::vector<std::string> out;
        for (size_t i = 0; i < lines_.size();) {
            std::string_view line = lines_[i];
            if (strip(line).empty()) {
                ++i;
            } else if (line.starts_with("```")) {
                i = code(out, i);
            } else if (line.starts_with('#')) {
                heading(out, line, i + 1);
                ++i;
            } else if (lstrip(line).starts_with('|')) {
                i = table(out, i);
            } else if (line.starts_with('>')) {
                i = quote(out, i);
            } else if (match_marker(line)) {
                i = list(out, i);
            } else {
                i = paragraph(out, i);
            }
        }
        if (options_.require_title && title_.empty()) {
            fail(1, "no `#` title");
        }
        std::string html;
        for (size_t i = 0; i < out.size(); ++i) {
            html += (i ? "\n" : "") + out[i];
        }
        return html;
    }

    std::string title_;

  private:
    [[noreturn]] static void fail(size_t line, std::string message) {
        // Internal control flow, caught in render_markdown; never escapes the module.
        throw Failure{line, std::move(message)}; // NOLINT(bugprone-std-exception-baseclass)
    }

    std::string plain_text(std::string_view text, size_t line) {
        if (text.find('\0') != std::string_view::npos) {
            fail(line, "NUL character in text");
        }
        if (text.find("![") != std::string_view::npos) {
            fail(line, "images are not supported");
        }
        if (raw_html(text)) {
            fail(line, "raw HTML is not supported");
        }
        return escape(text, false);
    }

    std::string inline_text(std::string_view text, size_t line) {
        size_t ticks = 0;
        for (char c : text) {
            ticks += c == '`';
        }
        if (ticks % 2) {
            fail(line, "unbalanced inline code backtick");
        }
        std::string out;
        std::vector<std::string> held;
        std::string buf;
        std::optional<LinkScan> scan; // built at the first `[`
        for (size_t pos = 0; pos < text.size();) {
            char c = text[pos];
            if (c == '`') {
                size_t end = text.find('`', pos + 1);
                if (end == std::string_view::npos) { // a link target took the pair's other half
                    fail(line, "unbalanced inline code backtick");
                }
                out += plain_text(buf, line);
                buf.clear();
                out += hold(held, "<code>" + escape(text.substr(pos + 1, end - pos - 1), false) +
                                      "</code>");
                pos = end + 1;
                continue;
            }
            if (c == '[' && !scan) {
                scan.emplace(text);
            }
            auto match = c == '[' ? match_link(text, pos, *scan) : std::nullopt;
            if (match) {
                if (buf.ends_with('!')) {
                    fail(line, "images are not supported");
                }
                out += plain_text(buf, line);
                buf.clear();
                auto label = inline_label(match->label, line);
                auto href = escape(link(match->target, line), true);
                std::string anchor = "<a href=\"";
                anchor += href;
                anchor += "\">";
                anchor += label;
                anchor += "</a>";
                out += hold(held, std::move(anchor));
                pos = match->end;
                continue;
            }
            buf += c;
            ++pos;
        }
        out += plain_text(buf, line);
        return unhold(emphasis(out), held);
    }

    std::string inline_label(std::string_view label, size_t line) {
        std::vector<std::string> held;
        std::string text;
        size_t index = 0;
        for (size_t at = 0;; ++index) {
            size_t end = label.find('`', at);
            auto part = label.substr(at, end == std::string_view::npos ? end : end - at);
            if (index % 2) {
                text += hold(held, "<code>" + escape(part, false) + "</code>");
            } else {
                text += plain_text(part, line);
            }
            if (end == std::string_view::npos) {
                break;
            }
            at = end + 1;
        }
        return unhold(emphasis(text), held);
    }

    std::string link(std::string_view target, size_t line) {
        if (target.starts_with("http://") || target.starts_with("https://") ||
            target.starts_with('#')) {
            return std::string(target);
        }
        auto hash = target.find('#');
        auto path = target.substr(0, hash);
        auto anchor = hash == std::string_view::npos ? std::string_view() : target.substr(hash + 1);
        if (!path.ends_with(".md")) {
            fail(line, "unsupported link target " + repr(target) +
                           " (only chapter .md paths, #anchors, http(s))");
        }
        if (!options_.known.contains(path)) {
            fail(line, "dangling chapter link " + repr(target));
        }
        return html_name(path) + (anchor.empty() ? "" : "#" + std::string(anchor));
    }

    void heading(std::vector<std::string>& out, std::string_view line, size_t line_no) {
        size_t level = 0;
        while (level < line.size() && line[level] == '#') {
            ++level;
        }
        auto rest = line.substr(level);
        if (level > 3 || rest.empty() || rest[0] != ' ') {
            fail(line_no, "bad heading (ATX `#` to `###` followed by a space)");
        }
        size_t lead = rest.find_first_not_of(' ');
        std::string_view text;
        if (lead == std::string_view::npos) {
            if (rest.size() < 2) {
                fail(line_no, "bad heading (ATX `#` to `###` followed by a space)");
            }
            text = " ";
        } else {
            text = rest.substr(lead);
            text = text.substr(0, text.find_last_not_of(' ') + 1);
        }
        if (level == 1) {
            if (!title_.empty()) {
                fail(line_no, "more than one `#` title");
            }
            title_ = without_marks(text);
        }
        auto base = slug(without_marks(text));
        auto ident = base;
        for (int n = 2; ids_.contains(ident); ++n) {
            ident = base + "-" + std::to_string(n);
        }
        ids_.insert(ident);
        auto tag = std::to_string(level);
        out.push_back("<h" + tag + " id=\"" + ident + "\">" + inline_text(text, line_no) + "</h" +
                      tag + ">");
    }

    static std::string badge(std::string_view info) {
        auto words = split_words(info);
        if (words.empty() || words[0] != "crux") {
            return "";
        }
        for (size_t at = info.find("expect-error="); at != std::string_view::npos;
             at = info.find("expect-error=", at + 1)) {
            size_t start = at + 13, end = start;
            while (end < info.size() && word(info[end])) {
                ++end;
            }
            if (end > start) {
                return "error " + std::string(info.substr(start, end - start));
            }
        }
        if (info.find("expect-panic") != std::string_view::npos) {
            return "run, panics";
        }
        auto has = [&](std::string_view w) {
            for (auto each : words) {
                if (each == w) {
                    return true;
                }
            }
            return false;
        };
        if (has("ignore")) {
            return "not run";
        }
        return has("run") ? "run" : "check";
    }

    size_t code(std::vector<std::string>& out, size_t i) {
        auto info = strip(std::string_view(lines_[i]).substr(3));
        size_t start = i + 1;
        std::string body;
        for (++i; i < lines_.size() && !lines_[i].starts_with("```"); ++i) {
            body += (i == start ? "" : "\n") + lines_[i];
        }
        if (i >= lines_.size()) {
            fail(start, "unterminated code fence");
        }
        auto mark = badge(info);
        std::string caption;
        if (!mark.empty()) {
            caption = "<div class=\"cap\"><span class=\"badge\">" + escape(mark, false) + "</span>";
            for (size_t at = info.find("file="); at != std::string_view::npos;
                 at = info.find("file=", at + 1)) {
                size_t end = at + 5;
                while (end < info.size() && !space(info[end])) {
                    ++end;
                }
                if ((at == 0 || !word(info[at - 1])) && end > at + 5) {
                    caption += " <span class=\"file\">" +
                               escape(info.substr(at + 5, end - at - 5), false) + "</span>";
                    break;
                }
            }
            caption += "</div>";
        }
        auto words = split_words(info);
        std::string cls = words.empty() ? "" : " class=\"lang-" + escape(words[0], true) + "\"";
        out.push_back("<div class=\"code\">" + caption + "<pre><code" + cls + ">" +
                      escape(body, false) + "</code></pre></div>");
        return i + 1;
    }

    static std::vector<std::string> cells(std::string_view row) {
        auto inner = row.size() >= 2 && row.ends_with('|')
                         ? row.substr(1, row.size() - 2)
                         : row.substr(std::min<size_t>(1, row.size()));
        std::vector<std::string> parts;
        std::string cur;
        bool tick = false;
        for (size_t index = 0; index < inner.size();) {
            char c = inner[index];
            if (c == '\\' && inner.substr(index + 1, 1) == "|") {
                cur += '|';
                index += 2;
                continue;
            }
            if (c == '`') {
                tick = !tick;
            }
            if (c == '|' && !tick) {
                parts.emplace_back(strip(cur));
                cur.clear();
            } else {
                cur += c;
            }
            ++index;
        }
        parts.emplace_back(strip(cur));
        return parts;
    }

    size_t table(std::vector<std::string>& out, size_t i) {
        std::vector<std::string_view> rows;
        size_t start = i;
        for (; i < lines_.size() && lstrip(lines_[i]).starts_with('|'); ++i) {
            rows.push_back(strip(lines_[i]));
        }
        auto separator = [](std::string_view row) {
            if (row.size() < 3 || row.front() != '|' || row.back() != '|') {
                return false;
            }
            for (char c : row.substr(1, row.size() - 2)) {
                if (!space(c) && c != ':' && c != '|' && c != '-') {
                    return false;
                }
            }
            return true;
        };
        if (rows.size() < 2 || !separator(rows[1])) {
            fail(start + 1, "table needs a header row and a `|---|` separator");
        }
        auto head = cells(rows[0]);
        std::string html = "<table><thead><tr>";
        for (const auto& cell : head) {
            html += "<th>" + inline_text(cell, start + 1) + "</th>";
        }
        out.push_back(html + "</tr></thead><tbody>");
        for (size_t offset = 2; offset < rows.size(); ++offset) {
            auto row = cells(rows[offset]);
            if (row.size() != head.size()) {
                fail(start + offset + 1, "table row has " + std::to_string(row.size()) +
                                             " cells, header has " + std::to_string(head.size()));
            }
            html = "<tr>";
            for (const auto& cell : row) {
                html += "<td>" + inline_text(cell, start + offset + 1) + "</td>";
            }
            out.push_back(html + "</tr>");
        }
        out.push_back("</tbody></table>");
        return i;
    }

    size_t quote(std::vector<std::string>& out, size_t i) {
        size_t start = i;
        std::string text;
        for (; i < lines_.size() && lines_[i].starts_with('>'); ++i) {
            text +=
                (i == start ? "" : " ") + std::string(strip(std::string_view(lines_[i]).substr(1)));
        }
        out.push_back("<blockquote class=\"note\"><p>" + inline_text(text, start + 1) +
                      "</p></blockquote>");
        return i;
    }

    size_t list(std::vector<std::string>& out, size_t i) {
        struct Item {
            size_t indent;
            bool ordered;
            std::string text;
            size_t line;
        };
        std::vector<Item> items;
        for (; i < lines_.size(); ++i) {
            std::string_view line = lines_[i];
            if (auto marker = match_marker(line)) {
                items.push_back(
                    {marker->indent, marker->ordered, std::string(marker->rest), i + 1});
            } else if (!strip(line).empty() && line.starts_with(' ') && !items.empty()) {
                items.back().text += " " + std::string(strip(line));
            } else {
                break;
            }
        }
        std::vector<std::pair<size_t, std::string>> stack;
        for (const auto& item : items) {
            std::string tag = item.ordered ? "ol" : "ul";
            while (!stack.empty() && item.indent < stack.back().first) {
                out.push_back("</li></" + stack.back().second + ">");
                stack.pop_back();
            }
            if (!stack.empty() && item.indent == stack.back().first) {
                out.push_back("</li>");
            } else if (stack.empty() || item.indent > stack.back().first) {
                out.push_back("<" + tag + ">");
                stack.emplace_back(item.indent, tag);
            }
            out.push_back("<li>" + inline_text(item.text, item.line));
        }
        while (!stack.empty()) {
            out.push_back("</li></" + stack.back().second + ">");
            stack.pop_back();
        }
        return i;
    }

    size_t paragraph(std::vector<std::string>& out, size_t i) {
        size_t start = i;
        std::string text;
        for (; i < lines_.size(); ++i) {
            std::string_view line = lines_[i];
            auto marker = match_marker(line);
            if (strip(line).empty() || line.starts_with("```") || line.starts_with('#') ||
                line.starts_with('>') || line.starts_with('|') || (marker && marker->indent == 0)) {
                break;
            }
            text += (i == start ? "" : " ") + std::string(strip(line));
        }
        out.push_back("<p>" + inline_text(text, start + 1) + "</p>");
        return i;
    }

    const MarkdownOptions& options_;
    std::vector<std::string> lines_;
    std::set<std::string> ids_;
};

} // namespace

Markdown render_markdown(std::string_view text, const MarkdownOptions& options) {
    Converter converter(text, options);
    Markdown result;
    try {
        result.html = converter.convert();
        result.title = converter.title_;
    } catch (const Failure& failure) {
        result.error = std::to_string(failure.line) + ": " + failure.message;
    }
    return result;
}

} // namespace crux::doc
