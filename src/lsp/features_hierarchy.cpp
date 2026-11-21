// Call hierarchy (editor-tooling-r3.md R3c.6, D254): textDocument/prepareCallHierarchy,
// callHierarchy/incomingCalls and callHierarchy/outgoingCalls over the workspace index. An item
// the client sends back is re-resolved from its uri + selectionRange against the index (its
// `data` is never read, Security); a call is any reference site to a function or method that
// lies inside another function's declaration. Results are capped at max_call_hierarchy_calls.
#include "server.hpp"
#include "workspace.hpp"

#include <map>

namespace crux::lsp {
namespace {
bool callable(const WorkspaceIndex::Symbol& symbol) {
    return (symbol.kind == 12 || symbol.kind == 6) && symbol.extent.end > symbol.extent.start;
}
bool inside(Span outer, Span inner) {
    return outer.start <= inner.start && inner.end <= outer.end;
}
// The callable whose declaration holds `span` in `file` (the innermost when nested).
std::optional<size_t> enclosing(const WorkspaceIndex& index, uint32_t file, Span span) {
    std::optional<size_t> best;
    for (size_t i = 0; i < index.symbols.size(); ++i) {
        const auto& symbol = index.symbols[i];
        if (symbol.file != file || !callable(symbol) || !inside(symbol.extent, span)) {
            continue;
        }
        if (!best || inside(index.symbols[*best].extent, symbol.extent)) {
            best = i;
        }
    }
    return best;
}
} // namespace

Json Server::prepare_call_hierarchy(Document& document, const Json& params) {
    auto* analysis = current(document);
    if (!analysis) {
        return {};
    }
    const LineIndex here(analysis->source->text);
    const auto offset = here.offset(params.get("position"), utf8);
    if (!offset) {
        return {};
    }
    const auto found = resolve_at(*analysis, *offset);
    if (!found || found->target.empty() || found->declaration.end <= found->declaration.start) {
        return {};
    }
    const auto index = current_workspace();
    if (!index) {
        return {};
    }
    const auto target_key = path_key(fs::path(found->target));
    for (const auto& symbol : index->symbols) {
        const auto& file = index->files[symbol.file];
        if (callable(symbol) && file.key == target_key &&
            symbol.span.start == found->declaration.start &&
            symbol.span.end == found->declaration.end) {
            const LineIndex lines(*file.text);
            auto uri = path_uri(fs::path(file.path));
            if (auto open = documents.find(file.key); open != documents.end()) {
                uri = open->second.uri;
            }
            return Json::array().push(Json::object()
                                          .set("name", Json::string(symbol.name))
                                          .set("kind", Json::number(symbol.kind))
                                          .set("detail", Json::string(symbol.container))
                                          .set("uri", Json::string(std::move(uri)))
                                          .set("range", lines.range(symbol.extent, utf8))
                                          .set("selectionRange", lines.range(symbol.span, utf8)));
        }
    }
    return {};
}

Json Server::call_hierarchy(const Json& params, bool incoming) {
    auto result = Json::array();
    const auto* item = params.get("item");
    const auto path = uri_path(*item->string_at("uri"));
    const auto index = current_workspace();
    if (!path || !index) {
        return result;
    }
    // Re-resolve the item: the callable whose name holds selectionRange.start in that file.
    const auto key = path_key(*path);
    std::optional<uint32_t> file_id;
    for (uint32_t i = 0; i < index->files.size() && !file_id; ++i) {
        if (index->files[i].key == key) {
            file_id = i;
        }
    }
    if (!file_id) {
        return result;
    }
    const auto at = LineIndex(*index->files[*file_id].text)
                        .offset(item->get("selectionRange")->get("start"), utf8);
    std::optional<size_t> subject;
    for (size_t i = 0; i < index->symbols.size() && at && !subject; ++i) {
        const auto& symbol = index->symbols[i];
        if (callable(symbol) && symbol.file == *file_id && symbol.span.start <= *at &&
            *at <= symbol.span.end) {
            subject = i;
        }
    }
    if (!subject) {
        return result;
    }
    const auto& picked = index->symbols[*subject];
    const auto identity_of = [&](const WorkspaceIndex::Symbol& symbol) {
        return declaration_identity(index->files[symbol.file].key, symbol.span);
    };
    // other symbol index -> call sites (file, span); sorted for a stable answer.
    std::map<size_t, std::vector<WorkspaceIndex::Site>> calls;
    if (incoming) {
        if (const auto* sites = index->sites(identity_of(picked))) {
            for (const auto& site : *sites) {
                if (site.declaration) {
                    continue;
                }
                if (const auto caller = enclosing(*index, site.file, site.span)) {
                    calls[*caller].push_back(site);
                }
            }
        }
    } else {
        std::unordered_map<std::string, size_t> callables;
        for (size_t i = 0; i < index->symbols.size(); ++i) {
            if (callable(index->symbols[i])) {
                callables.emplace(identity_of(index->symbols[i]), i);
            }
        }
        for (const auto& [identity, sites] : index->references) {
            const auto callee = callables.find(identity);
            if (callee == callables.end()) {
                continue;
            }
            for (const auto& site : sites) {
                if (!site.declaration && site.file == picked.file &&
                    inside(picked.extent, site.span) &&
                    enclosing(*index, site.file, site.span) == subject) {
                    calls[callee->second].push_back(site);
                }
            }
        }
    }
    if (calls.size() > max_call_hierarchy_calls) {
        ++stats.truncated_responses;
        show_message(2, std::string(incoming ? "callHierarchy/incomingCalls"
                                             : "callHierarchy/outgoingCalls") +
                            ": " + std::to_string(calls.size()) + " results, showing the first " +
                            std::to_string(max_call_hierarchy_calls));
    }
    std::map<uint32_t, std::unique_ptr<LineIndex>> lines;
    const auto lines_of = [&](uint32_t file) -> const LineIndex& {
        auto& slot = lines[file];
        if (!slot) {
            slot = std::make_unique<LineIndex>(*index->files[file].text);
        }
        return *slot;
    };
    size_t emitted = 0;
    for (auto& [other, sites] : calls) {
        if (emitted++ >= max_call_hierarchy_calls) {
            break;
        }
        const auto& symbol = index->symbols[other];
        const auto& file = index->files[symbol.file];
        auto uri = path_uri(fs::path(file.path));
        if (auto open = documents.find(file.key); open != documents.end()) {
            uri = open->second.uri;
        }
        const auto& symbol_lines = lines_of(symbol.file);
        auto entry = Json::object()
                         .set("name", Json::string(symbol.name))
                         .set("kind", Json::number(symbol.kind))
                         .set("detail", Json::string(symbol.container))
                         .set("uri", Json::string(std::move(uri)))
                         .set("range", symbol_lines.range(symbol.extent, utf8))
                         .set("selectionRange", symbol_lines.range(symbol.span, utf8));
        std::sort(sites.begin(), sites.end());
        auto ranges = Json::array();
        for (const auto& site : sites) {
            ranges.push(lines_of(site.file).range(site.span, utf8));
        }
        result.push(Json::object()
                        .set(incoming ? "from" : "to", std::move(entry))
                        .set("fromRanges", std::move(ranges)));
    }
    return result;
}
} // namespace crux::lsp
