// Frontend fuzz harness. COVAL_FUZZ_STAGE selects how far one input travels:
// 0 lexer, 1 parser, 2 checker, 3 borrow checker, 4 formatter.
// With COVAL_LIBFUZZER the libFuzzer runtime supplies main(); otherwise a replay main runs the
// harness over files and directories so the corpus doubles as a portable regression test.
#include "coval.hpp"
#include "formatter.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>

#ifndef COVAL_FUZZ_STAGE
#error "define COVAL_FUZZ_STAGE"
#endif

namespace {
const std::filesystem::path& empty_module_root() {
    // Imports must resolve nowhere: the harness never reads files named by fuzz input.
    static const std::filesystem::path root = [] {
        auto path = std::filesystem::temp_directory_path() / "coval-fuzz-empty-root";
        std::filesystem::create_directories(path);
        return path;
    }();
    return root;
}
void run_stage(coval::Source& source) {
    using namespace coval;
    source.validate();
    if constexpr (COVAL_FUZZ_STAGE == 4) {
        (void)format_source(source);
        return;
    }
    auto tokens = lex(source);
    if constexpr (COVAL_FUZZ_STAGE == 0) {
        return;
    }
    auto module = parse(source, tokens);
    if (COVAL_FUZZ_STAGE == 1 || !source.diagnostics.empty()) {
        return;
    }
    auto program = load_program(source, std::move(module), empty_module_root());
    check(program, false);
    if constexpr (COVAL_FUZZ_STAGE == 3) {
        check_borrows(program);
    }
}
} // namespace

namespace {
// Inputs that ended in a diagnosis rather than running every stage (reported by the replay main).
// Only the replay main reads it; libFuzzer builds just count.
[[maybe_unused]] size_t diagnosed_inputs = 0;
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    coval::Source source{"fuzz.coval", std::string(reinterpret_cast<const char*>(data), size), {}};
    try {
        run_stage(source);
    } catch (const coval::Stop&) {
        // Diagnosed input: the expected outcome for most mutations.
        ++diagnosed_inputs;
    } catch (const coval::FormatError&) {
        // Formatter refusal (syntax errors, unsupported layout) is a diagnosed outcome too.
        ++diagnosed_inputs;
    } catch (const std::filesystem::filesystem_error&) {
        // Import resolution against the empty module root.
        ++diagnosed_inputs;
    }
    // Any other exception escapes: libFuzzer reports it as a crash (an internal compiler error).
    return 0;
}

#ifndef COVAL_LIBFUZZER
int main(int argc, char** argv) {
    size_t inputs = 0;
    auto replay = [&](const std::filesystem::path& path) {
        auto text = coval::read_file(path);
        LLVMFuzzerTestOneInput(reinterpret_cast<const uint8_t*>(text.data()), text.size());
        ++inputs;
    };
    try {
        for (int i = 1; i < argc; ++i) {
            const std::filesystem::path path = argv[i];
            if (std::filesystem::is_directory(path)) {
                for (const auto& entry : std::filesystem::recursive_directory_iterator(path)) {
                    if (entry.is_regular_file()) {
                        replay(entry.path());
                    }
                }
            } else {
                replay(path);
            }
        }
    } catch (const std::exception& error) {
        // Same contract as a libFuzzer crash: an escaped exception fails the replay.
        std::fprintf(stderr, "input %zu escaped with an exception: %s\n", inputs + 1, error.what());
        return 1;
    }
    std::printf("replayed %zu inputs (%zu diagnosed)\n", inputs, diagnosed_inputs);
    return inputs ? 0 : 1;
}
#endif
