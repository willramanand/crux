#include "utf8.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {
void require(bool value, const char* message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}
// Lossy decode: well-formed scalars copied, one U+FFFD (EF BF BD) per maximal ill-formed
// subpart (the reference for std String.from_utf8_lossy).
std::string lossy_decode(std::string_view text) {
    const auto* bytes = reinterpret_cast<const unsigned char*>(text.data());
    std::string out;
    for (size_t at = 0; at < text.size();) {
        const size_t width = crux_utf8_decode(bytes + at, text.size() - at).width;
        if (width != 0) {
            out.append(text.substr(at, width));
            at += width;
            continue;
        }
        const size_t subpart = crux_utf8_maximal_subpart(bytes + at, text.size() - at);
        require(subpart >= 1, "an invalid sequence has a maximal subpart of at least 1 byte");
        out.append("\xef\xbf\xbd");
        at += subpart;
    }
    return out;
}
void run() {
    require(crux_utf8_validate(nullptr, 0).valid != 0, "empty text must be valid");
    require(crux_utf8_decode(nullptr, 0).width == 0, "empty input has no next scalar");
    require(crux_utf8_boundary(nullptr, 0, 0) != 0, "empty end is a boundary");
    require(crux_utf8_boundary(nullptr, 0, 1) == 0, "past end is not a boundary");
    require(crux_utf8_boundary(nullptr, 0, std::numeric_limits<size_t>::max()) == 0,
            "large out of range offsets must not access memory");
    size_t count = 0;
    for (uint32_t value = 0; value <= 0x10ffff; ++value) {
        std::array<unsigned char, 6> bytes{0xaa, 0xaa, 0xaa, 0xaa, 0xbb, 0xcc};
        const auto original = bytes;
        const auto width = crux_utf8_encode(value, bytes.data());
        if (value >= 0xd800 && value <= 0xdfff) {
            require(width == 0 && bytes == original, "surrogates cannot encode or write output");
            continue;
        }
        require(width >= 1 && width <= 4 && bytes[4] == 0xbb && bytes[5] == 0xcc,
                "encoding stays inside four bytes");
        const auto decoded = crux_utf8_decode(bytes.data(), width);
        require(decoded.width == width && decoded.value == value, "every scalar round-trips");
        const auto validation = crux_utf8_validate(bytes.data(), width);
        require(validation.valid && validation.scalar_count == 1 &&
                    validation.error_offset == width,
                "encoded scalar must validate with exact byte and scalar counts");
        require(crux_utf8_boundary(bytes.data(), width, 0) &&
                    crux_utf8_boundary(bytes.data(), width, width),
                "scalar endpoints are boundaries");
        for (size_t inside = 1; inside < width; ++inside) {
            require(!crux_utf8_boundary(bytes.data(), width, inside),
                    "continuation byte is not a slicing boundary");
            require(crux_utf8_decode(bytes.data(), inside).width == 0,
                    "all truncated scalar prefixes are invalid");
        }
        ++count;
    }
    require(count == 1112064, "all Unicode scalar values must be exercised");
    std::array<unsigned char, 4> untouched{0xaa, 0xaa, 0xaa, 0xaa};
    const auto original = untouched;
    require(crux_utf8_encode(0x110000, untouched.data()) == 0 && untouched == original,
            "out of range scalar must not write");
    require(crux_utf8_encode(UINT32_MAX, untouched.data()) == 0, "maximum integer is not a scalar");
    for (unsigned value = 0; value < 256; ++value) {
        const auto byte = static_cast<unsigned char>(value);
        const auto decoded = crux_utf8_decode(&byte, 1);
        require((decoded.width != 0) == (value < 0x80), "single-byte validity is exact");
    }
    for (const auto text :
         {std::string_view{"\xc0\x80", 2}, std::string_view{"\xc1\xbf", 2},
          std::string_view{"\xe0\x9f\xbf", 3}, std::string_view{"\xed\xa0\x80", 3},
          std::string_view{"\xed\xbf\xbf", 3}, std::string_view{"\xf0\x8f\xbf\xbf", 4},
          std::string_view{"\xf4\x90\x80\x80", 4}, std::string_view{"\xf5\x80\x80\x80", 4},
          std::string_view{"\xf8\x88\x80\x80\x80", 5}, std::string_view{"\xe2(\xa1", 3}}) {
        require(crux_utf8_validate(reinterpret_cast<const unsigned char*>(text.data()), text.size())
                        .valid == 0,
                "malformed/overlong/surrogate/out of range encodings must be rejected");
    }
    const std::string_view text{"A\0\xc3\xa9\xf0\x9f\x98\x80\xef\xbb\xbf", 11};
    const auto validation =
        crux_utf8_validate(reinterpret_cast<const unsigned char*>(text.data()), text.size());
    require(validation.valid && validation.scalar_count == 5 && validation.error_offset == 11,
            "NUL, non-BMP and BOM are ordinary valid text scalars");
    // Unicode 3.9 worked example: 61 F1 80 80 E1 80 C2 62 80 63 80 BF 64 ->
    // a FFFD FFFD FFFD b FFFD c FFFD FFFD d (subparts F1 80 80 | E1 80 | C2 | 80 | 80 | BF).
    const std::string lossy =
        lossy_decode(std::string_view{"\x61\xf1\x80\x80\xe1\x80\xc2\x62\x80\x63\x80\xbf\x64", 13});
    require(lossy == "a\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd"
                     "b\xef\xbf\xbd"
                     "c\xef\xbf\xbd\xef\xbf\xbd"
                     "d",
            "maximal subparts follow the Unicode 3.9 example");
    require(crux_utf8_maximal_subpart(nullptr, 0) == 0, "empty input has no subpart");
}
uint64_t mix(uint64_t x) {
    x ^= x << 13;
    x ^= x >> 7;
    return x ^ (x << 17);
}
// --lossy-hash N (R5.5b): the C++ side of test_std_string_lossy_differential. N seeded inputs
// (xorshift64, 0..23 bytes, 1/3 ASCII, 2/3 0x80..0xFF) through lossy_decode; every output byte
// and length folds into one hash that String.from_utf8_lossy must reproduce.
uint64_t lossy_hash(uint64_t inputs) {
    uint64_t state = 88172645463325252u, hash = 1469598103934665603u;
    for (uint64_t q = 0; q < inputs; ++q) {
        char buffer[24] = {};
        state = mix(state);
        const size_t n = static_cast<size_t>(state % 24);
        for (size_t i = 0; i < n; ++i) {
            state = mix(state);
            const uint64_t r = state;
            buffer[i] = static_cast<char>(r % 3 == 0 ? (r >> 8) % 0x80 : 0x80 + (r >> 8) % 0x80);
        }
        const std::string out = lossy_decode(std::string_view{buffer, n});
        for (const char byte : out) {
            hash = mix(hash ^ static_cast<unsigned char>(byte));
        }
        hash = mix(hash ^ out.size());
    }
    return hash;
}
} // namespace
int main(int argc, char** argv) {
    try {
        if (argc == 3 && std::string_view{argv[1]} == "--lossy-hash") {
            const uint64_t inputs = std::strtoull(argv[2], nullptr, 10);
            std::printf("%llu\n", static_cast<unsigned long long>(lossy_hash(inputs)));
            return 0;
        }
        run();
        std::puts("UTF-8 core tests passed; all 1,112,064 scalars round-tripped.");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "UTF-8 test failed: %s\n", error.what());
        return 1;
    }
}
