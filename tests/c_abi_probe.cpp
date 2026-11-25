// Prints the IR signature lines (`define` / `declare`) lowering emits for one source file under
// every target of the table, `target <name> <llvm triple>` before each group. cruxc refuses a
// native build for a target the host cannot link (E0901), so test_c_scalars.py reads the C ABI
// extension attributes (`signext` / `zeroext`, R6a.1 c_abi.cpp) of all six targets here and
// compares them with `clang --target=<triple> -S -emit-llvm` of the same C prototypes.
#include "codegen/cgu.hpp"
#include "crux.hpp"
#include "stack.hpp"
#include "target.hpp"

#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <sstream>
#include <string>
#include <string_view>

static int probe(int argc, char** argv) {
    const bool calls = std::strcmp(argv[1], "--calls") == 0;
    if (calls) {
        --argc;
        ++argv;
    }
    try {
        // R6a.6c: `--full` first prints each target's whole module (bodies too), so a test can
        // hand it to `clang --target=<triple> -c` (IR verifier + that target's backend).
        const bool full = std::string(argv[1]) == "--full";
        if (full) {
            ++argv;
            --argc;
        }
        const std::filesystem::path path = std::filesystem::absolute(argv[1]);
        for (const auto& target : crux::target_descriptions()) {
            // R6a.6b: optional target names after the source keep only those targets.
            bool wanted = argc == 2;
            for (int i = 2; i < argc; ++i) {
                wanted = wanted || std::string(argv[i]) == target.name;
            }
            if (!wanted) {
                continue;
            }
            crux::Source source{path.string(), crux::read_file(path), {}};
            crux::Program program;
            try {
                source.validate();
                auto tokens = crux::lex(source);
                auto module = crux::parse(source, tokens);
                program = crux::load_program(source, std::move(module), path.parent_path(), nullptr,
                                             target);
            } catch (...) {
                source.report(false, {}, "check", target.name);
                throw;
            }
            try {
                crux::check(program, true);
                uint64_t work = 0;
                crux::check_borrows(program, work);
                const auto cgus = crux::partition(program, false);
                std::printf("target %s %s\n", target.name, target.llvm_triple);
                for (size_t i = 0; i < cgus.cgus.size(); ++i) {
                    if (full) {
                        std::printf("cgu %zu\n%s\n", i, crux::llvm_ir(program, cgus, i).c_str());
                        continue;
                    }
                    std::istringstream text(crux::llvm_ir(program, cgus, i));
                    for (std::string line; std::getline(text, line);) {
                        // H9.1b: `--calls` keeps call instructions too (variadic call shapes).
                        if (line.starts_with("define ") || line.starts_with("declare ") ||
                            (calls && line.find(" call ") != std::string::npos)) {
                            std::printf("%s\n", line.c_str());
                        }
                    }
                }
            } catch (...) {
                source.report(false, {}, "check", target.name);
                for (const auto& unit : program.units) { // the diagnostics, then fail
                    unit->source->report(false, {}, "check", target.name);
                }
                throw;
            }
        }
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "probe failed: %s\n", error.what());
        return 1;
    } catch (...) {
        std::fputs("probe failed: diagnostic\n", stderr);
        return 1;
    }
}

int main(int argc, char** argv) {
    if (argc < 2 || (argc < 3 && (std::strcmp(argv[1], "--calls") == 0 ||
                                  std::strcmp(argv[1], "--full") == 0))) {
        std::fputs("usage: crux-c-abi-probe [--calls | --full] <source.cx> [target..]\n", stderr);
        return 2;
    }
    // The frontend's depth guards derive from this thread's stack (src/stack.hpp): the twin
    // sources nest sums deeper than the plain main-thread budget allows.
    return crux::run_on_frontend_stack([&] { return probe(argc, argv); });
}
