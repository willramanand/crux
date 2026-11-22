#include "text_scan.hpp"

namespace crux::lsp {
namespace {
bool word_start(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}
bool word_char(char c) {
    return word_start(c) || (c >= '0' && c <= '9');
}
char closer_of(char open) {
    return open == '(' ? ')' : open == '[' ? ']' : '}';
}
// A stray or mismatched closer looks this far down the open frames for its opener; deeper
// means it is ignored (bounds the work on `{{{{...)))))` text).
constexpr size_t closer_search_depth = 16;
} // namespace

const ScanToken* TextScan::token_at(size_t offset) const {
    auto at = std::partition_point(tokens.begin(), tokens.end(), [&](const ScanToken& token) {
        return token.span.start < offset;
    });
    if (at == tokens.begin()) {
        return nullptr;
    }
    const auto& token = *--at;
    const bool extends = token.kind == ScanToken::LineComment || !token.closed;
    return offset < token.span.end || (extends && offset == token.span.end) ? &token : nullptr;
}

size_t TextScan::code_end_before(const std::string& text, size_t at, size_t floor) const {
    at = std::min(at, text.size());
    while (at > floor) {
        const char c = text[at - 1];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v') {
            --at;
            continue;
        }
        // A comment ending here (a line comment stops before its newline): step over it.
        auto after = std::partition_point(tokens.begin(), tokens.end(),
                                          [&](const ScanToken& t) { return t.span.start < at; });
        if (after == tokens.begin()) {
            break;
        }
        const auto& token = *--after;
        if (token.kind == ScanToken::String || token.span.end != at || token.span.start < floor) {
            break;
        }
        at = token.span.start;
    }
    return at;
}

TextScan scan_text(const std::string& text, const std::vector<size_t>& probes) {
    TextScan out;
    out.innermost.assign(probes.size(), -1);
    const size_t size = text.size();
    if (size >= TextScan::unclosed - 1) {
        out.truncated = true;
        out.innermost.assign(probes.size(), TextScan::unseen);
        out.cut_begin.assign(2, 0);
        return out;
    }
    struct Raw {
        int32_t frame;
        ScanCut cut;
    };
    std::vector<Raw> raw;
    std::vector<int32_t> stack;
    size_t probe = 0;
    size_t items = 0;
    std::optional<size_t> import_start;
    const auto top = [&] { return stack.empty() ? int32_t{-1} : stack.back(); };
    const auto settle = [&](size_t before) {
        while (probe < probes.size() && probes[probe] < before) {
            out.innermost[probe++] = top();
        }
    };
    const auto cut = [&](size_t end, size_t next, bool comma) {
        raw.push_back({top(), {static_cast<uint32_t>(end), static_cast<uint32_t>(next), comma}});
        ++items;
    };
    size_t i = 0;
    while (i < size) {
        if (items > max_scan_items) {
            out.truncated = true;
            break;
        }
        const char c = text[i];
        size_t next = i + 1;
        if (text.compare(i, 2, "//") == 0) {
            auto line = text.find('\n', i);
            next = line == std::string::npos ? size : line;
            auto end = next;
            if (end > i && text[end - 1] == '\r') {
                --end;
            }
            out.tokens.push_back({ScanToken::LineComment, {i, end}, true});
            ++items;
            settle(next);
        } else if (text.compare(i, 2, "/*") == 0) {
            const auto close = text.find("*/", i + 2);
            const bool closed = close != std::string::npos;
            next = closed ? close + 2 : size;
            out.tokens.push_back({ScanToken::BlockComment, {i, next}, closed});
            ++items;
            settle(next);
        } else if (c == '"') {
            size_t j = i + 1;
            while (j < size && text[j] != '"' && text[j] != '\n' && text[j] != '\r') {
                // An escape never takes the line break: the literal ends at the newline, as
                // in the lexer.
                const bool escape =
                    text[j] == '\\' && j + 1 < size && text[j + 1] != '\n' && text[j + 1] != '\r';
                j += escape ? 2 : 1;
            }
            j = std::min(j, size);
            const bool closed = j < size && text[j] == '"';
            next = closed ? j + 1 : j;
            out.tokens.push_back({ScanToken::String, {i, next}, closed});
            ++items;
            settle(next);
        } else if (c == '\'') {
            // A char literal ('"', '\'', '{'): skipped like the lexer's scan_char_literal, so the
            // quote / bracket inside opens nothing (c-debt-batch3). Unclosed on its line -> one
            // stray byte.
            size_t j = i + 1;
            while (j < size && text[j] != '\'' && text[j] != '\n' && text[j] != '\r') {
                j += text[j] == '\\' && j + 1 < size && text[j + 1] != '\n' ? 2 : 1;
            }
            next = j < size && text[j] == '\'' ? j + 1 : i + 1;
            settle(next);
        } else if (word_start(c) || (c >= '0' && c <= '9')) {
            size_t j = i;
            while (j < size && word_char(text[j])) {
                ++j;
            }
            next = j;
            settle(next);
            if (stack.empty() && !import_start && text.compare(i, j - i, "import") == 0 &&
                j - i == 6) {
                import_start = i;
            }
        } else {
            settle(next);
            if (c == '(' || c == '[' || c == '{') {
                out.frames.push_back({c, static_cast<uint32_t>(i), TextScan::unclosed, top()});
                stack.push_back(static_cast<int32_t>(out.frames.size() - 1));
                ++items;
            } else if (c == ')' || c == ']' || c == '}') {
                const size_t reach = std::min(stack.size(), closer_search_depth);
                for (size_t depth = 0; depth < reach; ++depth) {
                    auto& frame = out.frames[static_cast<size_t>(stack[stack.size() - 1 - depth])];
                    if (closer_of(frame.open) == c) {
                        frame.end = static_cast<uint32_t>(i);
                        stack.resize(stack.size() - 1 -
                                     depth); // unclosed inner frames stay open-ended
                        if (c == '}') {
                            cut(i + 1, i + 1, false); // the block ends a statement of its parent
                        }
                        break;
                    }
                }
            } else if (c == ';' || c == ',') {
                cut(i, i + 1, c == ',');
                if (c == ';' && stack.empty() && import_start) {
                    out.imports.push_back({*import_start, i + 1});
                    import_start.reset();
                }
            }
        }
        i = next;
    }
    if (out.truncated) {
        // Past the stop the frames are unknown: not "document level", which would let a caller
        // treat a probe deep inside unseen brackets as top-level text.
        std::fill(out.innermost.begin() + static_cast<std::ptrdiff_t>(probe), out.innermost.end(),
                  TextScan::unseen);
    } else {
        settle(SIZE_MAX);
    }
    if (import_start && !out.truncated) {
        out.imports.push_back({*import_start, size});
    }
    // Group the cuts by frame (stable: still in text order within a frame).
    out.cut_begin.assign(out.frames.size() + 2, 0);
    for (const auto& entry : raw) {
        ++out.cut_begin[static_cast<size_t>(entry.frame) + 2];
    }
    for (size_t f = 1; f < out.cut_begin.size(); ++f) {
        out.cut_begin[f] += out.cut_begin[f - 1];
    }
    out.sorted_cuts.resize(raw.size());
    std::vector<uint32_t> fill(out.cut_begin.begin(), out.cut_begin.end() - 1);
    for (const auto& entry : raw) {
        out.sorted_cuts[fill[static_cast<size_t>(entry.frame) + 1]++] = entry.cut;
    }
    return out;
}
} // namespace crux::lsp
