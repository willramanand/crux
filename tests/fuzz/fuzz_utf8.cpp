// UTF-8 fuzz harness (R2 phase end, docs/audits/2026-11-21-r2-security.md): src/utf8.h, which
// validates every source file, decodes char literals and backs the std::string::utf8 oracle
// vectors, against an independent table check (Unicode Table 3-7, RFC 3629). Any input:
//   - crux_utf8_validate agrees with the table walk (valid, error_offset, scalar_count);
//   - every decoded scalar re-encodes to exactly its source bytes;
//   - crux_utf8_encode of any u32 either refuses it (surrogate / > 0x10FFFF) or decodes back.
// With CRUX_LIBFUZZER libFuzzer supplies main(); otherwise a replay main runs the corpus files
// given as arguments (ctest fuzz-replay-utf8).
#include "utf8.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>

namespace {
[[noreturn]] void crash(const char* what) {
    std::fprintf(stderr, "fuzz_utf8: %s\n", what);
#ifdef CRUX_LIBFUZZER
    std::abort();
#else
    std::fflush(stderr);
    std::_Exit(3);
#endif
}
// Width of the well-formed sequence at `bytes` per Table 3-7, or 0.
size_t table_width(const unsigned char* bytes, size_t length) {
    const auto in = [&](size_t i, unsigned low, unsigned high) {
        return i < length && bytes[i] >= low && bytes[i] <= high;
    };
    const unsigned b = bytes[0];
    if (b <= 0x7f) {
        return 1;
    }
    if (b >= 0xc2 && b <= 0xdf) {
        return in(1, 0x80, 0xbf) ? 2 : 0;
    }
    if (b == 0xe0) {
        return in(1, 0xa0, 0xbf) && in(2, 0x80, 0xbf) ? 3 : 0;
    }
    if ((b >= 0xe1 && b <= 0xec) || b == 0xee || b == 0xef) {
        return in(1, 0x80, 0xbf) && in(2, 0x80, 0xbf) ? 3 : 0;
    }
    if (b == 0xed) {
        return in(1, 0x80, 0x9f) && in(2, 0x80, 0xbf) ? 3 : 0;
    }
    if (b == 0xf0) {
        return in(1, 0x90, 0xbf) && in(2, 0x80, 0xbf) && in(3, 0x80, 0xbf) ? 4 : 0;
    }
    if (b >= 0xf1 && b <= 0xf3) {
        return in(1, 0x80, 0xbf) && in(2, 0x80, 0xbf) && in(3, 0x80, 0xbf) ? 4 : 0;
    }
    if (b == 0xf4) {
        return in(1, 0x80, 0x8f) && in(2, 0x80, 0xbf) && in(3, 0x80, 0xbf) ? 4 : 0;
    }
    return 0;
}
void check(const unsigned char* data, size_t size) {
    size_t at = 0, count = 0;
    while (at < size) {
        const size_t width = table_width(data + at, size - at);
        const CruxUtf8Scalar scalar = crux_utf8_decode(data + at, size - at);
        if (scalar.width != width) {
            crash("crux_utf8_decode width disagrees with Table 3-7");
        }
        if (width == 0) {
            break;
        }
        unsigned char encoded[4] = {};
        if (crux_utf8_encode(scalar.value, encoded) != width ||
            std::memcmp(encoded, data + at, width) != 0) {
            crash("decoded scalar does not re-encode to its source bytes");
        }
        at += width;
        ++count;
    }
    const CruxUtf8Validation validation = crux_utf8_validate(data, size);
    if ((validation.valid != 0) != (at == size) || validation.error_offset != at ||
        validation.scalar_count != count) {
        crash("crux_utf8_validate disagrees with the table walk");
    }
    if (size >= 4) {
        uint32_t value = 0;
        std::memcpy(&value, data, 4);
        value &= 0x1fffff; // reach the whole scalar range and just past it
        unsigned char encoded[4] = {};
        const size_t width = crux_utf8_encode(value, encoded);
        const bool scalar = value <= 0x10ffff && (value < 0xd800 || value > 0xdfff);
        if ((width != 0) != scalar) {
            crash("crux_utf8_encode accepts a non-scalar or refuses a scalar");
        }
        if (width != 0) {
            const CruxUtf8Scalar back = crux_utf8_decode(encoded, width);
            if (back.width != width || back.value != value) {
                crash("encoded scalar does not decode back");
            }
        }
    }
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    check(data, size);
    return 0;
}

#ifndef CRUX_LIBFUZZER
int main(int argc, char** argv) {
    size_t files = 0;
    // Filesystem walks and reads throw (missing dir, bad_alloc): report and fail, never escape.
    try {
        for (int i = 1; i < argc; ++i) {
            std::vector<std::filesystem::path> paths;
            if (std::filesystem::is_directory(argv[i])) {
                for (const auto& entry : std::filesystem::recursive_directory_iterator(argv[i])) {
                    if (entry.is_regular_file()) {
                        paths.push_back(entry.path());
                    }
                }
            } else {
                paths.emplace_back(argv[i]);
            }
            for (const auto& path : paths) {
                std::ifstream in(path, std::ios::binary);
                const std::vector<unsigned char> bytes{std::istreambuf_iterator<char>(in), {}};
                check(bytes.data(), bytes.size());
                ++files;
            }
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "fuzz_utf8: input %zu: %s\n", files + 1, error.what());
        return 1;
    }
    std::printf("fuzz_utf8: %zu inputs ok\n", files);
    return files == 0 ? 1 : 0;
}
#endif
