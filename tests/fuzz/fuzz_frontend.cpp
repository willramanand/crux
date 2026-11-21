// Frontend fuzz harness. CRUX_FUZZ_STAGE selects how far one input travels:
// 0 lexer, 1 parser, 2 checker, 3 borrow checker, 4 formatter.
// With CRUX_LIBFUZZER the libFuzzer runtime supplies main(); otherwise a replay main runs the
// harness over files and directories so the corpus doubles as a portable regression test.
#include "crux.hpp"
#include "formatter.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#ifndef CRUX_FUZZ_STAGE
#error "define CRUX_FUZZ_STAGE"
#endif

namespace {
const std::filesystem::path& empty_module_root() {
    // Imports must resolve nowhere: the harness never reads files named by fuzz input.
    static const std::filesystem::path root = [] {
        auto path = std::filesystem::temp_directory_path() / "crux-fuzz-empty-root";
        std::filesystem::create_directories(path);
        return path;
    }();
    return root;
}
// A harness-detected bug. libFuzzer records abort() as a crash with its input; the replay main
// exits non-zero instead, which never opens a Windows abort dialog under ctest. Only the
// formatter stage uses it.
[[noreturn, maybe_unused]] void crash() {
#ifdef CRUX_LIBFUZZER
    std::abort();
#else
    std::fflush(stderr);
    std::_Exit(3);
#endif
}
// Stage 5 (borrow-sparse.md sp6j, D424): one input through the borrow pass with one engine. The
// borrow diagnostics (code, primary span start), or nothing when an earlier stage diagnosed it.
using BorrowOutcome = std::vector<std::pair<std::string, size_t>>;
[[maybe_unused]] std::optional<BorrowOutcome> borrow_outcome(const std::string& text, bool dense) {
    using namespace crux;
    struct Engine {
        explicit Engine(bool dense) {
            set_borrow_engine_for_testing(dense);
        }
        Engine(const Engine&) = delete;
        Engine& operator=(const Engine&) = delete;
        ~Engine() {
            set_borrow_engine_for_testing(std::nullopt);
            reset_type_interning();
        }
    } engine(dense);
    Source source{"fuzz.cx", text, {}};
    size_t first = 0;
    bool borrowing = false;
    try {
        source.validate();
        auto tokens = lex(source);
        auto module = parse(source, tokens);
        const bool syntax_failed = !source.diagnostics.empty();
        auto program = load_program(source, std::move(module), empty_module_root());
        check(program, false);
        if (syntax_failed) {
            return std::nullopt;
        }
        first = source.diagnostics.size();
        borrowing = true;
        uint64_t work = 0;
        check_borrows(program, work);
    } catch (const Stop&) {
        if (!borrowing) {
            return std::nullopt;
        }
    }
    BorrowOutcome outcome;
    for (size_t i = first; i < source.diagnostics.size(); ++i) {
        outcome.emplace_back(source.diagnostics[i].code, source.diagnostics[i].span.start);
    }
    return outcome;
}
void run_stage(crux::Source& source) {
    using namespace crux;
    if constexpr (CRUX_FUZZ_STAGE == 5) {
        // The default (sparse) engine against the dense oracle (D176): same diagnostics, except
        // a budget refusal (E0002) on either side (D169: units differ by design). E9000 on
        // either side is a finding too.
        const auto sparse = borrow_outcome(source.text, false);
        const auto dense = borrow_outcome(source.text, true);
        const auto has = [](const std::optional<BorrowOutcome>& outcome, const char* code) {
            return outcome && std::any_of(outcome->begin(), outcome->end(),
                                          [&](const auto& entry) { return entry.first == code; });
        };
        if (has(sparse, "E9000") || has(dense, "E9000") ||
            (!has(sparse, "E0002") && !has(dense, "E0002") && sparse != dense)) {
            const auto show = [](const char* side, const std::optional<BorrowOutcome>& outcome) {
                std::fprintf(stderr, "%s:", side);
                if (!outcome) {
                    std::fprintf(stderr, " (not borrow-checked)");
                } else {
                    for (const auto& [code, start] : *outcome) {
                        std::fprintf(stderr, " %s@%zu", code.c_str(), start);
                    }
                }
                std::fprintf(stderr, "\n");
            };
            // Equal outcomes get here only with E9000 on both sides; named apart so the fault
            // test (a sparse-only E9000) proves the dense side really ran.
            std::fprintf(stderr, sparse != dense
                                     ? "borrow differential: sparse != dense oracle\n"
                                     : "borrow differential: both engines raise E9000\n");
            show("sparse", sparse);
            show("dense", dense);
            crash();
        }
        if (!sparse || !sparse->empty()) {
            throw Stop{};
        }
        return;
    }
    source.validate();
    if constexpr (CRUX_FUZZ_STAGE == 4) {
        try {
#ifdef CRUX_FUZZ_INJECT_E0902
            // Self-test build: proves a self-check failure fails the harness.
            source.fail("E0902", "injected formatter self-check failure", {0, 0});
#else
            (void)format_source(source);
#endif
        } catch (const Stop&) {
            // E0902 is the formatter's self-check failing (its output does not reparse or does
            // not preserve the syntax): a formatter bug, not a diagnosis of the input.
            for (const auto& diagnostic : source.diagnostics) {
                if (diagnostic.code == "E0902") {
                    std::fprintf(stderr, "formatter self-check failed: %s\n",
                                 diagnostic.message.c_str());
                    crash();
                }
            }
            throw;
        }
        return;
    }
    auto tokens = lex(source);
    if constexpr (CRUX_FUZZ_STAGE == 0) {
        return;
    }
    auto module = parse(source, tokens);
    if (CRUX_FUZZ_STAGE == 1) {
        return;
    }
    // Recovered syntax errors still load and check, as in the driver and the editor (D227).
    const bool syntax_failed = !source.diagnostics.empty();
    auto program = load_program(source, std::move(module), empty_module_root());
    check(program, false);
    if (syntax_failed) {
        throw Stop{}; // a diagnosed input; never borrow-checked
    }
    if constexpr (CRUX_FUZZ_STAGE == 3) {
        uint64_t work = 0;
        check_borrows(program, work);
    }
}
} // namespace

namespace {
// Inputs that ended in a diagnosis rather than running every stage (reported by the replay main).
// Only the replay main reads it; libFuzzer builds just count.
[[maybe_unused]] size_t diagnosed_inputs = 0;
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    crux::Source source{"fuzz.cx", std::string(reinterpret_cast<const char*>(data), size), {}};
    try {
        run_stage(source);
    } catch (const crux::Stop&) {
        // Diagnosed input: the expected outcome for most mutations.
        ++diagnosed_inputs;
    } catch (const crux::FormatError&) {
        // Formatter refusal (syntax errors, unsupported layout) is a diagnosed outcome too.
        ++diagnosed_inputs;
    }
    // Inputs are independent compilations: drop this one's interned types (the parser stages
    // never reach check(), which resets too).
    crux::reset_type_interning();
    // Any other exception escapes: libFuzzer reports it as a crash (an internal compiler error).
    return 0;
}

#ifndef CRUX_LIBFUZZER
int main(int argc, char** argv) {
    size_t inputs = 0;
    auto replay = [&](const std::filesystem::path& path) {
        auto text = crux::read_file(path);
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
