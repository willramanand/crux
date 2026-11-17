#include "utf8.h"

#include <array>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <string_view>

namespace {
void require(bool value, const char* message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}
void run() {
    require(coval_utf8_validate(nullptr, 0).valid != 0, "empty text must be valid");
    require(coval_utf8_decode(nullptr, 0).width == 0, "empty input has no next scalar");
    require(coval_utf8_boundary(nullptr, 0, 0) != 0, "empty end is a boundary");
    require(coval_utf8_boundary(nullptr, 0, 1) == 0, "past end is not a boundary");
    require(coval_utf8_boundary(nullptr, 0, std::numeric_limits<size_t>::max()) == 0,
            "large out of range offsets must not access memory");
    size_t count = 0;
    for (uint32_t value = 0; value <= 0x10ffff; ++value) {
        std::array<unsigned char, 6> bytes{0xaa, 0xaa, 0xaa, 0xaa, 0xbb, 0xcc};
        const auto original = bytes;
        const auto width = coval_utf8_encode(value, bytes.data());
        if (value >= 0xd800 && value <= 0xdfff) {
            require(width == 0 && bytes == original, "surrogates cannot encode or write output");
            continue;
        }
        require(width >= 1 && width <= 4 && bytes[4] == 0xbb && bytes[5] == 0xcc,
                "encoding stays inside four bytes");
        const auto decoded = coval_utf8_decode(bytes.data(), width);
        require(decoded.width == width && decoded.value == value, "every scalar round-trips");
        const auto validation = coval_utf8_validate(bytes.data(), width);
        require(validation.valid && validation.scalar_count == 1 &&
                    validation.error_offset == width,
                "encoded scalar must validate with exact byte and scalar counts");
        require(coval_utf8_boundary(bytes.data(), width, 0) &&
                    coval_utf8_boundary(bytes.data(), width, width),
                "scalar endpoints are boundaries");
        for (size_t inside = 1; inside < width; ++inside) {
            require(!coval_utf8_boundary(bytes.data(), width, inside),
                    "continuation byte is not a slicing boundary");
            require(coval_utf8_decode(bytes.data(), inside).width == 0,
                    "all truncated scalar prefixes are invalid");
        }
        ++count;
    }
    require(count == 1112064, "all Unicode scalar values must be exercised");
    std::array<unsigned char, 4> untouched{0xaa, 0xaa, 0xaa, 0xaa};
    const auto original = untouched;
    require(coval_utf8_encode(0x110000, untouched.data()) == 0 && untouched == original,
            "out of range scalar must not write");
    require(coval_utf8_encode(UINT32_MAX, untouched.data()) == 0,
            "maximum integer is not a scalar");
    for (unsigned value = 0; value < 256; ++value) {
        const auto byte = static_cast<unsigned char>(value);
        const auto decoded = coval_utf8_decode(&byte, 1);
        require((decoded.width != 0) == (value < 0x80), "single-byte validity is exact");
    }
    for (const auto text :
         {std::string_view{"\xc0\x80", 2}, std::string_view{"\xc1\xbf", 2},
          std::string_view{"\xe0\x9f\xbf", 3}, std::string_view{"\xed\xa0\x80", 3},
          std::string_view{"\xed\xbf\xbf", 3}, std::string_view{"\xf0\x8f\xbf\xbf", 4},
          std::string_view{"\xf4\x90\x80\x80", 4}, std::string_view{"\xf5\x80\x80\x80", 4},
          std::string_view{"\xf8\x88\x80\x80\x80", 5}, std::string_view{"\xe2(\xa1", 3}}) {
        require(
            coval_utf8_validate(reinterpret_cast<const unsigned char*>(text.data()), text.size())
                    .valid == 0,
            "malformed/overlong/surrogate/out of range encodings must be rejected");
    }
    const std::string_view text{"A\0\xc3\xa9\xf0\x9f\x98\x80\xef\xbb\xbf", 11};
    const auto validation =
        coval_utf8_validate(reinterpret_cast<const unsigned char*>(text.data()), text.size());
    require(validation.valid && validation.scalar_count == 5 && validation.error_offset == 11,
            "NUL, non-BMP and BOM are ordinary valid text scalars");
}
} // namespace
int main() {
    try {
        run();
        std::puts("UTF-8 core tests passed; all 1,112,064 scalars round-tripped.");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "UTF-8 test failed: %s\n", error.what());
        return 1;
    }
}
