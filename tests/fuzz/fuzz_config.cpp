// Project metadata harness (HX1.7, debt L504): crux.toml, crux.lock, the formatter configuration
// (crux-fmt.toml) and the compiler source plan are all TOML read from a checkout that may be
// untrusted. Every input is fed to each reader in turn:
//   - as crux.toml of a scratch package (no lock): cp::resolve(root, unlocked, no prepare);
//   - as crux.lock beside a valid manifest: cp::resolve(root, --locked) + read_c_import_lock;
//   - as an explicit formatter configuration: format_configuration;
//   - as source-plan bytes: read_source_plan (in memory).
// Contract: a refusal is the reader's own named error (cp::Error, FormatError, a source-plan
// diagnostic); anything else escaping (filesystem_error, bad_alloc, toml++ asserts) is a crash.
// An accepted formatter configuration stays inside its documented bounds.
//
// With CRUX_LIBFUZZER this is a libFuzzer target (Linux, scripts/build-linux.sh --fuzz). Without
// it a replay main runs every file of the given directories (ctest fuzz-replay-config over
// tests/fuzz/toml/ and tests/fuzz/config/). `crux-fuzz-config --write-seeds <dir>` writes the
// valid manifest / lock / plan / formatter seeds the scratch package produces.

#include "crux.hpp"
#include "formatter.hpp"
#include "project.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>

#ifdef _WIN32
#include <process.h>
#define crux_fuzz_pid _getpid
#else
#include <unistd.h>
#define crux_fuzz_pid getpid
#endif

namespace {
namespace fs = std::filesystem;
namespace cp = crux::project;

[[noreturn]] void fail(const char* stage, const char* what) {
    std::fprintf(stderr, "fuzz_config: %s: %s\n", stage, what);
#ifdef CRUX_LIBFUZZER
    std::abort(); // libFuzzer writes the crash-* reproducer
#else
    std::fflush(stderr);
    std::_Exit(1); // replay: a Windows Debug abort() would open a modal dialog
#endif
}

struct Scratch {
    fs::path base, root;
    fs::path manifest_file, lock_file; // clynx.toml / clynx.lock (`crux new` names them)
    std::string manifest, lock;
};

// A per-process package (`crux new` shape) with its lock, built once.
const Scratch& scratch() {
    static const Scratch made = [] {
        Scratch result;
        result.base =
            fs::temp_directory_path() / ("crux-fuzz-config-" + std::to_string(crux_fuzz_pid()));
        fs::remove_all(result.base);
        fs::create_directories(result.base);
        result.root = result.base / "app";
        cp::create(result.root, false);
        result.root = fs::canonical(result.root);
        result.manifest_file = cp::find_manifest_file(result.root).value();
        result.lock_file = cp::lock_path(result.root);
        result.manifest = crux::read_file(result.manifest_file);
        result.lock = crux::read_file(result.lock_file);
        return result;
    }();
    return made;
}

// Stage refusals (a named project / formatter error): the expected outcome for most inputs.
size_t refusals = 0;

template <class Body> void guarded(const char* stage, const Body& body) {
    try {
        body();
    } catch (const cp::Error&) {
        ++refusals;
    } catch (const crux::FormatError&) {
        ++refusals;
    } catch (const std::exception& error) {
        fail(stage, error.what());
    } catch (...) {
        fail(stage, "non-standard exception");
    }
}

void exercise(std::string_view bytes) {
    const auto& s = scratch();
    const auto& manifest = s.manifest_file;
    const auto& lock = s.lock_file;
    // crux.toml, no lock: parse + declaration checks (path dependencies are read, not prepared).
    guarded("manifest", [&] {
        std::error_code ignored;
        fs::remove(lock, ignored);
        crux::write_file(manifest, bytes);
        (void)cp::resolve(s.root, false, false);
    });
    // crux.lock beside the valid manifest: every entry validated before anything loads.
    guarded("lock", [&] {
        crux::write_file(manifest, s.manifest);
        crux::write_file(lock, bytes);
        (void)cp::resolve(s.root, true, false);
    });
    guarded("c-import lock", [&] { (void)cp::read_c_import_lock(s.root); });
    crux::write_file(lock, s.lock);
    // Formatter configuration, named explicitly.
    guarded("formatter config", [&] {
        const auto config = s.root / "crux-fmt.toml";
        crux::write_file(config, bytes);
        const auto read = crux::format_configuration(s.root / "src" / "main.cx", config);
        const auto& options = read.options;
        if (options.indent_width < 1 || options.indent_width > 16 || options.line_width < 40 ||
            options.line_width > 240) {
            fail("formatter config", "accepted a width outside its bounds");
        }
    });
    // Source plan bytes (crux's in-process no-op check reads them this way, D70).
    guarded("source plan", [&] {
        crux::Source diagnostics{(s.root / "plan.toml").string(), {}, {}};
        const std::string text(bytes);
        try {
            (void)crux::read_source_plan(diagnostics, s.root / "plan.toml", &text);
        } catch (const crux::Stop&) {
            // A refusal is one E0005 diagnostic, then Stop.
            if (diagnostics.diagnostics.size() != 1 || diagnostics.diagnostics[0].code != "E0005") {
                fail("source plan", "refused without its E0005 diagnostic");
            }
        }
    });
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    exercise(std::string_view(reinterpret_cast<const char*>(data), size));
    return 0;
}

#ifndef CRUX_LIBFUZZER
namespace {
int write_seeds(const fs::path& directory) {
    const auto& s = scratch();
    fs::create_directories(directory);
    crux::write_file(directory / "seed-manifest", s.manifest);
    crux::write_file(directory / "seed-lock", s.lock);
    crux::write_file(directory / "seed-formatter",
                     "indent_width = 4\nline_width = 100\nuse_tabs = false\n");
    // The plan names the scratch root; written relative so the seed holds no host path.
    auto plan = cp::source_plan(cp::resolve(s.root, true, false));
    for (auto at = plan.find(s.root.generic_string()); at != std::string::npos;
         at = plan.find(s.root.generic_string())) {
        plan.replace(at, s.root.generic_string().size(), "app");
    }
    crux::write_file(directory / "seed-plan", plan);
    return 0;
}
} // namespace

int main(int argc, char** argv) {
    size_t files = 0;
    try {
        if (argc == 3 && std::string_view(argv[1]) == "--write-seeds") {
            const int code = write_seeds(argv[2]);
            std::error_code ignored;
            fs::remove_all(scratch().base, ignored);
            return code;
        }
        for (int i = 1; i < argc; ++i) {
            for (const auto& entry : fs::recursive_directory_iterator(argv[i])) {
                if (!entry.is_regular_file()) {
                    continue;
                }
                std::ifstream in(entry.path(), std::ios::binary);
                const std::string text{std::istreambuf_iterator<char>(in), {}};
                exercise(text);
                ++files;
            }
        }
        std::error_code ignored;
        fs::remove_all(scratch().base, ignored);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "fuzz_config: input %zu escaped: %s\n", files + 1, error.what());
        return 1;
    } catch (...) {
        std::fprintf(stderr, "fuzz_config: input %zu escaped: non-standard exception\n", files + 1);
        return 1;
    }
    std::printf("fuzz_config: %zu inputs, %zu stage refusals\n", files, refusals);
    return files ? 0 : 1;
}
#endif
