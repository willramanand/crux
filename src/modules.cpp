#include "coval.hpp"

namespace coval {
namespace fs = std::filesystem;
namespace {
class Loader {
    Source& entry;
    fs::path root;
    Program program;
    const SourcePlan* source_plan;
    std::map<std::string, size_t> names;
    std::set<size_t> active, complete;
    size_t total_bytes = 0;
    std::string extension;
    bool within_root(const fs::path& path, const fs::path& allowed_root) const {
        auto r = allowed_root.begin(), p = path.begin();
        for (; r != allowed_root.end(); ++r, ++p) {
            if (p == path.end() || *r != *p) {
                return false;
            }
        }
        return true;
    }
    void visit(size_t index) {
        if (complete.contains(index)) {
            return;
        }
        auto& unit = *program.units[index];
        if (active.size() >= 64) {
            unit.source->fail("E0002", "module import depth exceeds prototype limit of 64", {0, 0});
        }
        active.insert(index);
        std::set<std::string> declarations;
        for (const auto& f : unit.module.functions) {
            declarations.insert(f.name);
        }
        for (const auto& enumeration : unit.module.enumerations) {
            declarations.insert(enumeration.name);
        }
        for (const auto& structure : unit.module.structures) {
            declarations.insert(structure.name);
        }
        for (const auto& c : unit.module.constants) {
            declarations.insert(c.name);
        }
        for (const auto& import : unit.module.imports) {
            if (unit.imports.contains(import.alias) || declarations.contains(import.alias)) {
                unit.source->fail("E0101",
                                  "module alias conflicts with another declaration: '" +
                                      import.alias + "'",
                                  import.span);
            }
            std::string package_id = unit.package_id, logical_name = import.path;
            fs::path module_root = root, selected_entry;
            bool package_entry = false;
            if (source_plan) {
                const auto& owner = source_plan->packages.at(unit.package_id);
                module_root = owner.source_root;
                const auto dot = import.path.find('.');
                const auto alias = import.path.substr(0, dot);
                if (auto found = owner.dependencies.find(alias);
                    found != owner.dependencies.end()) {
                    std::string local = import.path;
                    std::replace(local.begin(), local.end(), '.', '/');
                    if (fs::exists(module_root / (local + ".coval")) ||
                        names.contains(unit.package_id + '.' + import.path)) {
                        unit.source->fail("E0113",
                                          "dependency alias conflicts with a local module: '" +
                                              alias + "'",
                                          import.span);
                    }
                    package_id = found->second;
                    const auto& target = source_plan->packages.at(package_id);
                    module_root = target.source_root;
                    if (dot == std::string::npos) {
                        package_entry = true;
                        selected_entry = target.entry;
                        if (selected_entry.empty()) {
                            unit.source->fail("E0901",
                                              "this dependency has no Coval entry module; prepare "
                                              "supported bindings explicitly",
                                              import.span);
                        }
                    } else {
                        logical_name = import.path.substr(dot + 1);
                    }
                }
            }
            auto key = import.path;
            if (source_plan) {
                key = package_id;
                key += package_entry ? "#entry" : ".";
                if (!package_entry) {
                    key += logical_name;
                }
            }
            size_t dependency;
            if (names.contains(key)) {
                dependency = names.at(key);
            } else {
                if (program.units.size() >= 128) {
                    unit.source->fail("E0002", "module count exceeds prototype limit of 128",
                                      import.span);
                }
                std::string relative = logical_name;
                std::replace(relative.begin(), relative.end(), '.', '/');
                fs::path path =
                    package_entry ? selected_entry : module_root / (relative + extension);
                auto counterpart = path;
                counterpart.replace_extension(extension == ".crn" ? ".coval" : ".crn");
                if (fs::exists(path) && fs::exists(counterpart)) {
                    unit.source->fail("E0115",
                                      "both legacy and Coval sources exist for module '" +
                                          import.path +
                                          "'; run coval migrate after resolving the conflict",
                                      import.span);
                }
                if (!fs::exists(path) || !fs::is_regular_file(path)) {
                    unit.source->fail("E0110",
                                      "cannot find module '" + import.path + "' under " +
                                          module_root.string(),
                                      import.span);
                }
                path = fs::canonical(path);
                const auto& allowed_root =
                    package_entry ? source_plan->packages.at(package_id).root : module_root;
                if (!within_root(path, allowed_root)) {
                    unit.source->fail("E0114", "module resolves outside the declared module root",
                                      import.span);
                }
                auto loaded = std::make_unique<Unit>();
                loaded->storage =
                    std::make_unique<Source>(Source{path.string(), read_file(path), {}});
                loaded->source = loaded->storage.get();
                total_bytes += loaded->source->text.size();
                if (total_bytes > size_t{16} * 1024 * 1024) {
                    unit.source->fail("E0002",
                                      "module source set exceeds prototype limit of 16 MiB",
                                      import.span);
                }
                dependency = program.units.size();
                program.units.push_back(std::move(loaded));
                auto& target = *program.units[dependency];
                target.source->validate();
                auto tokens = lex(*target.source);
                target.module = parse(*target.source, tokens);
                if (!target.source->diagnostics.empty()) {
                    throw Stop{};
                }
                if (!package_entry && target.module.name != logical_name) {
                    unit.source->fail("E0112",
                                      "import '" + import.path +
                                          "' resolved to a file declaring module '" +
                                          target.module.name + "'",
                                      import.span);
                }
                target.package_id = package_id;
                if (source_plan) {
                    target.module.name = package_id + '.' + target.module.name;
                }
                if (names.contains(target.module.name) &&
                    names.at(target.module.name) != dependency) {
                    unit.source->fail("E0112",
                                      "two source files declare the same package/module identity",
                                      import.span);
                }
                names[key] = dependency;
                names[target.module.name] = dependency;
                if (source_plan) {
                    const auto& package = source_plan->packages.at(package_id);
                    if (!package.entry.empty() && fs::is_regular_file(package.entry) &&
                        fs::equivalent(path, package.entry)) {
                        names[package_id + "#entry"] = dependency;
                    }
                }
            }
            if (active.contains(dependency)) {
                unit.source->fail(
                    "E0901", "cyclic module imports are not implemented: '" + import.path + "'",
                    import.span);
            }
            unit.imports[import.alias] = dependency;
            if (auto existing = unit.import_paths.find(import.path);
                existing != unit.import_paths.end() && existing->second != dependency) {
                unit.source->fail("E0112", "one imported module path selects two identities",
                                  import.span);
            }
            unit.import_paths[import.path] = dependency;
            visit(dependency);
        }
        active.erase(index);
        complete.insert(index);
        program.order.push_back(index);
    }

  public:
    Loader(Source& entry, Module module, const fs::path& root, const SourcePlan* plan)
        : entry(entry), root(fs::canonical(root)), source_plan(plan),
          extension(fs::path(entry.path).extension() == ".crn" ? ".crn" : ".coval") {
        auto counterpart = fs::path(entry.path);
        counterpart.replace_extension(extension == ".crn" ? ".coval" : ".crn");
        if (fs::exists(counterpart) && counterpart != fs::path(entry.path)) {
            entry.fail(
                "E0115",
                "both legacy and Coval entry sources exist; resolve the duplicate before migration",
                {0, 0});
        }
        auto unit = std::make_unique<Unit>();
        unit->source = &entry;
        unit->module = std::move(module);
        if (source_plan) {
            const auto& package = source_plan->packages.at(source_plan->entry_package);
            if (package.entry.empty() || !fs::is_regular_file(package.entry) ||
                !fs::equivalent(package.entry, fs::path(entry.path))) {
                entry.fail("E0005",
                           "source input does not match the explicitly resolved entry package",
                           {0, 0});
            }
            unit->package_id = source_plan->entry_package;
            unit->module.name = unit->package_id + '.' + unit->module.name;
            names[unit->package_id + "#entry"] = 0;
            program.input_identity = source_plan->identity;
        }
        names[unit->module.name] = 0;
        total_bytes = entry.text.size();
        program.units.push_back(std::move(unit));
    }
    Program run() {
        try {
            visit(0);
        } catch (const Stop&) {
            for (const auto& unit : program.units) {
                if (unit->source != &entry) {
                    entry.diagnostics.insert(entry.diagnostics.end(),
                                             unit->source->diagnostics.begin(),
                                             unit->source->diagnostics.end());
                }
            }
            throw;
        }
        return std::move(program);
    }
};
} // namespace
Program load_program(Source& entry, Module module, const fs::path& root,
                     const SourcePlan* source_plan) {
    return Loader(entry, std::move(module), root, source_plan).run();
}
std::string program_inputs(const Program& program) {
    std::ostringstream out;
    out << program.input_identity << '\n';
    for (const auto& unit : program.units) {
        const auto& source = *unit->source;
        out << source.path.size() << ':' << source.path << source.text.size() << ':' << source.text;
    }
    return out.str();
}
} // namespace coval
