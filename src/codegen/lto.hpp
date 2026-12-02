// ThinLTO helpers (R10.3): LLVM pre-link pass pipeline selection and linker ThinLTO cache/job
// arguments for lld-link (Windows) and ld.lld (Linux).
#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace crux {
// LLVM 23 new pass manager pipeline string for ThinLTO pre-link at optimization level `opt_level`
// (1 -> thinlto-pre-link<O1>, 2 -> thinlto-pre-link<O2>, 3 -> thinlto-pre-link<O3>).
std::string thin_lto_pipeline(int opt_level);

// True if the configured host linker is lld-link / ld.lld (supports ThinLTO bitcode + cache).
bool thin_lto_linker_supported();

// Linker arguments enabling ThinLTO caching and parallel backend codegen in `cache_dir` at
// optimization level `opt_level` using `jobs` worker threads (0 = hardware concurrency).
std::vector<std::string> thin_lto_link_arguments(std::string_view os,
                                                 const std::filesystem::path& cache_dir,
                                                 int opt_level, std::size_t jobs);
} // namespace crux
