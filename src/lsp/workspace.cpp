// The workspace index (editor-tooling-r3.md R3c.3, D245-D249).
#include "workspace.hpp"

#include <unordered_map>

namespace crux::lsp {
std::string declaration_identity(const std::string& target_key, Span declaration) {
    return target_key + '#' + std::to_string(declaration.start) + '-' +
           std::to_string(declaration.end);
}
namespace {
bool under(const fs::path& child, const fs::path& parent) {
    auto at = child.begin();
    for (const auto& part : parent) {
        if (at == child.end() || *at++ != part) {
            return false;
        }
    }
    return true;
}
} // namespace
ModulePath module_path(const std::string& text, const fs::path& file) {
    ModulePath out{keyword_path(text, {0, text.size()}, "module"), file.parent_path(), {}};
    // module a::b in <root>/a/b.cx: the root is two levels up, and the path must agree.
    for (size_t i = out.names.size(); i-- > 0;) {
        const auto& name = out.names[i];
        const auto expected = i + 1 == out.names.size() ? file.stem() : out.root.filename();
        if (i + 1 != out.names.size()) {
            out.root = out.root.parent_path();
        }
        if (text.compare(name.start, name.end - name.start, expected.string()) != 0) {
            out.mismatch = name;
            break;
        }
    }
    return out;
}
bool under_folders(const fs::path& file, const std::vector<fs::path>& folders) {
    return std::any_of(folders.begin(), folders.end(),
                       [&](const fs::path& folder) { return under(file, folder); });
}
namespace {
bool identifier(const std::string& text) {
    if (text.empty() || !(std::isalpha(static_cast<unsigned char>(text[0])) || text[0] == '_')) {
        return false;
    }
    return std::all_of(text.begin(), text.end(), [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
    });
}
// Every manifest directory and `.cx` file under `folder` (D213): no count cap; hidden
// directories (a leading '.') and symbolic links are skipped, so the walk never leaves the
// folder; cancellable per entry.
void scan(const fs::path& folder, std::vector<fs::path>& manifests, std::vector<fs::path>& sources,
          std::vector<std::string>& notes) {
    std::error_code error;
    fs::recursive_directory_iterator at(folder, fs::directory_options::skip_permission_denied,
                                        error);
    if (error) {
        notes.push_back(folder.string() + ": not scanned (" + error.message() + ")");
        return;
    }
    for (const fs::recursive_directory_iterator end; at != end; at.increment(error)) {
        if (error) {
            notes.push_back(folder.string() + ": scan stopped (" + error.message() + ")");
            return;
        }
        poll_cancellation();
        const auto& entry = *at;
        const auto name = entry.path().filename().string();
        std::error_code kind;
        if (entry.is_symlink(kind)) {
            at.disable_recursion_pending();
            continue;
        }
        if (entry.is_directory(kind)) {
            if (!name.empty() && name[0] == '.') {
                at.disable_recursion_pending();
            }
            continue;
        }
        if (!entry.is_regular_file(kind)) {
            continue;
        }
        if (name == "clynx.toml" || name == "crux.toml") {
            manifests.push_back(normal(entry.path().parent_path()));
        } else if (entry.path().extension() == ".cx" && name != workspace_entry_name) {
            sources.push_back(normal(entry.path()));
        }
    }
}
// One indexed root: a package source root (with its plan) or a standalone module root, and the
// logical module names of its files.
struct Root {
    fs::path path;
    std::unique_ptr<SourcePlan> plan; // null: standalone
    std::vector<std::string> modules; // '.'-joined, as Import::path holds them
    fs::path entry{};                 // the package's own entry file (empty: standalone)
    std::vector<fs::path> files{};    // the file of each `modules` entry
};
// `file`'s logical name under `root` (`a/b.cx` -> `a.b`); empty when a part is no identifier.
std::string logical_name(const fs::path& file, const fs::path& root) {
    auto relative = file.lexically_relative(root);
    relative.replace_extension();
    std::string name;
    for (const auto& part : relative) {
        const auto text = part.string();
        if (!identifier(text)) {
            return {};
        }
        name += (name.empty() ? "" : ".") + text;
    }
    return name;
}
class Builder {
  public:
    explicit Builder(const WorkspaceJob& job)
        : job(job), index(std::make_shared<WorkspaceIndex>()) {
        index->generation = job.generation;
        index->versions = job.versions;
    }
    std::shared_ptr<WorkspaceIndex> run() {
        stall_for_tests(fs::path(std::string(workspace_entry_name)));
        std::vector<fs::path> manifests, sources;
        for (const auto& folder : job.folders) {
            scan(folder, manifests, sources, index->notes);
        }
        std::sort(manifests.begin(), manifests.end());
        manifests.erase(std::unique(manifests.begin(), manifests.end()), manifests.end());
        std::sort(sources.begin(), sources.end());
        sources.erase(std::unique(sources.begin(), sources.end()), sources.end());
        std::vector<Root> roots;
        for (const auto& manifest : manifests) {
            poll_cancellation();
            std::string note;
            for (auto& package :
                 workspace_packages(manifest, std::string(workspace_entry_name), note)) {
                const bool inside = std::any_of(
                    job.folders.begin(), job.folders.end(),
                    [&](const fs::path& folder) { return under(package.source_root, folder); });
                const bool seen = std::any_of(roots.begin(), roots.end(), [&](const Root& root) {
                    return root.path == package.source_root;
                });
                if (inside && !seen) {
                    roots.push_back(Root{package.source_root,
                                         std::move(package.plan),
                                         {},
                                         std::move(package.entry)});
                }
            }
            if (!note.empty()) {
                index->notes.push_back(std::move(note));
            }
        }
        std::vector<Root> standalone;
        for (const auto& file : sources) {
            place(file, roots, manifests, standalone);
        }
        for (auto& root : standalone) {
            roots.push_back(std::move(root));
        }
        for (auto& root : roots) {
            if (!root.modules.empty()) {
                build(root);
            }
        }
        finish();
        return index;
    }

  private:
    const WorkspaceJob& job;
    std::shared_ptr<WorkspaceIndex> index;
    std::unordered_map<std::string, std::string> keys;  // path -> path_key
    std::unordered_map<std::string, uint32_t> file_ids; // path key -> index->files
    std::set<uint32_t> symbols_done;                    // files whose declarations are in
    const std::string& key(const std::string& path) {
        auto found = keys.find(path);
        if (found == keys.end()) {
            found = keys.emplace(path, path_key(fs::path(path))).first;
        }
        return found->second;
    }
    // The file under the deepest package source root holding it, else a standalone root
    // derived from its `module` declaration (D249); files under a manifest directory but
    // outside its packages' source roots are not indexed (as project_context does not).
    void place(const fs::path& file, std::vector<Root>& roots,
               const std::vector<fs::path>& manifests, std::vector<Root>& standalone) {
        Root* owner = nullptr;
        for (auto& root : roots) {
            if (under(file, root.path) &&
                (!owner || root.path.string().size() > owner->path.string().size())) {
                owner = &root;
            }
        }
        if (owner) {
            if (auto name = logical_name(file, owner->path); !name.empty()) {
                owner->modules.push_back(std::move(name));
                owner->files.push_back(file);
            } else {
                index->notes.push_back(file.string() + ": not a module path");
            }
            return;
        }
        if (std::any_of(manifests.begin(), manifests.end(),
                        [&](const fs::path& manifest) { return under(file, manifest); })) {
            return;
        }
        const auto* open = job.overlays->text(file);
        std::string text;
        if (open) {
            text = *open;
        } else {
            auto read = read_bounded(file, source_size_limit());
            if (read.status != BoundedRead::Ok) {
                index->notes.push_back(file.string() + ": not read");
                return;
            }
            text = std::move(read.text);
        }
        auto [names, root, mismatch] = module_path(text, file);
        if (names.empty()) {
            index->notes.push_back(file.string() + ": no module declaration");
            return;
        }
        if (mismatch) {
            index->notes.push_back(file.string() + ": module name does not match its path");
            return;
        }
        std::string module;
        for (const auto& name : names) {
            if (!module.empty()) {
                module += '.';
            }
            module.append(text, name.start, name.end - name.start);
        }
        for (auto& existing : standalone) {
            if (existing.path == root) {
                existing.modules.push_back(std::move(module));
                existing.files.push_back(file);
                return;
            }
        }
        standalone.push_back(Root{root, nullptr, {std::move(module)}, {}, {file}});
    }
    uint32_t file_id(const Unit& unit) {
        const auto& path = unit.source->path;
        const auto& file_key = key(path);
        if (auto found = file_ids.find(file_key); found != file_ids.end()) {
            return found->second;
        }
        const auto id = static_cast<uint32_t>(index->files.size());
        index->files.push_back(
            {path, file_key, std::make_shared<const std::string>(unit.source->text)});
        file_ids.emplace(file_key, id);
        return id;
    }
    // The files of `root` the load dropped (a syntax error, a misplaced import: their import in
    // the synthetic entry failed): their uses are not indexed, so a rename must not apply a
    // site set without them (D-C111). Checking errors keep the unit indexed and are not listed.
    void degraded(const Root& root, const std::optional<Program>& program) {
        for (size_t i = 0; i < root.modules.size() && i < root.files.size(); ++i) {
            if (program && !program->units.empty() &&
                program->units[0]->imports.contains("__crux_w" + std::to_string(i))) {
                continue;
            }
            const auto& path = root.files[i];
            WorkspaceIndex::Degraded file{path.string(), path_key(path), nullptr};
            if (const auto* open = job.overlays->text(path)) {
                file.text = std::make_shared<const std::string>(*open);
            } else if (auto read = read_bounded(path, source_size_limit());
                       read.status == BoundedRead::Ok) {
                file.text = std::make_shared<const std::string>(std::move(read.text));
            }
            index->degraded.push_back(std::move(file));
        }
    }
    void build(Root& root) {
        poll_cancellation();
        // The synthetic entry (D245): one import per module, built as a Module directly (a path
        // part spelled like a keyword cannot break a parse), with a text whose lines the import
        // spans point into.
        const auto entry_path = root.path / std::string(workspace_entry_name);
        std::string text = "module __crux_workspace__;\n";
        Module module;
        module.name = "__crux_workspace__";
        for (size_t i = 0; i < root.modules.size(); ++i) {
            Import import;
            import.path = root.modules[i];
            import.alias = "__crux_w" + std::to_string(i);
            const auto start = text.size();
            text += "import " + import.path + " as " + import.alias + ";\n";
            import.span = {start, text.size() - 1};
            module.imports.push_back(std::move(import));
        }
        struct Entry final : SourceProvider {
            const SourceProvider& base;
            std::string key;
            const std::string& entry_text;
            Entry(const SourceProvider& overlays, std::string entry_key, const std::string& body)
                : base(overlays), key(std::move(entry_key)), entry_text(body) {}
            const std::string* text(const fs::path& path) const override {
                return path_key(path) == key ? &entry_text : base.text(path);
            }
        };
        Source entry{entry_path.string(), text, {}};
        const Entry sources(*job.overlays, path_key(entry_path), entry.text);
        std::optional<PackageSpellingScope> spelling;
        if (root.plan) {
            spelling.emplace(package_spellings(*root.plan));
        }
        ResolutionIndex resolution;
        std::optional<Program> program;
        try {
            BuildConfig build{job.target};
            build.test_build = job.test_build;
            program.emplace(load_program_partial(entry, std::move(module), root.path,
                                                 root.plan.get(), build, sources));
            program->resolutions = &resolution;
            check(*program, false);
        } catch (const Stop&) { // NOLINT(bugprone-empty-catch): what checked stays indexed
        } catch (const AnalysisCancelled&) {
            throw;
        } catch (const std::exception& error) {
            index->notes.push_back(root.path.string() + ": " + error.what());
        }
        degraded(root, program);
        if (!program || program->units.size() < 2) {
            return;
        }
        ++index->programs;
        if (program->structures) {
            for (size_t i = 1; i < program->units.size(); ++i) {
                index_declarations(*program, i, resolution);
            }
        }
        std::unordered_map<std::string, const Unit*> units;
        for (size_t i = 1; i < program->units.size(); ++i) {
            units.emplace(program->units[i]->source->path, program->units[i].get());
        }
        for (const auto& reference : resolution.references) {
            const auto unit = units.find(reference.file);
            if (unit == units.end() || reference.target.empty() ||
                reference.declaration.end <= reference.declaration.start) {
                continue; // the synthetic entry's imports, or no declaration
            }
            const auto& target_key = key(reference.target);
            WorkspaceIndex::Site site;
            site.file = file_id(*unit->second);
            site.span = reference.span;
            site.declaration = index->files[site.file].key == target_key &&
                               reference.span.start == reference.declaration.start &&
                               reference.span.end == reference.declaration.end;
            index->references[declaration_identity(target_key, reference.declaration)].push_back(
                site);
        }
        for (size_t i = 1; i < program->units.size(); ++i) {
            declarations(*program->units[i], root.plan.get(), root.entry);
        }
    }
    // Declarations of `unit` once, from its own package's program (spelled as that package
    // spells itself, D237); a dependency's units wait for their own root.
    void declarations(const Unit& unit, const SourcePlan* plan, const fs::path& entry_file) {
        if (plan && unit.package_id != plan->entry_package) {
            return;
        }
        const fs::path path(unit.source->path);
        if (!std::any_of(job.folders.begin(), job.folders.end(),
                         [&](const fs::path& folder) { return under(path, folder); })) {
            return; // a dependency outside the workspace
        }
        const auto file = file_id(unit);
        if (!symbols_done.insert(file).second) {
            return;
        }
        const auto container = display_name(unit.module.name);
        const bool entry = !entry_file.empty() && path_key(entry_file) == path_key(path);
        const auto add = [&](std::string name, std::string owner, int kind, Span span,
                             std::optional<bool> top_level = std::nullopt, Span extent = {}) {
            if (span.end > span.start) {
                index->symbols.push_back({std::move(name), std::move(owner), kind, file, span,
                                          top_level ? unit.module.name : std::string{},
                                          top_level.value_or(false), top_level && entry, extent});
            }
        };
        for (const auto& function : unit.module.functions) {
            if (!function.destructor_target.empty() || function.test) {
                continue; // L3: a test has no name to look up
            }
            const auto dot = function.name.find('.');
            const auto span = describe(unit, function).declaration;
            if (dot == std::string::npos) {
                add(function.name, container, 12, span, function.public_symbol, function.span);
            } else {
                add(function.name.substr(dot + 1), container + "::" + function.name.substr(0, dot),
                    6, span, std::nullopt, function.span);
            }
        }
        for (const auto& structure : unit.module.structures) {
            add(structure.name, container, 23, describe(unit, structure).declaration,
                structure.public_symbol);
            for (const auto& field : structure.fields) {
                add(field.name, container + "::" + structure.name, 8,
                    describe(unit, structure, field).declaration);
            }
        }
        for (const auto& enumeration : unit.module.enumerations) {
            add(enumeration.name, container, 10, describe(unit, enumeration).declaration,
                enumeration.public_symbol);
            for (size_t i = 0; i < enumeration.variants.size(); ++i) {
                add(enumeration.variants[i].name, container + "::" + enumeration.name, 22,
                    describe(unit, enumeration, i).declaration);
            }
        }
        for (const auto& constant : unit.module.constants) {
            if (constant.name.starts_with('$')) {
                continue; // RF1.a: a field default's hidden constant
            }
            add(constant.name, container, 14, describe(unit, constant).declaration,
                constant.public_symbol);
        }
        for (const auto& alias : unit.module.aliases) {
            add(alias.name, container, 26, describe(unit, alias).declaration, alias.public_symbol);
        }
    }
    void finish() {
        for (auto& [identity, sites] : index->references) {
            (void)identity;
            std::sort(sites.begin(), sites.end());
            sites.erase(std::unique(sites.begin(), sites.end()), sites.end());
        }
    }
};
} // namespace
std::shared_ptr<WorkspaceIndex> build_workspace(const WorkspaceJob& job) {
    poll_cancellation();
    return Builder(job).run();
}
} // namespace crux::lsp
