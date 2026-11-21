// textDocument/inlayHint (editor-tooling-r3.md R3c.5 slice 2, D221, D252): from the document's
// own analysis only. Three kinds, each behind its own setting (all on by default):
//   - binding types: `: T` after a local binding written without a type;
//   - parameter names: `name:` before each call argument, unless the argument is that name;
//   - borrow sources: ` from p` after a borrow-returning signature that left `from` implied.
#include "server.hpp"
#include "text_scan.hpp"

namespace crux::lsp {
namespace {
bool space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}
size_t skip_space(const std::string& text, size_t at, size_t end) {
    while (at < end && space(text[at])) {
        ++at;
    }
    return at;
}
struct Hint {
    size_t offset = 0;
    std::string label;
    int kind = 1; // 1 = Type, 2 = Parameter, 0 = none (a custom hint)
    bool pad_left = false, pad_right = false;
    std::string tooltip;
};
// The type of a `let x: T` / `var x: T` binding detail, or empty.
std::string binding_type(const std::string& detail) {
    if (detail.rfind("let ", 0) != 0 && detail.rfind("var ", 0) != 0) {
        return {};
    }
    const auto colon = detail.find(": ");
    return colon == std::string::npos ? std::string{} : detail.substr(colon + 2);
}
bool word(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}
// True for `Type.method(` where `name` is `Type.method`: the identifier before the dot at
// `callee` is the method's type (a type alias spelling is not recognized).
bool type_qualified(const std::string& text, size_t callee, const std::string& name) {
    const auto dot = name.rfind('.');
    if (dot == std::string::npos || callee == 0 || text[callee - 1] != '.') {
        return false;
    }
    auto type_start = name.find_last_of(":.", dot - 1);
    type_start = type_start == std::string::npos || dot == 0 ? 0 : type_start + 1;
    const auto type = std::string_view(name).substr(type_start, dot - type_start);
    size_t start = callee - 1;
    while (start > 0 && word(text[start - 1])) {
        --start;
    }
    return std::string_view(text).substr(start, callee - 1 - start) == type;
}
} // namespace

bool Server::apply_hint_settings(const Json* settings) {
    bool changed = false;
    const auto apply = [&](const char* key, bool& value) {
        if (const auto setting = inlay_hint_setting(settings, key); setting && *setting != value) {
            value = *setting;
            changed = true;
        }
    };
    apply("bindingTypes", hint_settings.binding_types);
    apply("parameterNames", hint_settings.parameter_names);
    apply("borrowSources", hint_settings.borrow_sources);
    apply("moves", hint_settings.moves);
    return changed;
}

Json Server::inlay_hints(Document& document, const Json& params) {
    auto* analysis = current(document);
    if (!analysis) {
        return {};
    }
    const auto& text = analysis->source->text;
    const LineIndex lines(text);
    const auto* range = params.get("range");
    const auto from = lines.offset(range->get("start"), utf8);
    const auto to = lines.offset(range->get("end"), utf8);
    if (!from || !to || *to < *from) {
        return Json::array();
    }
    const auto inside = [&](size_t offset) { return *from <= offset && offset <= *to; };
    const auto& path = analysis->source->path;
    std::vector<Hint> hints;
    std::optional<TextScan> scan; // built on the first call that needs its arguments
    for (const auto& reference : analysis->index.references) {
        // A call's arguments follow its callee: a callee before the range may still have
        // arguments inside it, so calls are range-tested per argument below.
        if (reference.file != path || reference.span.end <= reference.span.start ||
            reference.span.end > text.size() || reference.span.end > *to) {
            continue;
        }
        const bool declaration = reference.target == path &&
                                 reference.span.start == reference.declaration.start &&
                                 reference.span.end == reference.declaration.end;
        if (reference.kind == SymbolReference::Local && declaration) {
            if (!hint_settings.binding_types || !inside(reference.span.end)) {
                continue;
            }
            // Written type (`let x: T`, parameters) -> no hint.
            const auto next = skip_space(text, reference.span.end, text.size());
            if (next < text.size() && text[next] == ':') {
                continue;
            }
            const auto type = binding_type(reference.detail);
            if (!type.empty()) {
                hints.push_back({reference.span.end, ": " + type, 1, false, false, {}});
            }
            continue;
        }
        if (declaration || !hint_settings.parameter_names || !analysis->program ||
            (reference.kind != SymbolReference::Function &&
             reference.kind != SymbolReference::Method)) {
            continue;
        }
        const auto open = skip_space(text, reference.span.end, text.size());
        if (open >= text.size() || text[open] != '(') {
            continue; // named, not called
        }
        const auto callee = function_at(*analysis->program, reference);
        if (!callee) {
            continue;
        }
        if (!scan) {
            scan = scan_text(text);
        }
        const auto frame_at =
            std::lower_bound(scan->frames.begin(), scan->frames.end(), open,
                             [](const ScanFrame& frame, size_t at) { return frame.start < at; });
        if (frame_at == scan->frames.end() || frame_at->start != open ||
            frame_at->end == TextScan::unclosed || frame_at->end < *from) {
            continue;
        }
        const auto frame = static_cast<int32_t>(frame_at - scan->frames.begin());
        const auto& parameters = callee->function->parameters;
        // `value.method(...)`: the receiver is not an argument. `Type.method(value, ...)` passes
        // it first, so it is labelled like any parameter (D362).
        size_t parameter = callee->function->receiver && !type_qualified(text, reference.span.start,
                                                                         callee->function->name)
                               ? 1
                               : 0;
        size_t argument = open + 1;
        const auto label = [&](size_t start, size_t end) {
            start = skip_space(text, start, end);
            if (parameter >= parameters.size() || start >= end || !inside(start)) {
                return;
            }
            const auto& name = parameters[parameter].name;
            auto finish = end;
            while (finish > start && space(text[finish - 1])) {
                --finish;
            }
            const bool same = text.compare(start, finish - start, name) == 0;
            if (!same && !name.empty() && name != "_") {
                hints.push_back({start, name + ":", 2, false, true, {}});
            }
        };
        for (const auto& cut : scan->cuts(frame)) {
            if (!cut.comma) {
                continue;
            }
            label(argument, cut.end);
            ++parameter;
            argument = cut.next;
        }
        label(argument, frame_at->end);
    }
    // Borrow sources the checker inferred (D221): root unit signatures without `from`.
    if (hint_settings.borrow_sources && analysis->program && !analysis->program->units.empty() &&
        analysis->program->units[0]->source->path == path) {
        for (const auto& function : analysis->program->units[0]->module.functions) {
            if (!function.borrow_from.empty() || !function.borrow_source || !function.body ||
                function.poisoned || function.placeholder ||
                *function.borrow_source >= function.parameters.size() ||
                !function.result.contains_borrow() ||
                (function.receiver && *function.borrow_source == 0)) {
                // D252: a receiver source is the obvious default; only parameter sources show.
                continue;
            }
            auto at = std::min(function.body->span.start, text.size());
            while (at > function.span.start && space(text[at - 1])) {
                --at;
            }
            if (at >= 2 && text.compare(at - 2, 2, "=>") == 0) {
                at -= 2;
                while (at > function.span.start && space(text[at - 1])) {
                    --at;
                }
            }
            if (inside(at)) {
                hints.push_back({at,
                                 "from " + function.parameters[*function.borrow_source].name,
                                 1,
                                 true,
                                 false,
                                 {}});
            }
        }
    }
    // Move sites the borrow check reported (D261, D282): `moved` after the value of each `move`.
    // A file the check never reached (syntax error, stopped earlier) has no facts and no hints.
    if (hint_settings.moves) {
        for (const auto& move : analysis->facts.moves) {
            if (move.source->path == path && move.value.end <= text.size() &&
                inside(move.value.end)) {
                hints.push_back(
                    {move.value.end, "moved", 0, true, false,
                     "`" + text.substr(move.value.start, move.value.end - move.value.start) +
                         "` moves here: later uses are errors"});
            }
        }
    }
    std::stable_sort(hints.begin(), hints.end(),
                     [](const Hint& a, const Hint& b) { return a.offset < b.offset; });
    if (hints.size() > max_inlay_hints) {
        hints.resize(max_inlay_hints);
        ++stats.truncated_responses;
        show_message(2, "Crux inlay hints cut at " + std::to_string(max_inlay_hints) +
                            " hints for " + document.uri);
    }
    auto result = Json::array();
    for (auto& hint : hints) {
        auto item = Json::object()
                        .set("position", lines.position(hint.offset, utf8))
                        .set("label", Json::string(std::move(hint.label)));
        if (hint.kind != 0) {
            item.set("kind", Json::number(hint.kind));
        }
        if (!hint.tooltip.empty()) {
            item.set("tooltip", Json::string(std::move(hint.tooltip)));
        }
        if (hint.pad_left) {
            item.set("paddingLeft", Json::boolean(true));
        }
        if (hint.pad_right) {
            item.set("paddingRight", Json::boolean(true));
        }
        result.push(std::move(item));
    }
    return result;
}
} // namespace crux::lsp
