#include "cairn.hpp"

namespace cairn {
namespace fs = std::filesystem;
namespace {
class Loader {
    Source& entry;
    fs::path root;
    Program program;
    std::map<std::string, size_t> names;
    std::set<size_t> active, complete;
    size_t total_bytes = 0;
    bool within_root(const fs::path& path) const {
        auto r = root.begin(), p = path.begin();
        for (; r != root.end(); ++r, ++p) {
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
            size_t dependency;
            if (names.contains(import.path)) {
                dependency = names.at(import.path);
            } else {
                if (program.units.size() >= 128) {
                    unit.source->fail("E0002", "module count exceeds prototype limit of 128",
                                      import.span);
                }
                std::string relative = import.path;
                std::replace(relative.begin(), relative.end(), '.', '/');
                fs::path path = root / (relative + ".crn");
                if (!fs::exists(path) || !fs::is_regular_file(path)) {
                    unit.source->fail(
                        "E0110", "cannot find module '" + import.path + "' under " + root.string(),
                        import.span);
                }
                path = fs::canonical(path);
                if (!within_root(path)) {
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
                if (target.module.name != import.path) {
                    unit.source->fail("E0112",
                                      "import '" + import.path +
                                          "' resolved to a file declaring module '" +
                                          target.module.name + "'",
                                      import.span);
                }
                names[import.path] = dependency;
            }
            if (active.contains(dependency)) {
                unit.source->fail(
                    "E0901", "cyclic module imports are not implemented: '" + import.path + "'",
                    import.span);
            }
            unit.imports[import.alias] = dependency;
            visit(dependency);
        }
        active.erase(index);
        complete.insert(index);
        program.order.push_back(index);
    }

  public:
    Loader(Source& entry, Module module, const fs::path& root)
        : entry(entry), root(fs::canonical(root)) {
        auto unit = std::make_unique<Unit>();
        unit->source = &entry;
        unit->module = std::move(module);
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
Program load_program(Source& entry, Module module, const fs::path& root) {
    return Loader(entry, std::move(module), root).run();
}
std::string program_inputs(const Program& program) {
    std::ostringstream out;
    for (const auto& unit : program.units) {
        const auto& source = *unit->source;
        out << source.path.size() << ':' << source.path << source.text.size() << ':' << source.text;
    }
    return out.str();
}
} // namespace cairn
