#include "crux.hpp"
#include "toml_include.hpp"

namespace crux {
namespace fs = std::filesystem;
namespace {
bool inside(const fs::path& child, const fs::path& parent) {
    auto at = child.begin();
    for (const auto& part : parent) {
        if (at == child.end() || *at++ != part) {
            return false;
        }
    }
    return true;
}
bool identifier(const std::string& value) {
    if (value.empty() || !((value[0] >= 'a' && value[0] <= 'z') ||
                           (value[0] >= 'A' && value[0] <= 'Z') || value[0] == '_')) {
        return false;
    }
    return std::all_of(value.begin(), value.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '_';
    });
}
// A package name or version as it may appear in runtime panic paths: bounded printable text that
// cannot read as a path step.
bool label_part(const std::string& value, std::string_view extra) {
    return !value.empty() && value.size() <= 64 && value != "." && value != ".." &&
           std::all_of(value.begin(), value.end(), [&](char c) {
               return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                      c == '_' || c == '-' || extra.find(c) != std::string_view::npos;
           });
}
} // namespace
void assign_package_labels(SourcePlan& plan) {
    // Only labels: text outside the safe form drops back to the identity, never fails.
    for (auto& [id, package] : plan.packages) {
        (void)id;
        if (!label_part(package.name, "")) {
            package.name.clear();
        }
        if (!label_part(package.version, ".+")) {
            package.version.clear();
        }
    }
    // Runtime path prefix: the name, `name@version` when names repeat, else the identity.
    std::map<std::string, size_t> names, versions;
    for (const auto& [id, package] : plan.packages) {
        (void)id;
        ++names[package.name];
        ++versions[package.name + '@' + package.version];
    }
    for (auto& [id, package] : plan.packages) {
        const auto both = package.name + '@' + package.version;
        if (!package.name.empty() && names[package.name] == 1) {
            package.label = package.name;
        } else if (!package.name.empty() && !package.version.empty() && versions[both] == 1) {
            package.label = both;
        } else {
            package.label = id;
        }
    }
}
std::unique_ptr<SourcePlan> read_source_plan(Source& diagnostics, const fs::path& path,
                                             const std::string* text) {
    Source input{path.string(), {}, {}};
    try {
        auto read =
            text ? BoundedRead{BoundedRead::Ok, *text} : read_bounded(path, metadata_size_limit());
        if (read.status == BoundedRead::Ok && read.text.size() > metadata_size_limit()) {
            read.status = BoundedRead::TooLarge;
        }
        if (read.status == BoundedRead::TooLarge) {
            throw std::runtime_error("compiler source plan exceeds " + metadata_size_limit_text());
        }
        if (read.status != BoundedRead::Ok) {
            throw std::runtime_error("cannot read compiler source plan " + path.string());
        }
        input.text = std::move(read.text);
        auto data = toml::parse(input.text);
        for (const auto& [key, unused] : data) {
            (void)unused;
            if (key.str() != "schema_version" && key.str() != "entry_package" &&
                key.str() != "packages") {
                throw std::runtime_error("unknown source-plan field: " + std::string(key.str()));
            }
        }
        if (data["schema_version"].value<int64_t>() != 1) {
            throw std::runtime_error("unsupported compiler source-plan schema; expected version 1");
        }
        auto result = std::make_unique<SourcePlan>();
        result->identity = fingerprint(input.text);
        result->entry_package = data["entry_package"].value_or(std::string{});
        auto* packages = data["packages"].as_array();
        if (!packages || packages->empty()) {
            throw std::runtime_error("compiler source plan requires at least one package");
        }
        for (const auto& node : *packages) {
            const auto* table = node.as_table();
            if (!table) {
                throw std::runtime_error("source-plan package must be a table");
            }
            for (const auto& [key, unused] : *table) {
                (void)unused;
                static const std::set<std::string_view> fields = {
                    "id", "name", "version", "root", "source_root", "entry", "dependencies"};
                if (!fields.contains(key.str())) {
                    throw std::runtime_error("unknown compiler package field: " +
                                             std::string(key.str()));
                }
                if (key.str() == "dependencies" ? !unused.is_table() : !unused.is_string()) {
                    throw std::runtime_error("incorrect compiler package field type: " +
                                             std::string(key.str()));
                }
            }
            const auto id = (*table)["id"].value_or(std::string{});
            if (!identifier(id) || result->packages.contains(id)) {
                throw std::runtime_error("duplicate or invalid compiler package identity: " + id);
            }
            const auto root = (*table)["root"].value_or(std::string{});
            if (root.empty() || !fs::is_directory(root)) {
                throw std::runtime_error("compiler package root is unavailable: " + root);
            }
            CompilerPackage package;
            package.name = (*table)["name"].value_or(std::string{});
            package.version = (*table)["version"].value_or(std::string{});
            package.root = fs::canonical(root);
            auto source_root = (*table)["source_root"].value_or(std::string{"src"});
            const auto entry = (*table)["entry"].value_or(std::string{});
            if (!entry.empty() && fs::path(entry).extension() != ".cx") {
                throw std::runtime_error(
                    "resolved entry sources must use .cx; run crux migrate explicitly");
            }
            if (fs::path(source_root).is_absolute() || fs::path(entry).is_absolute()) {
                throw std::runtime_error(
                    "source_root and entry must be relative to the package root");
            }
            package.source_root = fs::weakly_canonical(package.root / source_root);
            if (!inside(package.source_root, package.root)) {
                throw std::runtime_error("source root escapes its declared package");
            }
            if (!entry.empty()) {
                package.entry = fs::weakly_canonical(package.root / entry);
                if (!inside(package.entry, package.root)) {
                    throw std::runtime_error("entry escapes its declared package");
                }
            }
            if (const auto* dependencies = (*table)["dependencies"].as_table()) {
                for (const auto& [alias, target] : *dependencies) {
                    auto selected = target.value<std::string>();
                    if (!identifier(std::string{alias.str()}) || !selected) {
                        throw std::runtime_error(
                            "source-plan dependency aliases require package identities");
                    }
                    package.dependencies.emplace(alias.str(), *selected);
                }
            }
            result->packages.emplace(id, package);
        }
        if (!result->packages.contains(result->entry_package)) {
            throw std::runtime_error("source plan does not define its entry package");
        }
        assign_package_labels(*result);
        for (const auto& [id, package] : result->packages) {
            (void)id;
            for (const auto& [alias, target] : package.dependencies) {
                (void)alias;
                if (!result->packages.contains(target)) {
                    throw std::runtime_error("source plan refers to an unknown package: " + target);
                }
            }
        }
        return result;
    } catch (const std::exception& error) {
        diagnostics.diagnostics.push_back({"E0005",
                                           std::string("invalid source plan: ") + error.what(),
                                           {0, 0},
                                           input.locate({0, 0})});
        throw Stop{};
    }
}
} // namespace crux
