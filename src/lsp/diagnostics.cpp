// Diagnostics: compiler diagnostics as LSP publishDiagnostics.
#include "../diagnostic_index.hpp"
#include "server.hpp"

namespace crux::lsp {
const std::string* Server::unit_text(const Analysis& analysis, const std::string& file) const {
    if (analysis.program) {
        for (const auto& unit : analysis.program->units) {
            if (unit->source->path == file) {
                return &unit->source->text;
            }
        }
    }
    if (analysis.source && analysis.source->path == file) {
        return &analysis.source->text;
    }
    return nullptr;
}
Json Server::location(const Analysis& analysis, const Location& where) const {
    Json range;
    if (const auto* text = unit_text(analysis, where.file)) {
        range = LineIndex(*text).range(where.bytes, utf8);
    } else {
        auto point = [](std::pair<size_t, size_t> at) {
            return Json::object()
                .set("line", Json::number(static_cast<int64_t>(at.first ? at.first - 1 : 0)))
                .set("character",
                     Json::number(static_cast<int64_t>(at.second ? at.second - 1 : 0)));
        };
        range = Json::object().set("start", point(where.start)).set("end", point(where.end));
    }
    auto key = path_key(where.file);
    auto uri = path_uri(fs::path(where.file));
    if (auto found = documents.find(key); found != documents.end()) {
        uri = found->second.uri;
    }
    return Json::object().set("uri", Json::string(uri)).set("range", std::move(range));
}
// An error inside another module is shown on the import that reaches it.
Span Server::foreign_anchor(const Analysis& analysis, const std::string& file) const {
    auto stem = from_u8(fs::path(file).replace_extension().generic_u8string());
    for (const auto& [path, span] : analysis.imports) {
        auto candidate = path;
        std::replace(candidate.begin(), candidate.end(), '.', '/');
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (stem.ends_with('/' + candidate)) {
                return span;
            }
            const auto slash = candidate.find_last_of('/');
            if (slash == std::string::npos) {
                break;
            }
            candidate.erase(slash);
        }
    }
    return analysis.imports.empty() ? Span{} : analysis.imports.front().second;
}
// The manual directory as a URI ending in '/': the docs/manual of the repository that holds `file`
// (nearest ancestor with docs/manual/13-diagnostics.md), empty outside one (D264: no link, no
// guess).
std::string manual_directory_uri(const std::string& file) {
    std::error_code error;
    auto directory = fs::path(file).parent_path();
    for (int depth = 0; depth < 32 && !directory.empty(); ++depth) {
        if (fs::is_regular_file(directory / "docs" / "manual" / "13-diagnostics.md", error)) {
            return path_uri(directory / "docs" / "manual") + '/';
        }
        const auto parent = directory.parent_path();
        if (parent == directory) {
            break;
        }
        directory = parent;
    }
    return {};
}
// manual_directory_uri per directory, looked up once (up to 32 stats; hover asks on every move).
std::string Server::manual_uri(const std::string& file) const {
    // D363: a client without watched files never reports docs/manual coming or going, so
    // nothing would ever drop the cache. D366: there an entry lives 2 s, so hover moves reuse
    // it while a manual created later still links on a later publish.
    using Clock = std::chrono::steady_clock;
    constexpr auto lifetime = std::chrono::seconds(2);
    const auto directory = fs::path(file).parent_path().string();
    const auto now = Clock::now();
    const std::lock_guard guard(manual_lock);
    const auto found = manual_uris.find(directory);
    if (found != manual_uris.end() && (watch_files || now - found->second.second < lifetime)) {
        return found->second.first;
    }
    ++manual_lookups;
    auto& entry = manual_uris[directory];
    entry = {manual_directory_uri(file), now};
    return entry.first;
}
void Server::forget_manual_uris() {
    const std::lock_guard guard(manual_lock);
    manual_uris.clear();
}
Json Server::diagnostics(const Analysis& analysis) const {
    const auto& source = *analysis.source;
    const LineIndex lines(source.text);
    auto diagnostics = Json::array();
    std::optional<std::string> manual; // looked up once, on the first indexed code
    for (const auto& diagnostic : source.diagnostics) {
        const auto where = diagnostic.location.value_or(source.locate(diagnostic.span));
        auto item = Json::object();
        auto message = user_text(diagnostic.message); // D237: no package identities
        auto related = Json::array();
        if (where.file == source.path || path_key(where.file) == path_key(source.path)) {
            item.set("range", lines.range(diagnostic.span, utf8));
        } else {
            item.set("range", lines.range(foreign_anchor(analysis, where.file), utf8));
            if (const auto* reason = refusal(where.file)) {
                message = "imported module " + where.file +
                          " is open with editor analysis disabled: " + *reason;
            } else {
                std::string prefix = "in ";
                prefix += where.file;
                prefix += ':';
                prefix += std::to_string(where.start.first);
                prefix += ':';
                prefix += std::to_string(where.start.second);
                prefix += ": ";
                message.insert(0, prefix);
            }
            related.push(Json::object()
                             .set("location", location(analysis, where))
                             .set("message", Json::string(user_text(diagnostic.message))));
        }
        for (const auto& [at, note] : diagnostic.related) {
            related.push(Json::object()
                             .set("location", location(analysis, at))
                             .set("message", Json::string(user_text(note))));
        }
        item.set("severity", Json::number(1))
            .set("code", Json::string(diagnostic.code))
            .set("source", Json::string("crux"))
            .set("message", Json::string(message));
        if (!related.items().empty()) {
            item.set("relatedInformation", std::move(related));
        }
        // D344: only for a client that reads codeDescription.
        if (const auto explanation =
                code_descriptions ? explain_diagnostic(diagnostic.code) : std::nullopt) {
            if (!manual) {
                manual = manual_uri(source.path);
            }
            if (!manual->empty()) { // D264: the chapter section that shows the code, else the index
                item.set(
                    "codeDescription",
                    Json::object().set("href", Json::string(*manual + manual_link(*explanation))));
            }
        }
        diagnostics.push(std::move(item));
    }
    for (const auto& warning : source.warnings) { // D347: own-file doc checks, warning severity
        auto item = Json::object()
                        .set("range", lines.range(warning.span, utf8))
                        .set("severity", Json::number(2))
                        .set("code", Json::string(warning.code))
                        .set("source", Json::string("crux"))
                        .set("message", Json::string(user_text(warning.message)));
        // D348: doc warnings link their manual section like errors do (W07xx / E07xx indexed).
        if (const auto explanation =
                code_descriptions ? explain_diagnostic(warning.code) : std::nullopt) {
            if (!manual) {
                manual = manual_uri(source.path);
            }
            if (!manual->empty()) {
                item.set(
                    "codeDescription",
                    Json::object().set("href", Json::string(*manual + manual_link(*explanation))));
            }
        }
        diagnostics.push(std::move(item));
    }
    if (!analysis.context_note.empty()) {
        diagnostics.push(Json::object()
                             .set("range", lines.range({0, 0}, utf8))
                             .set("severity", Json::number(2))
                             .set("code", Json::string("project-context"))
                             .set("source", Json::string("crux"))
                             .set("message", Json::string(analysis.context_note)));
    }
    // D361: a standalone file under a workspace folder whose module name disagrees with its
    // path is left out of the workspace index (references, rename, workspace symbols): say so.
    // D365: so is a file under a manifest directory outside its packages' source roots.
    if (!analysis.spellings && !folders.empty() &&
        (analysis.context_note.empty() || analysis.outside_roots)) {
        const auto path = normal(fs::path(source.path));
        if (under_folders(path, folders) && analysis.outside_roots) {
            diagnostics.push(
                Json::object()
                    .set("range", lines.range({0, 0}, utf8))
                    .set("severity", Json::number(2))
                    .set("code", Json::string("workspace-index"))
                    .set("source", Json::string("crux"))
                    .set("message",
                         Json::string("file is under a package manifest's directory but outside "
                                      "its package source roots, so the workspace index "
                                      "(references, rename, workspace symbols) leaves this file "
                                      "out")));
        } else if (under_folders(path, folders)) {
            if (const auto bad = module_path(source.text, path).mismatch) {
                diagnostics.push(
                    Json::object()
                        .set("range", lines.range(*bad, utf8))
                        .set("severity", Json::number(2))
                        .set("code", Json::string("workspace-index"))
                        .set("source", Json::string("crux"))
                        .set("message",
                             Json::string("module name does not match the file's path, so the "
                                          "workspace index (references, rename, workspace "
                                          "symbols) leaves this file out")));
            }
        }
    }
    for (const auto& span : analysis.inactive) {
        diagnostics.push(
            Json::object()
                .set("range", lines.range(span, utf8))
                .set("severity", Json::number(4))
                .set("code", Json::string("inactive-target"))
                .set("source", Json::string("crux"))
                .set("message", Json::string("inactive for target '" + analysis.target + "'"))
                .set("tags", Json::array().push(Json::number(1))));
    }
    return diagnostics;
}
// Hover on a compiler diagnostic's range: the explain text of its code (D264). Own-file errors
// only; the first in diagnostic order wins. D344: the explained spans are indexed once per
// analysis, so a hover never scans every diagnostic.
std::optional<std::pair<Span, std::string>> Server::diagnostic_hover(Analysis& analysis,
                                                                     size_t offset) const {
    const auto& source = *analysis.source;
    if (!analysis.explained_spans) {
        std::vector<IntervalIndex::Entry> entries;
        for (size_t i = 0; i < source.diagnostics.size(); ++i) {
            const auto& diagnostic = source.diagnostics[i];
            const auto& file = diagnostic.location ? diagnostic.location->file : source.path;
            if ((file == source.path || path_key(file) == path_key(source.path)) &&
                explain_diagnostic(diagnostic.code)) {
                entries.push_back({diagnostic.span.start, diagnostic.span.end, i});
            }
        }
        // D348: the open file's doc warnings explain too (ids after the errors').
        for (size_t i = 0; i < source.warnings.size(); ++i) {
            const auto& warning = source.warnings[i];
            if (explain_diagnostic(warning.code)) {
                entries.push_back(
                    {warning.span.start, warning.span.end, source.diagnostics.size() + i});
            }
        }
        analysis.explained_spans.emplace(std::move(entries));
    }
    const auto ids = analysis.explained_spans->containing(offset);
    if (ids.empty()) {
        return std::nullopt;
    }
    // D353: an error wins over a doc warning by severity, not by id order.
    const auto id =
        lowest_rank(ids, [&](size_t hit) { return hit < source.diagnostics.size() ? 1 : 2; });
    const auto& diagnostic = id < source.diagnostics.size()
                                 ? source.diagnostics[id]
                                 : source.warnings[id - source.diagnostics.size()];
    return std::pair{diagnostic.span, explain_markdown(*explain_diagnostic(diagnostic.code),
                                                       manual_uri(source.path))};
}
void Server::publish(Document& document) {
    if (!document.analysis || document.analysis->version != document.version ||
        (document.published && *document.published > document.version)) {
        return;
    }
    document.published = document.version;
    const PackageSpellingScope spelling(document.analysis->spellings); // D237
    send(notification("textDocument/publishDiagnostics",
                      Json::object()
                          .set("uri", Json::string(document.uri))
                          .set("version", Json::number(document.version))
                          .set("diagnostics", diagnostics(*document.analysis))));
}
void Server::publish_refused(Document& document) {
    document.published = document.version;
    send(notification(
        "textDocument/publishDiagnostics",
        Json::object()
            .set("uri", Json::string(document.uri))
            .set("version", Json::number(document.version))
            .set("diagnostics",
                 Json::array().push(Json::object()
                                        .set("range", LineIndex(document.text).range({0, 0}, utf8))
                                        .set("severity", Json::number(1))
                                        .set("code", Json::string("E0002"))
                                        .set("source", Json::string("crux"))
                                        .set("message", Json::string(document.refused))))));
}
} // namespace crux::lsp
