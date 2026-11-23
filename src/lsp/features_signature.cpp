// textDocument/signatureHelp (editor-tooling-r3.md R3b.7, D234): a lexical scan finds the call
// that holds the cursor and the argument it is in; the callee is resolved by the checker, from
// the document's own analysis, else from one probe analysis of the text with the call's
// arguments cut away (the call is closed there, so mid-edit text still resolves).
#include "doc/editor.hpp"
#include "docs.hpp"
#include "server.hpp"
#include "text_scan.hpp"

#include <algorithm>
#include <array>
#include <string_view>

namespace crux::lsp {
namespace {
bool identifier_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}
bool space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}
// Words that precede a parenthesis without calling anything.
constexpr std::array<std::string_view, 18> not_callees = {
    "if",   "while", "match", "return",  "else", "let",   "var",      "as",   "try",
    "move", "new",   "defer", "discard", "drop", "break", "continue", "true", "false"};
// The identifier a `(` at `open` applies to, unless it is a keyword's or a declaration's
// parameter list (`fn name(`).
std::optional<Span> callee_before(const std::string& text, size_t open) {
    size_t end = open;
    while (end > 0 && space(text[end - 1])) {
        --end;
    }
    size_t start = end;
    while (start > 0 && identifier_char(text[start - 1])) {
        --start;
    }
    if (start == end || (text[start] >= '0' && text[start] <= '9')) {
        return {};
    }
    const std::string_view word(text.data() + start, end - start);
    if (std::find(not_callees.begin(), not_callees.end(), word) != not_callees.end()) {
        return {};
    }
    size_t before = start;
    while (before > 0 && space(text[before - 1])) {
        --before;
    }
    if (before >= 2 && text.compare(before - 2, 2, "fn") == 0 &&
        (before == 2 || !identifier_char(text[before - 3]))) {
        return {};
    }
    return Span{start, end};
}
// The text with the call at `frame` closed and its arguments dropped. An unterminated call also
// closes the brackets above it and ends the statement; the rest of the cursor's line goes with
// the arguments. Empty when an unterminated call has no enclosing body.
std::string closed_call(const std::string& text, const TextScan& scan, int32_t frame,
                        size_t offset) {
    const auto& call = scan.frames[static_cast<size_t>(frame)];
    auto head = text.substr(0, call.start + 1);
    if (call.end != TextScan::unclosed) {
        return head + text.substr(call.end);
    }
    std::string closers;
    bool in_body = false;
    for (auto at = frame; at >= 0; at = scan.frames[static_cast<size_t>(at)].parent) {
        const auto open = scan.frames[static_cast<size_t>(at)].open;
        if (open == '{') {
            in_body = true;
            break;
        }
        closers += open == '(' ? ')' : ']';
    }
    if (!in_body) {
        return {};
    }
    // An open block above the call (`unsafe { poke(p, |` mid-edit: the file's last `}` closes
    // the block, so the fn body stays open) gets its `}` at the text end (c-debt-batch2).
    std::string tail;
    for (auto at = frame; at >= 0; at = scan.frames[static_cast<size_t>(at)].parent) {
        const auto& above = scan.frames[static_cast<size_t>(at)];
        if (above.open == '{' && above.end == TextScan::unclosed) {
            tail += "\n}";
        }
    }
    const auto line = text.find('\n', offset);
    return head + closers + ";" + (line == std::string::npos ? std::string{} : text.substr(line)) +
           tail;
}
// UTF-16 code units of the UTF-8 text between two byte offsets, advanced incrementally
// (label ranges come in order).
struct Utf16Cursor {
    const std::string& text;
    size_t byte = 0, units = 0;
    size_t advance(size_t to) {
        for (; byte < to && byte < text.size(); ++byte) {
            const auto c = static_cast<unsigned char>(text[byte]);
            if ((c & 0xc0) != 0x80) {
                units += c >= 0xf0 ? 2 : 1;
            }
        }
        return units;
    }
};
} // namespace

std::optional<CalleeTarget> function_at(const Program& program, const SymbolReference& reference) {
    if (reference.kind != SymbolReference::Function && reference.kind != SymbolReference::Method) {
        return {};
    }
    for (const auto& unit : program.units) {
        if (unit->source->path != reference.target) {
            continue;
        }
        for (const auto& item : unit->module.functions) {
            if (item.span.start <= reference.declaration.start &&
                reference.declaration.end <= item.span.end && item.destructor_target.empty() &&
                !item.placeholder) {
                return CalleeTarget{unit.get(), &item, reference.declaration};
            }
        }
    }
    return {};
}

Json Server::signature_help(Document& document, const Json& params) {
    const auto& text = document.text;
    const LineIndex lines(text);
    const auto at = lines.offset(params.get("position"), utf8);
    if (!at) {
        return {};
    }
    const size_t offset = *at;
    const auto scan = scan_text(text, {offset});
    if (scan.token_at(offset)) {
        return {}; // inside a comment or a text literal
    }
    // The innermost call: the nearest open `(` that follows an identifier.
    int32_t call = -1;
    Span callee;
    for (auto frame = scan.innermost[0]; frame >= 0;
         frame = scan.frames[static_cast<size_t>(frame)].parent) {
        const auto& candidate = scan.frames[static_cast<size_t>(frame)];
        if (candidate.open != '(') {
            continue;
        }
        if (const auto name = callee_before(text, candidate.start)) {
            call = frame;
            callee = *name;
            break;
        }
    }
    if (call < 0) {
        return {};
    }
    size_t active = 0;
    for (const auto& cut : scan.cuts(call)) {
        active += cut.comma && cut.end < offset ? 1 : 0;
    }
    // Callee: this document's analysis first (a complete call resolves there), then one probe
    // analysis of the closed call.
    const auto locate = [&](Analysis& analysis) -> std::optional<CalleeTarget> {
        if (!analysis.program || analysis.program->units.empty()) {
            return {};
        }
        const auto found = resolve_at(analysis, callee.start);
        return found ? function_at(*analysis.program, *found) : std::nullopt;
    };
    std::shared_ptr<Analysis> probed; // keeps `resolved` alive
    std::optional<CalleeTarget> resolved;
    if (auto* analysis = current(document)) {
        resolved = locate(*analysis);
    }
    if (!resolved) {
        auto closed = closed_call(text, scan, call, offset);
        if (!closed.empty()) {
            probed = probe(document, std::move(closed), callee.start); // on the worker (D212)
            if (probed) {
                resolved = locate(*probed);
            }
            stats.probe_hits += resolved ? 1 : 0;
        }
    }
    if (!resolved) {
        return {};
    }
    const auto& function = *resolved->function;
    // Label and the byte range of each parameter in it (display_function's layout).
    auto label = display_function(function);
    std::vector<std::pair<size_t, size_t>> ranges;
    size_t cursor = label.find('(');
    if (cursor != std::string::npos) {
        ++cursor;
        for (size_t i = 0; i < function.parameters.size(); ++i) {
            const auto& parameter = function.parameters[i];
            const auto shown = std::string(parameter.params ? "params " : "") +
                               std::string(parameter.mutable_binding ? "var " : "") +
                               parameter.name + ": " + display_type(parameter.type);
            cursor += i ? 2 : 0;
            if (label.compare(cursor, shown.size(), shown) != 0) {
                ranges.clear(); // the layout drifted; no parameter highlighting
                break;
            }
            ranges.push_back({cursor, cursor + shown.size()});
            cursor += shown.size();
        }
    }
    if (label.size() > max_signature_label_bytes) {
        size_t cut = max_signature_label_bytes;
        while (cut > 0 && (static_cast<unsigned char>(label[cut]) & 0xc0) == 0x80) {
            --cut;
        }
        label.resize(cut);
        label += "...";
        std::erase_if(ranges, [&](const auto& range) { return range.second > cut; });
    }
    // A method's receiver is not an argument of the call.
    size_t first_argument = 0;
    if (function.receiver && !ranges.empty()) {
        ranges.erase(ranges.begin());
        first_argument = 1;
    }
    // R5.8b (D615): a `params` parameter takes every argument from its position on.
    if (!ranges.empty() && ranges.size() + first_argument == function.parameters.size() &&
        function.parameters.back().params) {
        active = std::min(active, ranges.size() - 1);
    }
    Docs docs;
    const auto& text_of_owner = resolved->owner->source->text;
    const auto& comment = docs.comment(text_of_owner, resolved->declaration);
    auto parameters = Json::array();
    Utf16Cursor units{label};
    for (size_t i = 0; i < ranges.size(); ++i) {
        const auto [from, to] = ranges[i];
        const auto start = units.advance(from);
        const auto end = units.advance(to);
        auto parameter =
            Json::object().set("label", Json::array()
                                            .push(Json::number(static_cast<int64_t>(start)))
                                            .push(Json::number(static_cast<int64_t>(end))));
        // The parameter's `@param` text (D310): the client shows it for the active parameter.
        const auto& name = function.parameters[i + first_argument].name;
        const auto tag = std::find_if(comment.tags.begin(), comment.tags.end(), [&](const auto& t) {
            return t.name == "param" && t.argument == name;
        });
        if (tag != comment.tags.end()) {
            auto value = "`" + name + "`";
            if (auto line = doc::tag_line(tag->text); !line.empty()) {
                value += " " + line;
            }
            if (value.size() > max_completion_doc_bytes) {
                size_t cut = max_completion_doc_bytes;
                while (cut > 0 && (static_cast<unsigned char>(value[cut]) & 0xc0) == 0x80) {
                    --cut;
                }
                value.resize(cut);
                value += "...";
            }
            parameter.set("documentation", Json::object()
                                               .set("kind", Json::string("markdown"))
                                               .set("value", Json::string(std::move(value))));
        }
        parameters.push(std::move(parameter));
    }
    auto signature =
        Json::object().set("label", Json::string(label)).set("parameters", std::move(parameters));
    const auto& documentation = docs(text_of_owner, resolved->declaration);
    if (!documentation.empty()) {
        signature.set("documentation", Json::object()
                                           .set("kind", Json::string("markdown"))
                                           .set("value", Json::string(documentation)));
    }
    return Json::object()
        .set("signatures", Json::array().push(std::move(signature)))
        .set("activeSignature", Json::number(0))
        .set("activeParameter", Json::number(static_cast<int64_t>(active)));
}
} // namespace crux::lsp
