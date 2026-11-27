#pragma once

// P2 b4 module summaries (docs/architecture/fast-builds-p2.md `## Steps` b4). A unit whose
// inputs match its summary skips checking and borrow-checking its plain function bodies: the
// summary says those bodies passed with no diagnostics and no program-wide effect, and holds
// what the borrow check exports from them (each parameter's replacement bit).
//
// The summary file sits in the cache slot and may arrive in a cloned tree (untrusted): it is
// MAC'd under the per-user secret and the MAC is checked before any byte is parsed; size, unit,
// function and parameter counts are bounded; the grammar is flat (no nesting, no depth). A
// prediction is re-verified after the borrow check (the unit's full CGU input digest must equal
// the recorded one) and a skipped unit's CGU must hit the store; otherwise the build restarts
// with summaries off (SummaryStale), so a stale or wrong summary can cost time, never output.

#include "hash.hpp"

#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace crux {
struct Program;
struct Function;

// A function whose body a summary may skip: not generic (instances clone checked bodies), not a
// const fn (constants run it), not async / gen (the frame transform needs it), no closure, and
// not shaped like an inline projection (importers inline its checked body, D787).
bool summary_plain_function(const Function& f);

// Read bounds (untrusted input). The file never exceeds summary_size_bound(source bytes): every
// recorded unit and function is a unit / function of the program, so it is proportional to the
// program. Representation limits, not project caps.
constexpr size_t summary_unit_limit = size_t{1} << 20;
constexpr size_t summary_function_limit = size_t{1} << 24; // per unit
constexpr size_t summary_parameter_limit = size_t{1} << 16;
constexpr size_t summary_name_limit = size_t{1} << 16;
constexpr size_t summary_size_bound(uint64_t source_bytes) {
    const uint64_t floor = uint64_t{16} << 20;
    const uint64_t scaled =
        source_bytes > (uint64_t{1} << 40) ? (uint64_t{1} << 42) : 4 * source_bytes + floor;
    return static_cast<size_t>(scaled);
}

struct SummaryFunction {
    uint32_t index = 0; // position in module.functions
    std::string name;   // link name (checked on use)
    std::vector<bool> replaces;
};
struct UnitSummary {
    Digest predict{}; // keyed digest of the check context + the unit's input before its bodies
    Digest input{};   // the unit's CGU input digest after the borrow check (unit_input_digest)
    std::vector<SummaryFunction> functions; // the plain functions, by index
};
struct SummaryFile {
    std::vector<UnitSummary> units;
};

// "crux-summary-1\n" "mac <hex64>\n" then per unit "unit <predict hex64> <input hex64> <count>\n"
// and `count` lines "fn <index> <bits|-> <name bytes>:<name>\n" (bits = one 0/1 per parameter).
// MAC = keyed BLAKE3 of "crux-summary-mac-1\n" + the bytes after the mac line.
std::string format_summaries(const Digest& secret, const SummaryFile& file);
// Nothing unless `bytes` is exactly a summary file MAC'd under `secret` (size <= max_bytes, MAC
// checked in constant time before parsing, strict grammar, bounds above, distinct predictions,
// increasing function indices). Never throws on content.
std::optional<SummaryFile> parse_summaries(const Digest& secret, std::string_view bytes,
                                           size_t max_bytes);
std::optional<SummaryFile> read_summaries(const Digest& secret, const std::filesystem::path& file,
                                          size_t max_bytes);

// Thrown after the frontend when a used summary proves stale (input digest differs, or a skipped
// unit's CGU must be rebuilt): the driver reruns the build with summaries off.
struct SummaryStale final : std::exception {
    const char* what() const noexcept override {
        return "stale module summary";
    }
};

// Per-build summary state the checker and borrow checker consult (Program::body_summaries).
struct BodySummaries {
    Digest secret{};
    std::string context; // check context folded into each prediction
    std::unordered_map<std::string, const UnitSummary*> by_predict; // raw digest bytes
    SummaryFile loaded;
    bool read = true; // false: record only (the retry after SummaryStale)
    // By unit index, sized at begin():
    std::vector<const UnitSummary*> used; // the summary a skipped unit took, else null
    std::vector<Digest> predict;          // the prediction computed before its bodies
    std::vector<uint8_t> tainted;         // a plain body reported or had an effect
    std::size_t current = 0;              // unit whose bodies run (checker run())
    uint64_t skipped_units = 0;
    void begin(const Program& program);
    // Before unit `index`'s bodies: computes its prediction and takes a matching summary.
    void enter_unit(const Program& program, std::size_t index);
    bool skips(std::size_t unit) const {
        return unit < used.size() && used[unit] != nullptr;
    }
};
// Applies the skipped units' recorded replacement bits (before the borrow check's fixpoint).
void apply_summary_bits(Program& program);
// The summary file this build writes: every unit no plain body tainted, with `inputs` (by unit
// index) as each one's input digest.
SummaryFile collect_summaries(const Program& program, const std::vector<std::string>& inputs);
} // namespace crux
