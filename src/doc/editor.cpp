#include "doc/editor.hpp"

#include <algorithm>
#include <optional>
#include <vector>

namespace crux::doc {
namespace {
std::string_view trim(std::string_view text) {
    auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) {
        return {};
    }
    auto last = text.find_last_not_of(" \t\r\n");
    return text.substr(first, last - first + 1);
}

// `{@link path label}` inner text (after `{@link`, before `}`) -> editor text.
std::string link_label(std::string_view inner) {
    inner = trim(inner);
    auto split = inner.find_first_of(" \t");
    if (split == std::string_view::npos) {
        return "`" + std::string(inner) + "`";
    }
    return std::string(trim(inner.substr(split)));
}

void section(std::string& out, std::string_view title, const std::string& text) {
    out += out.empty() ? "" : "\n\n";
    out += "**";
    out += title;
    out += "**";
    if (!text.empty()) {
        out += ' ';
        out += text;
    }
}

void list(std::string& out, std::string_view title, const std::vector<std::string>& items) {
    if (items.empty()) {
        return;
    }
    section(out, title, "");
    out += '\n';
    for (const auto& item : items) {
        out += "\n- ";
        out += item;
    }
}
} // namespace

std::string link_text(std::string_view body) {
    std::string out;
    bool fence = false, code = false;
    for (size_t line = 0; line <= body.size();) {
        size_t end = std::min(body.find('\n', line), body.size());
        auto row = body.substr(line, end - line);
        auto stripped = trim(row);
        if (stripped.starts_with("```")) {
            fence = !fence;
            code = false;
        } else if (stripped.empty()) {
            code = false;
        }
        const bool live = !fence && !stripped.starts_with("```");
        for (size_t at = 0; at < row.size();) {
            size_t open = live ? row.find("{@link", at) : std::string_view::npos;
            if (open == std::string_view::npos) {
                for (char c : row.substr(at)) {
                    code = code != (live && c == '`');
                }
                out += row.substr(at);
                break;
            }
            for (char c : row.substr(at, open - at)) {
                code = code != (c == '`');
            }
            out += row.substr(at, open - at);
            size_t start = open + 6;
            size_t close = row.find('}', start);
            bool spaced = start < row.size() && (row[start] == ' ' || row[start] == '\t');
            if (code || close == std::string_view::npos || !spaced) {
                out += "{@link";
                at = start;
                continue;
            }
            out += link_label(row.substr(start, close - start));
            at = close + 1;
        }
        if (end < body.size()) {
            out += '\n';
        }
        line = end + 1;
    }
    return out;
}

std::string plain_text(std::string_view text) {
    const std::string linked = link_text(text);
    std::string out;
    bool code = false;
    size_t label_end = std::string::npos, target_end = std::string::npos;
    for (size_t at = 0; at < linked.size(); ++at) {
        const char c = linked[at];
        if (at == label_end) { // `](target)` of a link whose label was just copied
            at = target_end;
            label_end = target_end = std::string::npos;
            continue;
        }
        if (c == '`') {
            code = !code;
            continue;
        }
        if (!code && c == '*') {
            continue;
        }
        if (!code && c == '[' && label_end == std::string::npos) {
            const size_t close = linked.find(']', at + 1);
            if (close != std::string::npos && close + 1 < linked.size() &&
                linked[close + 1] == '(') {
                const size_t paren = linked.find(')', close + 2);
                if (paren != std::string::npos) {
                    label_end = close;
                    target_end = paren;
                    continue;
                }
            }
        }
        out += c == '\n' || c == '\r' ? ' ' : c;
    }
    return out;
}

std::string tag_line(std::string_view text) {
    std::string folded;
    for (size_t line = 0; line <= text.size();) {
        size_t end = std::min(text.find('\n', line), text.size());
        auto part = trim(text.substr(line, end - line));
        if (!part.empty()) {
            folded += folded.empty() ? "" : " ";
            folded += part;
        }
        line = end + 1;
    }
    return link_text(folded);
}

std::string editor_markdown(const DocComment& comment) {
    std::string out = link_text(trim(comment.body));
    std::vector<std::string> params, fails, see, examples;
    std::optional<std::string> returns, panics, deprecated, since;
    auto entry = [](const DocTag& tag) {
        auto text = tag_line(tag.text);
        if (tag.argument.empty()) {
            return text;
        }
        return "`" + tag.argument + "`" + (text.empty() ? "" : " " + text);
    };
    for (const auto& tag : comment.tags) {
        if (tag.name == "param") {
            params.push_back(entry(tag));
        } else if (tag.name == "fails") {
            fails.push_back(entry(tag));
        } else if (tag.name == "see") {
            see.push_back(tag.argument.find("://") != std::string::npos ? "<" + tag.argument + ">"
                                                                        : "`" + tag.argument + "`");
        } else if (tag.name == "example") {
            examples.emplace_back(trim(tag.text));
        } else if (tag.name == "returns") {
            returns = tag_line(tag.text);
        } else if (tag.name == "panics") {
            panics = tag_line(tag.text);
        } else if (tag.name == "deprecated") {
            deprecated = tag_line(tag.text);
        } else if (tag.name == "since") {
            since = tag_line(tag.text);
        }
    }
    auto single = [&](std::string_view title, const std::optional<std::string>& text) {
        if (text) {
            section(out, title, *text);
        }
    };
    list(out, "Parameters", params);
    single("Returns", returns);
    list(out, "Fails", fails);
    single("Panics", panics);
    single("Deprecated", deprecated);
    single("Since", since);
    if (!see.empty()) {
        std::string joined;
        for (const auto& item : see) {
            joined += (joined.empty() ? "" : ", ") + item;
        }
        section(out, "See", joined);
    }
    for (const auto& example : examples) {
        section(out, "Example", "");
        if (!example.empty()) {
            out += "\n\n";
            out += example;
        }
    }
    return out;
}

} // namespace crux::doc
