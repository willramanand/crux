// Module summary reader harness (fast-builds P2 b4, docs/architecture/fast-builds-p2.md b4
// slice 2). The summary file and its size sidecar sit in the cache slot, possibly an untrusted
// checkout: parse_summaries / parse_summary_size must never crash, throw or read past their
// bounds, whatever the bytes. Slice 2 lets an accepted summary steer the lexer (recorded body
// spans), so lex_skipping must refuse any span it cannot honour instead of misreading the text.
//
// Each input is parsed raw (nearly always refused at the MAC, as a planted file would be) and as
// a body MAC'd under the harness secret (so the grammar after the MAC is reached). An accepted
// file formats back to exactly its bytes (one canonical encoding), stays within the unit /
// function bounds and is refused by a foreign secret. Every accepted unit's spans are then lexed
// against the input itself as source text: lex_skipping either refuses or yields tokens whose
// placeholders sit exactly on the spans, in order.
//
// With CRUX_LIBFUZZER this is a libFuzzer target (Linux, scripts/build-linux.sh --fuzz). Without
// it a replay main runs every file of the given directories (ctest fuzz-replay-summary over
// tests/fuzz/summary/): files named accept-* must parse as raw bytes, refuse-* must not.
// `crux-fuzz-summary --write-seeds <dir>` regenerates the seed corpus.

#include "crux.hpp"
#include "hash.hpp"
#include "summary.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {
using crux::Digest;

constexpr Digest make_key(unsigned char seed) noexcept {
    Digest key{};
    for (size_t i = 0; i < key.size(); ++i) {
        key[i] = static_cast<unsigned char>(size_t{seed} * 31 + i);
    }
    return key;
}
constexpr Digest secret = make_key(1);
constexpr Digest foreign = make_key(2);

void require(bool condition, const char* what) {
    if (!condition) {
        std::fprintf(stderr, "fuzz_summary: %s\n", what);
        std::abort();
    }
}

std::string sign(const Digest& key, std::string_view body) {
    crux::Hasher mac(key);
    mac.update("crux-summary-mac-3\n").update(body);
    return "crux-summary-3\nmac " + mac.hex_digest() + '\n' + std::string(body);
}

// The spans one accepted unit records, lexed against `text`.
void lex_spans(const crux::UnitSummary& unit, std::string_view text) {
    std::vector<crux::Span> spans;
    for (const auto& f : unit.functions) {
        if (f.body_end != 0) {
            spans.push_back({f.body_start, f.body_end});
        }
    }
    crux::Source source;
    source.path = "fuzz.cx";
    source.text = std::string(text);
    std::optional<std::vector<crux::Token>> tokens;
    try {
        tokens = crux::lex_skipping(source, spans);
    } catch (const crux::Stop&) {
        return; // a lex error in the text between spans: a diagnostic, not a crash
    }
    if (!tokens) {
        return;
    }
    size_t at = 0;
    for (const auto& token : *tokens) {
        if (token.text != crux::lazy_body_text) {
            continue;
        }
        require(at < spans.size() && token.span.start == spans[at].start &&
                    token.span.end == spans[at].end,
                "a placeholder off its span");
        ++at;
    }
    require(at == spans.size(), "a span lexed without its placeholder");
}

bool exercise(std::string_view bytes) {
    const auto parsed = crux::parse_summaries(secret, bytes, bytes.size());
    if (!parsed) {
        return false;
    }
    require(parsed->units.size() <= crux::summary_unit_limit, "accepted over the unit bound");
    require(crux::format_summaries(secret, *parsed) == bytes,
            "accepted bytes are not the canonical encoding");
    require(!crux::parse_summaries(foreign, bytes, bytes.size()), "a foreign secret accepted it");
    require(!bytes.empty() && !crux::parse_summaries(secret, bytes, bytes.size() - 1),
            "accepted over the byte bound");
    for (const auto& unit : parsed->units) {
        require(unit.functions.size() <= crux::summary_function_limit,
                "accepted over the function bound");
        lex_spans(unit, bytes);
    }
    return true;
}

bool exercise_size(std::string_view bytes) {
    const auto size = crux::parse_summary_size(secret, bytes);
    if (!size) {
        return false;
    }
    require(crux::format_summary_size(secret, *size) == bytes, "size: not canonical");
    require(!crux::parse_summary_size(foreign, bytes), "size: a foreign secret accepted it");
    return true;
}

std::optional<bool> raw_outcome;      // the replay main reads the last raw result
std::optional<bool> raw_size_outcome; // ... and the last raw size-sidecar result
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const std::string_view bytes(reinterpret_cast<const char*>(data), size);
    raw_outcome = exercise(bytes);
    (void)exercise(sign(secret, bytes));
    raw_size_outcome = exercise_size(bytes);
    return 0;
}

#ifndef CRUX_LIBFUZZER
namespace {
int write_seeds(const std::filesystem::path& directory) {
    namespace fs = std::filesystem;
    fs::create_directories(directory);
    const auto put = [&](const std::string& name, const std::string& bytes) {
        crux::write_file(directory / name, bytes);
    };
    crux::SummaryFile valid;
    crux::SummaryFunction lazy{2, "crux_fn_lib$f", {true, false}};
    lazy.body_start = 3;
    lazy.body_end = 9;
    valid.units.push_back(
        {make_key(10), make_key(11), make_key(12), {{0, "crux_fn_lib$a", {}}, lazy}, {}});
    valid.units.push_back({make_key(13), make_key(11), make_key(14), {}, {make_key(10)}});
    const auto text = crux::format_summaries(secret, valid);
    const auto p = crux::to_hex(make_key(20)), i = crux::to_hex(make_key(21)),
               s = crux::to_hex(make_key(22));
    const auto unit = "unit " + p + ' ' + i + ' ' + s + ' ';
    put("accept-valid", text);
    put("accept-empty-body", sign(secret, ""));
    put("accept-span-limit", sign(secret, unit + "1\nfn 0 - 0:4294967295 1:a\n"));
    // A span on this very file's bytes (the harness lexes accepted spans against the input).
    put("accept-span-on-brace", sign(secret, unit + "1\nfn 0 - 0:1 1:a\n"));
    put("refuse-empty", "");
    put("refuse-truncated", text.substr(0, text.size() - 1));
    put("refuse-foreign-secret", crux::format_summaries(foreign, valid));
    put("refuse-v1-header", "crux-summary-1\nmac " + std::string(64, '0') + '\n');
    auto bad_mac = text;
    bad_mac[20] = bad_mac[20] == '0' ? '1' : '0';
    put("refuse-bad-mac", bad_mac);
    put("refuse-span-empty", sign(secret, unit + "1\nfn 0 - 4:4 1:a\n"));
    put("refuse-span-reversed", sign(secret, unit + "1\nfn 0 - 9:4 1:a\n"));
    put("refuse-span-over-limit", sign(secret, unit + "1\nfn 0 - 0:4294967296 1:a\n"));
    put("refuse-span-missing", sign(secret, unit + "1\nfn 0 - 1:a\n"));
    put("refuse-duplicate-source",
        sign(secret, unit + "0\nunit " + crux::to_hex(make_key(23)) + ' ' + i + ' ' + s + " 0\n"));
    put("refuse-index-order", sign(secret, unit + "2\nfn 1 - - 1:a\nfn 1 - - 1:b\n"));
    put("refuse-crlf", sign(secret, unit + "0\r\n"));
    put("refuse-v2-header", "crux-summary-2\nmac " + std::string(64, '0') + '\n');
    put("refuse-dep-order", sign(secret, unit + "0\ndep " + s + "\ndep " + p + '\n'));
    // P2 a7: a unit never copies from itself (summary_copies), so a self dep is forged.
    put("refuse-dep-self", sign(secret, unit + "0\ndep " + p + '\n'));
    put("accept-size-valid", crux::format_summary_size(secret, 4096));
    put("refuse-size-foreign", crux::format_summary_size(foreign, 4096));
    put("refuse-size-leading-zero", "crux-summary-size-1 04096 " + std::string(64, '0') + '\n');
    std::printf("wrote seeds to %s\n", directory.string().c_str());
    return 0;
}
} // namespace

int main(int argc, char** argv) {
    namespace fs = std::filesystem;
    size_t inputs = 0, accepted = 0, refused = 0;
    auto replay = [&](const fs::path& path) {
        const auto text = crux::read_file(path);
        LLVMFuzzerTestOneInput(reinterpret_cast<const uint8_t*>(text.data()), text.size());
        ++inputs;
        const auto name = path.filename().string();
        const auto& outcome =
            name.find("-size-") != std::string::npos ? raw_size_outcome : raw_outcome;
        if (name.starts_with("accept-")) {
            ++accepted;
            if (!outcome.value_or(false)) {
                std::fprintf(stderr, "%s: must parse\n", path.string().c_str());
                std::exit(1);
            }
        } else if (name.starts_with("refuse-")) {
            ++refused;
            if (outcome.value_or(true)) {
                std::fprintf(stderr, "%s: must be refused\n", path.string().c_str());
                std::exit(1);
            }
        }
    };
    try {
        if (argc == 3 && std::string_view(argv[1]) == "--write-seeds") {
            return write_seeds(argv[2]);
        }
        for (int i = 1; i < argc; ++i) {
            const fs::path path = argv[i];
            if (fs::is_directory(path)) {
                for (const auto& entry : fs::recursive_directory_iterator(path)) {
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
    } catch (...) {
        std::fprintf(stderr, "input %zu escaped with an unknown exception\n", inputs + 1);
        return 1;
    }
    std::printf("replayed %zu inputs (%zu accept, %zu refuse)\n", inputs, accepted, refused);
    return inputs && accepted && refused ? 0 : 1;
}
#endif
