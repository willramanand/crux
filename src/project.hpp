#pragma once

#include "coval.hpp"

namespace coval::project {
namespace fs = std::filesystem;
struct Error : std::runtime_error {
    std::string code;
    Error(std::string code, const std::string& message)
        : std::runtime_error(message), code(std::move(code)) {}
};
struct Dependency {
    fs::path path;
    std::string version;
};
struct Package {
    std::string id, name, version, declaration;
    fs::path root, source_root, entry;
    std::map<std::string, Dependency> requirements;
    std::map<std::string, std::string> dependencies;
    Package() = default;
    Package(const Package&) = default;
    Package& operator=(const Package&) = default;
};
struct Graph {
    fs::path root;
    std::string entry;
    std::map<std::string, Package> packages;
    bool reused_lock = false;
    Graph() = default;
    Graph(const Graph&) = default;
    Graph& operator=(const Graph&) = default;
};
bool valid_alias(const std::string& text);
fs::path discover(const fs::path& start);
Graph resolve(const fs::path& root, bool locked, bool prepare);
void add_dependency(const fs::path& root, const std::string& alias, const fs::path& path,
                    bool locked);
std::string source_plan(const Graph& graph);
std::string graph_json(const Graph& graph);
void create(const fs::path& destination, bool library);
size_t migrate(const fs::path& root);
} // namespace coval::project
