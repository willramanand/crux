#pragma once
// P2 b8 (fast-builds-p2.md b8, TOOLCHAIN.md "Incremental builds"): `cruxc build
// --verify-incremental ...` (or CRUX_VERIFY_INCREMENTAL=1 on a build) runs the build as asked
// (incremental: no-op, summaries, CGU reuse), then a clean shadow of it (`--no-incremental`, a
// fresh cache root and output in a temp directory), and compares the two builds' exit codes, CGU
// objects (in CGU order, by keyed digest) and executables (bytes; not for a Windows debug build,
// whose PDB records the output path, D-P2.57). A difference is a loud error naming the first
// differing CGU / module and a repro dump directory (inputs, both build records with keys, both
// objects) kept for the bug report; a match removes the temp directory.
//
// Each build reports what it linked through CRUX_INTERNAL_BUILD_RECORD=<file> (written by
// cruxc's build path; a no-op hit records only its output).

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace crux {
// Record lines (tab-separated): "crux-build-record-1", "output <abs path>", "noop 0|1", then one
// "cgu <index> <name> <key hex> <digest hex> <reused 0|1> <object path>" per CGU.
std::string build_record_header(const std::filesystem::path& output, bool noop);
std::string build_record_cgu(size_t index, const std::string& name, const std::string& key,
                             const std::string& digest, bool reused,
                             const std::filesystem::path& object);
// The arguments after argv[0] without `--verify-incremental` when this invocation is a build to
// verify (the flag, or CRUX_VERIFY_INCREMENTAL set to anything but "" / "0"); nothing otherwise
// (the flag on another command is then refused by the compiler's own option parser).
std::optional<std::vector<std::string>> verify_incremental_arguments(int argc, char** argv);
// Runs both builds and compares them; returns the incremental build's exit code, or 1 on a
// difference.
int verify_incremental(const std::vector<std::string>& arguments);
} // namespace crux
