// textDocument/foldingRange and textDocument/selectionRange (editor-tooling-r3.md R3b.7, D236):
// syntax only, from the tolerant text scan, so they answer on text that does not parse and never
// wait for an analysis.
#include "server.hpp"
#include "text_scan.hpp"

namespace crux::lsp {
namespace {
bool blank(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}
bool identifier_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}
// The part of [start, end) without leading / trailing whitespace.
Span trimmed(const std::string& text, size_t start, size_t end) {
    end = std::min(end, text.size());
    start = std::min(start, end);
    while (start < end && blank(text[start])) {
        ++start;
    }
    while (end > start && blank(text[end - 1])) {
        --end;
    }
    return {start, end};
}
// The maximal whitespace runs of a text, so trimming a span is two binary searches however long the
// whitespace is (a client can send a document that is one huge blank frame).
class BlankRuns {
  public:
    explicit BlankRuns(const std::string& text) : size_(text.size()) {
        for (size_t i = 0; i < text.size();) {
            if (!blank(text[i])) {
                ++i;
                continue;
            }
            const auto start = i;
            while (i < text.size() && blank(text[i])) {
                ++i;
            }
            runs_.push_back({start, i});
        }
    }
    // The part of [start, end) without leading / trailing whitespace; same result as trimmed().
    Span trimmed(size_t start, size_t end) const {
        end = std::min(end, size_);
        start = std::min(start, end);
        if (const auto* run = covering(start); run != nullptr && start < end) {
            start = std::min(run->end, end);
        }
        if (end > start) {
            if (const auto* run = covering(end - 1); run != nullptr) {
                end = std::max(run->start, start);
            }
        }
        return {start, end};
    }

  private:
    // The run holding byte `at`, or null.
    const Span* covering(size_t at) const {
        const auto it =
            std::upper_bound(runs_.begin(), runs_.end(), at,
                             [](size_t value, const Span& run) { return value < run.start; });
        if (it == runs_.begin() || (it - 1)->end <= at) {
            return nullptr;
        }
        return &*(it - 1);
    }
    size_t size_;
    std::vector<Span> runs_;
};
struct Fold {
    size_t start, end;
    const char* kind; // null: a region
};
} // namespace

Json Server::folding_ranges(Document& document) {
    const auto& text = document.text;
    const LineIndex lines(text);
    const auto scan = scan_text(text);
    std::vector<Fold> folds;
    // Brackets that span lines. A closer that opens its own line stays visible.
    for (const auto& frame : scan.frames) {
        if (frame.end == TextScan::unclosed) {
            continue;
        }
        const auto first = lines.line_of(frame.start);
        auto last = lines.line_of(frame.end);
        if (last > first) {
            const auto begin = lines.line_start(last);
            const auto content = text.find_first_not_of(" \t", begin);
            if (content == frame.end) {
                --last;
            }
            if (last > first) {
                folds.push_back({first, last, nullptr});
            }
        }
    }
    // Block comments, and runs of whole-line `//` comments (`///` docs included).
    std::optional<std::pair<size_t, size_t>> run; // first / last line of the open run
    const auto flush = [&] {
        if (run && run->second > run->first) {
            folds.push_back({run->first, run->second, "comment"});
        }
        run.reset();
    };
    for (const auto& token : scan.tokens) {
        if (token.kind == ScanToken::String) {
            continue;
        }
        const auto first = lines.line_of(token.span.start);
        if (token.kind == ScanToken::BlockComment) {
            flush();
            const auto last = lines.line_of(token.span.end > 0 ? token.span.end - 1 : 0);
            if (token.closed && last > first) {
                folds.push_back({first, last, "comment"});
            }
            continue;
        }
        const bool whole_line =
            text.find_first_not_of(" \t", lines.line_start(first)) == token.span.start;
        if (!whole_line) {
            flush();
        } else if (run && first == run->second + 1) {
            run->second = first;
        } else {
            flush();
            run = {first, first};
        }
    }
    flush();
    // Consecutive `import` statements (only whitespace between them).
    for (size_t i = 0; i < scan.imports.size();) {
        size_t j = i;
        while (j + 1 < scan.imports.size() &&
               trimmed(text, scan.imports[j].end, scan.imports[j + 1].start).start ==
                   scan.imports[j + 1].start) {
            ++j;
        }
        const auto first = lines.line_of(scan.imports[i].start);
        const auto last = lines.line_of(std::max(scan.imports[j].start, scan.imports[j].end - 1));
        if (last > first) {
            folds.push_back({first, last, "imports"});
        }
        i = j + 1;
    }
    // One fold per start line (the longest), in line order.
    std::sort(folds.begin(), folds.end(), [](const Fold& a, const Fold& b) {
        return a.start != b.start ? a.start < b.start : a.end > b.end;
    });
    // Json only for the first max_folding_ranges folds: the cap bounds the work and memory, not
    // just the response, so a million one-line folds never build a million objects.
    auto result = Json::array();
    size_t previous = SIZE_MAX, total = 0;
    for (const auto& fold : folds) {
        if (fold.start == previous) {
            continue;
        }
        previous = fold.start;
        if (++total > max_folding_ranges) {
            continue;
        }
        auto item = Json::object()
                        .set("startLine", Json::number(static_cast<int64_t>(fold.start)))
                        .set("endLine", Json::number(static_cast<int64_t>(fold.end)));
        if (fold.kind) {
            item.set("kind", Json::string(fold.kind));
        }
        result.push(std::move(item));
    }
    if (total > max_folding_ranges) {
        ++stats.truncated_responses;
        show_message(2, "textDocument/foldingRange: " + std::to_string(total) +
                            " results, showing the first " + std::to_string(max_folding_ranges));
    }
    return result;
}

Json Server::selection_ranges(Document& document, const Json& params) const {
    const auto& text = document.text;
    const LineIndex lines(text);
    std::vector<size_t> offsets;
    for (const auto& position : params.get("positions")->items()) {
        // Positions were validated; a past-the-end one clamps to the text end, never to 0.
        offsets.push_back(
            std::min(lines.offset(&position, utf8).value_or(text.size()), text.size()));
    }
    auto sorted = offsets;
    std::sort(sorted.begin(), sorted.end());
    const auto scan = scan_text(text, sorted);
    const BlankRuns blanks(text);
    auto result = Json::array();
    for (const auto offset : offsets) {
        const auto rank = static_cast<size_t>(
            std::lower_bound(sorted.begin(), sorted.end(), offset) - sorted.begin());
        std::vector<Span> chain;
        // Each level must hold the one before it, and a level may not repeat.
        const auto push = [&](size_t start, size_t end, bool last_level = false) {
            if (start > end || chain.size() + (last_level ? 0 : 1) >= max_selection_levels) {
                return;
            }
            if (!chain.empty()) {
                const auto& inner = chain.back();
                if (start > inner.start || end < inner.end ||
                    (start == inner.start && end == inner.end)) {
                    return;
                }
            }
            chain.push_back({start, end});
        };
        // The text literal / comment under the cursor, else the word (empty: the cursor itself).
        if (const auto* token = scan.token_at(offset)) {
            size_t from = offset, to = offset;
            while (from > 0 && identifier_char(text[from - 1])) {
                --from;
            }
            while (to < token->span.end && identifier_char(text[to])) {
                ++to;
            }
            push(from, to);
            if (token->kind == ScanToken::String && token->closed) {
                push(token->span.start + 1, token->span.end - 1);
            }
            push(token->span.start, token->span.end);
        } else {
            size_t from = offset, to = offset;
            while (from > 0 && identifier_char(text[from - 1])) {
                --from;
            }
            while (to < text.size() && identifier_char(text[to])) {
                ++to;
            }
            push(from, to);
        }
        // Frames, innermost out: the segment (statement / argument / field) holding the
        // cursor, the text between the brackets, then the brackets themselves.
        const auto climb = [&](int32_t frame_id) {
            const bool document_level = frame_id < 0;
            const auto cuts = scan.cuts(frame_id);
            const auto here =
                std::lower_bound(cuts.begin(), cuts.end(), offset,
                                 [](const ScanCut& cut, size_t at) { return cut.end < at; });
            const auto index = static_cast<size_t>(here - cuts.begin());
            size_t open = 0, close = text.size();
            if (!document_level) {
                const auto& frame = scan.frames[static_cast<size_t>(frame_id)];
                open = frame.start + 1;
                close = frame.end == TextScan::unclosed ? text.size() : frame.end;
            }
            const auto begin = index > 0 ? std::max<size_t>(cuts[index - 1].next, open) : open;
            const auto end = index < cuts.size() ? std::min<size_t>(cuts[index].end, close) : close;
            const auto segment = blanks.trimmed(begin, end);
            push(segment.start, segment.end);
            if (!document_level) {
                const auto inner = blanks.trimmed(open, close);
                push(inner.start, inner.end);
                const auto& frame = scan.frames[static_cast<size_t>(frame_id)];
                push(frame.start, frame.end == TextScan::unclosed ? text.size() : frame.end + 1);
            }
        };
        // Once only the whole-document level is left to add, more frames cannot add a level: stop,
        // so a deep unclosed stack costs positions x levels, not positions x depth.
        for (auto frame = scan.innermost[rank];
             frame >= -1 && chain.size() + 1 < max_selection_levels;) {
            climb(frame);
            frame = frame < 0 ? -2 : scan.frames[static_cast<size_t>(frame)].parent;
        }
        push(0, text.size(), true);
        // Nested objects, outermost level first.
        Json parent;
        for (auto level = chain.rbegin(); level != chain.rend(); ++level) {
            auto node = Json::object().set("range", lines.range(*level, utf8));
            if (!parent.is_null()) {
                node.set("parent", std::move(parent));
            }
            parent = std::move(node);
        }
        result.push(std::move(parent));
    }
    return result;
}
} // namespace crux::lsp
