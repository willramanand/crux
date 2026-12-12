#include "codegen/lto.hpp"

#include "codegen/pool.hpp"
#include "config.hpp"

#include <algorithm>
#include <limits>

namespace crux {
namespace fs = std::filesystem;

std::string thin_lto_pipeline(int opt_level) {
    if (opt_level == 1) {
        return "thinlto-pre-link<O1>";
    }
    if (opt_level >= 3) {
        return "thinlto-pre-link<O3>";
    }
    return "thinlto-pre-link<O2>";
}

bool thin_lto_linker_supported() {
    const std::string name = fs::path(CRUX_LINKER_PATH).filename().string();
    return name.find("lld") != std::string::npos;
}

std::vector<std::string> thin_lto_link_arguments(std::string_view os, const fs::path& cache_dir,
                                                 int opt_level, std::size_t jobs) {
    if (!thin_lto_linker_supported()) {
        return {};
    }
    const int clamped = std::clamp(opt_level, 0, 3);
    if (os == "windows") {
        std::vector<std::string> args{"/lldltocache:" + cache_dir.string(),
                                      "/opt:lldlto=" + std::to_string(clamped)};
        if (jobs != 0) {
            args.push_back("/opt:lldltojobs=" + std::to_string(jobs));
        }
        return args;
    }
    if (os == "linux") {
        const std::size_t effective_jobs =
            jobs > 0 ? jobs
                     : default_codegen_workers(std::numeric_limits<std::size_t>::max(), clamped);
        // Note: LLVM-C's LLVMWriteBitcodeToMemoryBuffer writes bitcode without a
        // ModuleSummaryIndex; ld.lld links bitcode without --lto=thin (which requires UnifiedLTO
        // flags) while accepting
        // --thinlto-cache-dir, --thinlto-jobs, and --lto-O<n>.
        return {"--thinlto-cache-dir=" + cache_dir.string(), "--lto-O" + std::to_string(clamped),
                "--thinlto-jobs=" + std::to_string(effective_jobs)};
    }
    return {};
}
} // namespace crux
