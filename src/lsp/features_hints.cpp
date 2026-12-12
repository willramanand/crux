// textDocument/inlayHint (editor-tooling-r3.md R3c.5 slice 2, D221, D252): from the document's
// own analysis only. Three kinds, each behind its own setting (all on by default):
//   - binding types: `: T` after a local binding written without a type;
//   - parameter names: `name:` before each call argument, unless the argument is that name;
//   - borrow sources: ` from p` after a borrow-returning signature that left `from` implied.
#include "server.hpp"
#include "text_scan.hpp"

#include <unordered_set>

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
using Hint = InlayHintItem;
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
bool type_has_param(const Type& t) {
    if (t.form == Type::Parameter || (t.form == Type::Named && t.name.str() == "Self") ||
        (t.traits && t.traits->parametric)) {
        return true;
    }
    if ((t.element && type_has_param(*t.element)) || (t.error && type_has_param(*t.error))) {
        return true;
    }
    if ((t.signature_leaf() || t.is_tuple_type()) && t.params) {
        for (const auto& param : *t.params) {
            if (type_has_param(param)) {
                return true;
            }
        }
    }
    return false;
}
} // namespace

// D367: per analysis, the text scan (call frames), own-file references with a usable span by
// end offset, and each call reference's [callee end, argument list end] for the range start.
struct HintIndex {
    TextScan scan;
    std::vector<uint32_t> by_end; // reference ids, ascending span.end
    IntervalIndex calls;          // id = reference id
};
namespace {
std::shared_ptr<const HintIndex> build_hint_index(const Analysis& analysis) {
    auto index = std::make_shared<HintIndex>();
    const auto& text = analysis.source->text;
    const auto& path = analysis.source->path;
    const auto& references = analysis.index.references;
    index->scan = scan_text(text);
    const auto& frames = index->scan.frames;
    std::vector<IntervalIndex::Entry> calls;
    for (size_t id = 0; id < references.size(); ++id) {
        const auto& reference = references[id];
        if (reference.file != path || reference.span.end <= reference.span.start ||
            reference.span.end > text.size()) {
            continue;
        }
        index->by_end.push_back(static_cast<uint32_t>(id));
        if (reference.kind != SymbolReference::Function &&
            reference.kind != SymbolReference::Method) {
            continue;
        }
        const auto open = skip_space(text, reference.span.end, text.size());
        const auto frame =
            std::lower_bound(frames.begin(), frames.end(), open,
                             [](const ScanFrame& f, size_t at) { return f.start < at; });
        if (open < text.size() && text[open] == '(' && frame != frames.end() &&
            frame->start == open && frame->end != TextScan::unclosed) {
            calls.push_back({reference.span.end, frame->end, id});
        }
    }
    std::stable_sort(index->by_end.begin(), index->by_end.end(), [&](uint32_t a, uint32_t b) {
        return references[a].span.end < references[b].span.end;
    });
    index->calls = IntervalIndex(std::move(calls));
    return index;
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
    const auto range_from = lines.offset(range->get("start"), utf8);
    const auto range_to = lines.offset(range->get("end"), utf8);
    if (!range_from || !range_to || *range_to < *range_from) {
        return Json::array();
    }
    const auto collect = [&](size_t from, size_t to) {
        const auto inside = [&](size_t offset) { return from <= offset && offset <= to; };
        const auto& path = analysis->source->path;
        std::vector<Hint> hints;
        if (!analysis->hint_index) {
            analysis->hint_index = build_hint_index(*analysis);
        }
        const auto& index = *analysis->hint_index;
        const auto* scan = &index.scan;
        const auto& references = analysis->index.references;
        // D367: only references ending inside the range, plus calls whose callee ends before it
        // and whose argument list reaches into it, instead of every reference before the end.
        std::vector<uint32_t> visit;
        for (const auto id : index.calls.containing(from)) {
            if (references[id].span.end < from) {
                visit.push_back(static_cast<uint32_t>(id));
            }
        }
        const auto first =
            std::lower_bound(index.by_end.begin(), index.by_end.end(), from,
                             [&](uint32_t id, size_t at) { return references[id].span.end < at; });
        for (auto at = first; at != index.by_end.end() && references[*at].span.end <= to; ++at) {
            visit.push_back(*at);
        }
        stats.hint_references += static_cast<int64_t>(visit.size());
        for (const auto id : visit) {
            const auto& reference = references[id];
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
            const auto frame_at = std::lower_bound(
                scan->frames.begin(), scan->frames.end(), open,
                [](const ScanFrame& frame, size_t at) { return frame.start < at; });
            if (frame_at == scan->frames.end() || frame_at->start != open ||
                frame_at->end == TextScan::unclosed || frame_at->end < from) {
                continue;
            }
            const auto frame = static_cast<int32_t>(frame_at - scan->frames.begin());
            const auto& parameters = callee->function->parameters;
            // `value.method(...)`: the receiver is not an argument. `Type.method(value, ...)`
            // passes it first, so it is labelled like any parameter (D362).
            const size_t start_parameter =
                callee->function->receiver &&
                        !type_qualified(text, reference.span.start, callee->function->name)
                    ? 1
                    : 0;
            size_t parameter = start_parameter;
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
            size_t comma_count = 0;
            for (const auto& cut : scan->cuts(frame)) {
                if (!cut.comma) {
                    continue;
                }
                label(argument, cut.end);
                ++parameter;
                ++comma_count;
                argument = cut.next;
            }
            label(argument, frame_at->end);
            const bool trailing_arg = skip_space(text, argument, frame_at->end) < frame_at->end;
            const size_t written_args = comma_count + (trailing_arg ? 1 : 0);
            if (!parameters.empty() && start_parameter + written_args + 1 == parameters.size() &&
                inside(frame_at->end)) {
                const auto& last_type = parameters.back().type;
                const Structure* st = nullptr;
                if (last_type.form == Type::Named && !last_type.args && analysis->program &&
                    analysis->program->structures) {
                    if (auto found = analysis->program->structures->find(last_type.name.str());
                        found != analysis->program->structures->end()) {
                        st = found->second;
                    }
                }
                if (st && analysis->program->is_lang_item(crux::LangItem::Caller, st)) {
                    const auto slash = path.find_last_of("/\\");
                    const auto basename =
                        slash == std::string::npos ? path : path.substr(slash + 1);
                    const auto line = analysis->source->position(reference.span.start).first;
                    const bool has_prior = written_args > 0 || comma_count > 0;
                    hints.push_back({frame_at->end,
                                     (has_prior ? std::string(", ") : std::string()) +
                                         parameters.back().name + ": " + basename + ":" +
                                         std::to_string(line),
                                     2,
                                     false,
                                     false,
                                     {}});
                }
            }
        }
        // Borrow sources the checker inferred (D221): root unit signatures without `from`.
        if (hint_settings.borrow_sources && analysis->program &&
            !analysis->program->units.empty() &&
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
                // Comments between the result type and the body are skipped (c-debt-batch1).
                auto at = index.scan.code_end_before(text, function.body->span.start,
                                                     function.span.start);
                if (at >= 2 && text.compare(at - 2, 2, "=>") == 0) {
                    at = index.scan.code_end_before(text, at - 2, function.span.start);
                }
                if (inside(at)) {
                    hints.push_back({at,
                                     "from " + function.parameters[*function.borrow_source].name,
                                     1,
                                     true,
                                     false,
                                     {},
                                     true});
                }
            }
        }
        // Move sites the borrow check reported (D261, D282): `moved` after the value of each
        // `move`. A file the check never reached (syntax error, stopped earlier) has no facts and
        // no hints.
        if (hint_settings.moves) {
            for (const auto& move : analysis->facts.moves) {
                if (move.source->path == path && move.value.end <= text.size() &&
                    inside(move.value.end)) {
                    hints.push_back(
                        {move.value.end, "moved", 0, true, false,
                         "`" + text.substr(move.value.start, move.value.end - move.value.start) +
                             "` moves here: later uses are errors",
                         true});
                }
            }
        }
        // UA.7: concrete `const for (f in meta::fields<T>())` / `meta::variants<E>()` hints.
        if (hint_settings.binding_types && analysis->program && !analysis->program->units.empty() &&
            analysis->program->units[0]->source->path == path) {
            const auto& root_mod = analysis->program->units[0]->module;
            std::function<void(const Stmt&)> visit_stmt;
            std::function<void(const Expr&)> visit_expr;
            visit_expr = [&](const Expr& e) {
                for (const auto& arg : e.args) {
                    if (arg) {
                        visit_expr(*arg);
                    }
                }
                for (const auto& arm : e.arms) {
                    if (arm) {
                        if (arm->expr) {
                            visit_expr(*arm->expr);
                        }
                        if (arm->body) {
                            visit_stmt(*arm->body);
                        }
                    }
                }
            };
            visit_stmt = [&](const Stmt& st) {
                if (st.kind == Stmt::ConstFor && st.const_for && st.body) {
                    const auto& info = *st.const_for;
                    if (!type_has_param(info.target_type)) {
                        const auto at =
                            index.scan.code_end_before(text, st.body->span.start, st.span.start);
                        if (at > st.span.start && inside(at)) {
                            if (info.kind == Stmt::ConstForInfo::Kind::Fields &&
                                analysis->program->structures) {
                                const auto found = analysis->program->structures->find(
                                    info.target_type.name.str());
                                if (found != analysis->program->structures->end()) {
                                    size_t count = 0;
                                    for (const auto& field : found->second->fields) {
                                        if (meta_field_visible(*found->second, field,
                                                               root_mod.name)) {
                                            ++count;
                                        }
                                    }
                                    hints.push_back({at, "x " + std::to_string(count) + " fields",
                                                     1, true, false,
                                                     "unrolls over " + std::to_string(count) +
                                                         " visible fields",
                                                     false});
                                }
                            } else if (info.kind == Stmt::ConstForInfo::Kind::Variants &&
                                       analysis->program->enumerations) {
                                const auto found = analysis->program->enumerations->find(
                                    info.target_type.name.str());
                                if (found != analysis->program->enumerations->end()) {
                                    size_t count = 0;
                                    for (const auto& variant : found->second->variants) {
                                        if (!variant.inactive) {
                                            ++count;
                                        }
                                    }
                                    hints.push_back(
                                        {at, "x " + std::to_string(count) + " variants", 1, true,
                                         false,
                                         "unrolls over " + std::to_string(count) + " variants",
                                         false});
                                }
                            }
                        }
                    }
                }
                for (const auto& child : st.statements) {
                    if (child) {
                        visit_stmt(*child);
                    }
                }
                for (const auto* child :
                     {st.body.get(), st.otherwise.get(), st.init.get(), st.increment.get()}) {
                    if (child) {
                        visit_stmt(*child);
                    }
                }
                for (const auto* e : {st.expr.get(), st.condition.get(), st.place.get()}) {
                    if (e) {
                        visit_expr(*e);
                    }
                }
            };
            for (const auto& function : root_mod.functions) {
                if (function.poisoned || function.placeholder || !function.body) {
                    continue;
                }
                visit_stmt(*function.body);
            }
        }
        return hints;
    };
    const auto from = *range_from, to = *range_to;
    auto hints = collect(from, to);
    // Last-good hints per function (D375, editor-r3d.md "Last-good inlay hints"): a syntax error
    // anywhere skips the borrow check, so `moved` / `from` hints would drop file-wide.
    if (analysis->program && !analysis->program->units.empty() &&
        analysis->program->units[0]->source->path == analysis->source->path) {
        const auto& functions = analysis->program->units[0]->module.functions;
        std::unordered_set<std::string> present;
        std::unordered_map<std::string, size_t> seen;
        // Hints only the borrow check produces (`moved`, inferred `from p`): the ones a syntax
        // error drops and the memo keeps. Flagged where made, not matched by label text.
        const auto borrow_derived = [](const Hint& hint) { return hint.borrow; };
        for (const auto& function : functions) {
            const auto lo = std::min(function.span.start, text.size());
            const auto hi =
                std::min(std::max(function.span.end, function.body ? function.body->span.end : 0),
                         text.size());
            // A method's name already carries its owner (`Point.sum`), so same-name methods on
            // two types differ; twins of one name (target_conditions variants) get an ordinal.
            auto key = (function.receiver ? "method " : "fn ") + function.name;
            if (const auto twin = ++seen[key]; twin > 1) {
                key += "#" + std::to_string(twin);
            }
            present.insert(key);
            const auto cover_from = std::max(lo, from), cover_to = std::min(hi, to);
            if (lo >= hi || cover_from > cover_to) {
                continue;
            }
            const auto own = [&](const Hint& hint) {
                return cover_from <= hint.offset && hint.offset <= cover_to;
            };
            const std::string_view spelled(text.data() + lo, hi - lo);
            if (!analysis->syntax_failed) {
                if (function.placeholder || function.partial_body) {
                    continue;
                }
                // `had` before operator[]: an insert may rehash and invalidate a found iterator.
                const bool had = document.hint_memo.contains(key);
                auto& memo = document.hint_memo[key];
                const bool extend = had && memo.text == spelled &&
                                    memo.covered_from <= cover_to - lo + 1 &&
                                    cover_from - lo <= memo.covered_to + 1;
                if (!extend) {
                    memo = HintMemo{std::string(spelled), cover_from - lo, cover_to - lo, {}};
                }
                std::erase_if(memo.hints, [&](const Hint& hint) {
                    return cover_from - lo <= hint.offset && hint.offset <= cover_to - lo;
                });
                for (const auto& hint : hints) {
                    if (own(hint) && borrow_derived(hint)) {
                        memo.hints.push_back(hint);
                        memo.hints.back().offset -= lo;
                    }
                }
                memo.covered_from = std::min(memo.covered_from, cover_from - lo);
                memo.covered_to = std::max(memo.covered_to, cover_to - lo);
                continue;
            }
            const auto found = document.hint_memo.find(key);
            if (found == document.hint_memo.end() || found->second.text != spelled) {
                continue; // changed (the broken function itself): its current hints only
            }
            const auto& memo = found->second;
            const auto kept_from = std::max(cover_from, lo + memo.covered_from);
            const auto kept_to = std::min(cover_to, lo + memo.covered_to);
            if (kept_from > kept_to) {
                continue;
            }
            // Only the borrow facts come from the memo; binding / parameter hints stay fresh, so
            // a callee's renamed parameter relabels its callers even while another fn is broken.
            std::erase_if(hints, [&](const Hint& hint) {
                return kept_from <= hint.offset && hint.offset <= kept_to && borrow_derived(hint);
            });
            for (const auto& hint : memo.hints) {
                if (kept_from <= hint.offset + lo && hint.offset + lo <= kept_to) {
                    hints.push_back(hint);
                    hints.back().offset += lo;
                }
            }
        }
        if (!analysis->syntax_failed) {
            std::erase_if(document.hint_memo,
                          [&](const auto& entry) { return !present.contains(entry.first); });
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
