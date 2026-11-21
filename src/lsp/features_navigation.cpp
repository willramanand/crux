// textDocument/hover and textDocument/definition.
#include "docs.hpp"
#include "server.hpp"

namespace crux::lsp {
// Interval indexes over this document's references and type paths, built once per analysis.
void Server::index_positions(Analysis& analysis) {
    if (analysis.reference_spans) {
        return;
    }
    std::vector<IntervalIndex::Entry> references;
    for (size_t i = 0; i < analysis.index.references.size(); ++i) {
        const auto& reference = analysis.index.references[i];
        if (reference.file == analysis.source->path) {
            references.push_back({reference.span.start, reference.span.end, i});
        }
    }
    std::vector<IntervalIndex::Entry> type_paths;
    type_paths.reserve(analysis.layout.type_paths.size());
    for (size_t i = 0; i < analysis.layout.type_paths.size(); ++i) {
        type_paths.push_back(
            {analysis.layout.type_paths[i].start, analysis.layout.type_paths[i].end, i});
    }
    analysis.reference_spans.emplace(std::move(references));
    analysis.type_path_spans.emplace(std::move(type_paths));
    ++stats.position_indexes;
}
// The checker-recorded link under `offset` (the innermost; ties -> the first recorded), else a
// type path resolved by the checker.
std::optional<SymbolReference> Server::resolve_at(Analysis& analysis, size_t offset) {
    index_positions(analysis);
    const SymbolReference* best = nullptr;
    for (const auto i : analysis.reference_spans->containing(offset)) {
        const auto& reference = analysis.index.references[i];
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
    for (const auto path : analysis.type_path_spans->containing(offset)) {
        const auto& type_path = analysis.layout.type_paths[path];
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
    const auto explained = diagnostic_hover(*analysis, *offset); // D264
    if (!found) {
        if (!explained) {
            return {};
        }
        return Json::object()
            .set("contents", Json::object()
                                 .set("kind", Json::string("markdown"))
                                 .set("value", Json::string(explained->second)))
            .set("range", lines.range(explained->first, utf8));
    }
    auto detail = std::move(found->detail);
    // `///` lines above the declaration (D234), after the code block; not for a local.
    std::string documentation;
    if (found->kind != SymbolReference::Local &&
        found->declaration.end > found->declaration.start) {
        if (const auto* owner = unit_text(*analysis, found->target)) {
            Docs docs;
            documentation = docs(*owner, found->declaration);
        }
    }
    // The 64 KiB response cap covers the documentation too, so the code block gives way.
    if (explained) { // the error under the name: explain text after the symbol's own docs
        documentation +=
            (documentation.empty() ? "" : "\n\n") + std::string("---\n\n") + explained->second;
    }
    const auto budget = max_hover_bytes - std::min(documentation.size(), max_hover_bytes);
    if (detail.size() > budget) {
        // Response cap: cut on a UTF-8 boundary and say so inside the block.
        size_t cut = budget;
        while (cut > 0 && (static_cast<unsigned char>(detail[cut]) & 0xc0) == 0x80) {
            --cut;
        }
        detail.resize(cut);
        detail += "\n// ... hover truncated at " + std::to_string(max_hover_bytes) + " bytes";
    }
    return Json::object()
        .set("contents",
             Json::object()
                 .set("kind", Json::string("markdown"))
                 .set("value", Json::string("```crux\n" + detail + "\n```" +
                                            (documentation.empty() ? "" : "\n\n" + documentation))))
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
