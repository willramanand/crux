#include "doc/doc_comment.hpp"

#include <algorithm>
#include <cstddef>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace crux::doc {
namespace {

bool is_doc_line(const std::string& text, const Trivia& trivia) {
    if (trivia.kind != Trivia::LineComment) {
        return false;
    }
    std::string_view line(text.data() + trivia.span.start, trivia.span.end - trivia.span.start);
    return line.starts_with("///") && !line.starts_with("////");
}

// Only spaces / tabs between the line start and `at`: a `///` after code on its line is a
// trailing comment, never the start of a block (it would document the next line's item). A UTF-8
// byte order mark at the file start is not code: `\xEF\xBB\xBF/// x` on line 1 starts a block.
bool starts_line(const std::string& text, size_t at) {
    while (at > 0 && (text[at - 1] == ' ' || text[at - 1] == '\t')) {
        --at;
    }
    return at == 0 || text[at - 1] == '\n' || (at == 3 && text.starts_with("\xEF\xBB\xBF"));
}

size_t newlines(const std::string& text, Span span) {
    return static_cast<size_t>(std::count(text.begin() + static_cast<std::ptrdiff_t>(span.start),
                                          text.begin() + static_cast<std::ptrdiff_t>(span.end),
                                          '\n'));
}

std::string_view trim_right(std::string_view text) {
    while (!text.empty() && (text.back() == '\r' || text.back() == ' ' || text.back() == '\t')) {
        text.remove_suffix(1);
    }
    return text;
}

std::string_view trim_left(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
        text.remove_prefix(1);
    }
    return text;
}

// Joins lines and drops leading / trailing blank lines.
std::string join(const std::vector<std::string_view>& lines) {
    size_t first = 0, last = lines.size();
    while (first < last && trim_left(lines[first]).empty()) {
        ++first;
    }
    while (last > first && trim_left(lines[last - 1]).empty()) {
        --last;
    }
    std::string out;
    for (size_t i = first; i < last; ++i) {
        if (i > first) {
            out += '\n';
        }
        out += lines[i];
    }
    return out;
}

bool is_tag_name_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

} // namespace

std::vector<DocBlock> doc_blocks(const std::string& text, const std::vector<Trivia>& trivia) {
    std::vector<DocBlock> blocks;
    for (size_t i = 0; i < trivia.size();) {
        if (!is_doc_line(text, trivia[i])) {
            ++i;
            continue;
        }
        DocBlock block{trivia[i].span, std::string::npos};
        size_t next = i + 1;
        if (!starts_line(text, trivia[i].span.start)) {
            blocks.push_back(block); // trailing `///`: documents nothing (W0701)
            i = next;
            continue;
        }
        // Extend over `///` lines one newline apart.
        while (next + 1 < trivia.size() && trivia[next].kind == Trivia::Whitespace &&
               newlines(text, trivia[next].span) == 1 &&
               trivia[next + 1].span.start == trivia[next].span.end &&
               is_doc_line(text, trivia[next + 1])) {
            block.span.end = trivia[next + 1].span.end;
            next += 2;
        }
        // Directly above a token: at most one newline of whitespace, then no further trivia.
        if (next < trivia.size() && trivia[next].kind == Trivia::Whitespace &&
            trivia[next].span.start == block.span.end && newlines(text, trivia[next].span) <= 1) {
            auto end = trivia[next].span.end;
            bool trivia_follows = next + 1 < trivia.size() && trivia[next + 1].span.start == end;
            if (!trivia_follows && end < text.size()) {
                block.target = end;
            }
        }
        blocks.push_back(block);
        i = next;
    }
    return blocks;
}

std::vector<Diagnostic> attach_doc_comments(const Source& source, const std::vector<Token>& tokens,
                                            const std::vector<Trivia>& trivia, Module& module) {
    // First-token offset -> the doc span of the item starting there.
    std::map<size_t, Span*> items;
    auto start_of = [&](Span name) {
        // Fields start at their name; a `pub` before it is the field's first token.
        auto it = std::lower_bound(tokens.begin(), tokens.end(), name.start,
                                   [](const Token& t, size_t at) { return t.span.start < at; });
        if (it != tokens.begin() && it != tokens.end() && it->span.start == name.start &&
            std::prev(it)->text == "pub") {
            return std::prev(it)->span.start;
        }
        return name.start;
    };
    if (!tokens.empty() && (tokens.front().text == "module" || !module.target_conditions.empty())) {
        items[tokens.front().span.start] = &module.doc;
    }
    for (auto& function : module.functions) {
        items[function.span.start] = &function.doc;
    }
    for (auto& constant : module.constants) {
        items[constant.span.start] = &constant.doc;
    }
    for (auto& alias : module.aliases) {
        items[alias.span.start] = &alias.doc;
    }
    for (auto& global : module.globals) {
        items[global.span.start] = &global.doc;
    }
    for (auto& structure : module.structures) {
        items[structure.span.start] = &structure.doc;
        for (auto& field : structure.fields) {
            items[start_of(field.span)] = &field.doc;
        }
    }
    for (auto& enumeration : module.enumerations) {
        items[enumeration.span.start] = &enumeration.doc;
        for (auto& variant : enumeration.variants) {
            items[variant.span.start] = &variant.doc;
            for (auto& field : variant.fields) {
                items[start_of(field.span)] = &field.doc;
            }
        }
    }
    // An interface, its requirements and its associated types (W0701 false positive fix).
    for (auto& interface : module.interfaces) {
        items[interface.span.start] = &interface.doc;
        for (auto& requirement : interface.requirements) {
            items[requirement.span.start] = &requirement.doc;
        }
        for (auto& type : interface.types) {
            // An associated type starts at `[ref] type` (AssociatedType::head); its span is the
            // name onward.
            items[type.head == std::string::npos ? type.span.start : type.head] = &type.doc;
        }
    }
    // H4.1b: a conformance statement (`ArrayList<T: Share> impl unsafe Share;` states its
    // invariant in the `///` above it, spec 12 rule 7).
    for (auto& conformance : module.conformances) {
        if (conformance.statement) {
            items[conformance.target_span.start] = &conformance.doc;
        }
    }
    std::vector<Diagnostic> warnings;
    for (const auto& block : doc_blocks(source.text, trivia)) {
        auto item = block.target == std::string::npos ? items.end() : items.find(block.target);
        if (item == items.end()) {
            Diagnostic warning{
                "W0701", "doc comment is not directly above an item", block.span, {}};
            warning.location = source.locate(block.span);
            warnings.push_back(std::move(warning));
            continue;
        }
        *item->second = block.span;
    }
    return warnings;
}

DocComment parse_doc_comment(std::string_view text, Span span) {
    DocComment out;
    std::vector<std::string_view> body;
    std::vector<std::string_view> tag_lines;
    bool in_fence = false;
    auto finish_tag = [&] {
        if (!out.tags.empty()) {
            out.tags.back().text = join(tag_lines);
        }
        tag_lines.clear();
    };
    size_t pos = span.start;
    while (pos < span.end) {
        auto end = std::min(text.find('\n', pos), static_cast<size_t>(span.end));
        auto full = text.substr(pos, end - pos);
        auto raw = trim_left(full);
        size_t line_start = pos + (full.size() - raw.size());
        pos = end + 1;
        if (!raw.starts_with("///")) {
            continue; // the whitespace between block lines
        }
        auto line = trim_right(raw.substr(3));
        size_t offset = line_start + 3;
        if (line.starts_with(' ')) {
            line.remove_prefix(1);
            ++offset;
        }
        auto stripped = trim_left(line);
        if (stripped.starts_with("```")) {
            in_fence = !in_fence;
        }
        bool tag =
            !in_fence && stripped.size() > 1 && stripped[0] == '@' && is_tag_name_char(stripped[1]);
        if (!tag) {
            (out.tags.empty() ? body : tag_lines).push_back(line);
            continue;
        }
        finish_tag();
        size_t name_end = 1;
        while (name_end < stripped.size() && is_tag_name_char(stripped[name_end])) {
            ++name_end;
        }
        DocTag next;
        next.name = std::string(stripped.substr(1, name_end - 1));
        size_t at = offset + static_cast<size_t>(line.size() - stripped.size());
        next.span = {at, at + stripped.size()};
        auto rest = trim_left(stripped.substr(name_end));
        if (next.name == "param" || next.name == "fails" || next.name == "see") {
            auto word_end = std::min(rest.find_first_of(" \t"), rest.size());
            next.argument = std::string(rest.substr(0, word_end));
            rest = trim_left(rest.substr(word_end));
        } else if (next.name == "example") {
            next.argument = std::string(rest);
            rest = {};
        }
        out.tags.push_back(std::move(next));
        tag_lines.push_back(rest);
    }
    finish_tag();
    out.body = join(body);
    out.summary = summary_of(out.body);
    return out;
}

std::string_view fence_info(std::string_view line) {
    line = trim_left(line);
    if (!line.starts_with("```")) {
        return {};
    }
    const size_t info_at = line.find_first_not_of('`');
    return info_at == std::string_view::npos ? std::string_view()
                                             : trim_left(trim_right(line.substr(info_at)));
}

bool crux_info(std::string_view info) {
    return info == "crux" || info.starts_with("crux ");
}

std::vector<DocExample> doc_examples(std::string_view text, Span span) {
    // stage: 0 = after `@example`, waiting for ```crux; 1 = in it; 2 = waiting for ```output;
    // 3 = in it; -1 = outside an example.
    std::vector<DocExample> out;
    std::vector<DocExample> pending;
    int stage = -1;
    bool in_fence = false;
    auto flush = [&] {
        if (stage >= 1) {
            out.push_back(std::move(pending.back()));
        }
        pending.clear();
        stage = -1;
    };
    size_t pos = span.start;
    while (pos < span.end) {
        auto end = std::min(text.find('\n', pos), static_cast<size_t>(span.end));
        auto full = text.substr(pos, end - pos);
        auto raw = trim_left(full);
        size_t line_start = pos + (full.size() - raw.size());
        pos = end + 1;
        if (!raw.starts_with("///")) {
            continue;
        }
        auto line = trim_right(raw.substr(3));
        if (line.starts_with(' ')) {
            line.remove_prefix(1);
        }
        auto stripped = trim_left(line);
        if (stripped.starts_with("```")) {
            in_fence = !in_fence;
            auto info = fence_info(stripped);
            if (stage == 0 && in_fence && crux_info(info)) {
                auto extra = trim_left(info.substr(4));
                auto& attrs = pending.back().attrs;
                attrs += attrs.empty() || extra.empty() ? "" : " ";
                attrs += extra;
                pending.back().fence = line_start;
                stage = 1;
            } else if (stage == 1 && !in_fence) {
                stage = 2;
            } else if (stage == 2 && in_fence && info == "output") {
                pending.back().output = "";
                stage = 3;
            } else if (stage == 3 && !in_fence) {
                flush();
            }
            continue;
        }
        if (!in_fence && stripped.size() > 1 && stripped[0] == '@' &&
            is_tag_name_char(stripped[1])) {
            flush();
            size_t name_end = 1;
            while (name_end < stripped.size() && is_tag_name_char(stripped[name_end])) {
                ++name_end;
            }
            if (stripped.substr(1, name_end - 1) == "example") {
                pending.push_back({std::string(trim_left(stripped.substr(name_end))), "", {}, 0});
                stage = 0;
            }
            continue;
        }
        if (stage == 1) {
            pending.back().code += std::string(line) + "\n";
        } else if (stage == 3) {
            *pending.back().output += std::string(line) + "\n";
        }
    }
    flush();
    return out;
}

std::string summary_of(std::string_view body) {
    std::string out;
    for (size_t i = 0; i < body.size(); ++i) {
        char c = body[i];
        if (c == '\n') {
            if (i + 1 < body.size() && body[i + 1] == '\n') {
                break; // paragraph end
            }
            out += ' ';
            continue;
        }
        out += c;
        if (c == '.' && (i + 1 == body.size() || body[i + 1] == ' ' || body[i + 1] == '\n')) {
            break;
        }
    }
    return out;
}

} // namespace crux::doc
