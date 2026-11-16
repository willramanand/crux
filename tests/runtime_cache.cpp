#include "cairn.hpp"

#include <cstdio>

namespace fs = std::filesystem;

namespace {
void require(bool value, const char* message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}

std::string make_path(const fs::path& path) {
    std::string result;
    for (char c : path.string()) {
        if (c == ' ' || c == '\t' || c == '#' ||
            (c == '\\' && fs::path::preferred_separator == '/')) {
            result += '\\';
        }
        if (c == '$') {
            result += '$';
        }
        result += c;
    }
    return result;
}
} // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 2, "expected an isolated test directory");
        const auto directory = fs::absolute(argv[1]);
        fs::create_directories(directory);
        const auto header = directory / "header # with $ spaces.h";
        const auto object = directory / "runtime.o";
        const auto dependencies = directory / "runtime.d";
        cairn::write_file(header, "#define VALUE 1\n");
        cairn::write_file(object, "object bytes");
        cairn::write_file(dependencies, make_path(object) + ": \\\n  " + make_path(header) + "\n");
        auto first = cairn::runtime_record(dependencies, object, "toolchain/target/options");
        require(first.has_value(), "escaped dependency names must validate on both hosts");
        require(first == cairn::runtime_record(dependencies, object, "toolchain/target/options"),
                "unchanged content must retain runtime cache identity");
        cairn::write_file(header, "#define VALUE 2\n");
        require(first != cairn::runtime_record(dependencies, object, "toolchain/target/options"),
                "an SDK/header content edit must invalidate the cached runtime");
        cairn::write_file(header, "#define VALUE 1\n");
        require(first == cairn::runtime_record(dependencies, object, "toolchain/target/options"),
                "content identity must not depend on modification time");
        cairn::write_file(object, "changed object");
        require(first != cairn::runtime_record(dependencies, object, "toolchain/target/options"),
                "object content changes must invalidate the runtime");
        cairn::write_file(object, "object bytes");
        require(first == cairn::runtime_record(dependencies, object, "toolchain/target/options"),
                "restoring object content must restore its cache identity");
        require(first != cairn::runtime_record(dependencies, object, "different context"),
                "compiler and option changes must invalidate the runtime");
        cairn::write_file(dependencies, "malformed dependencies");
        require(!cairn::runtime_record(dependencies, object, "context"),
                "malformed dependency records must be rebuilt");
        cairn::write_file(dependencies, "runtime.o: missing-sdk-header.h\n");
        require(!cairn::runtime_record(dependencies, object, "context"),
                "missing dependencies must be rebuilt");
        std::puts("Runtime cache content and dependency tests passed.");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
