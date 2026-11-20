// textDocument/hover and textDocument/definition.
#include "server.hpp"

namespace crux::lsp {
// The checker-recorded link under `offset`, else a type path resolved by the checker.
std::optional<SymbolReference> Server::resolve_at(Analysis& analysis, size_t offset) {
    const SymbolReference* best = nullptr;
    for (const auto& reference : analysis.index.references) {
        if (reference.file != analysis.source->path || offset < reference.span.start ||
            offset > reference.span.end) {
            continue;
        }
        if (!best ||
            reference.span.end - reference.span.start < best->span.end - best->span.start) {
            best = &reference;
        }
    }
    if (best) {
        return *best;
    }
    if (!analysis.program || analysis.program->units.empty()) {
        return {};
    }
    const auto& text = analysis.source->text;
    for (const auto& type_path : analysis.layout.type_paths) {
        if (offset < type_path.start || offset > type_path.end) {
            continue;
        }
        const auto segments = path_spans(text, type_path.start, type_path.end);
        std::string name;
        for (size_t i = 0; i < segments.size(); ++i) {
            name += (i ? "." : "") +
                    text.substr(segments[i].start, segments[i].end - segments[i].start);
            if (offset < segments[i].start || offset > segments[i].end) {
                continue;
            }
            std::optional<SymbolReference> found;
            const auto& unit = *analysis.program->units[0];
            if (i + 1 == segments.size()) {
                found = resolve_type_reference(*analysis.program, 0, name);
            } else if (auto module = unit.imports.find(name); module != unit.imports.end()) {
                found = describe_module(*analysis.program->units.at(module->second));
            }
            if (found) {
                found->file = analysis.source->path;
                found->span = segments[i];
            }
            return found;
        }
    }
    return {};
}
Json Server::hover(Document& document, const Json& params) {
    auto* analysis = current(document);
    if (!analysis) {
        return {};
    }
    const LineIndex lines(analysis->source->text);
    const auto offset = lines.offset(params.get("position"), utf8);
    if (!offset) {
        return {};
    }
    auto found = resolve_at(*analysis, *offset);
    if (!found) {
        return {};
    }
    return Json::object()
        .set("contents", Json::object()
                             .set("kind", Json::string("markdown"))
                             .set("value", Json::string("```crux\n" + found->detail + "\n```")))
        .set("range", lines.range(found->span, utf8));
}
Json Server::definition(Document& document, const Json& params) {
    auto* analysis = current(document);
    if (!analysis) {
        return {};
    }
    const LineIndex lines(analysis->source->text);
    const auto offset = lines.offset(params.get("position"), utf8);
    if (!offset) {
        return {};
    }
    auto found = resolve_at(*analysis, *offset);
    if (!found || found->target.empty()) {
        return {};
    }
    Location where;
    where.file = found->target;
    where.bytes = found->declaration;
    return location(*analysis, where);
}
} // namespace crux::lsp
