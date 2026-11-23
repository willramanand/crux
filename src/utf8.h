#ifndef CRUX_UTF8_H
#define CRUX_UTF8_H

#include <stddef.h>
#include <stdint.h>

/* Strict UTF-8 scalar operations (RFC 3629). No allocation or locale state.
   A nonempty input must point to at least length readable bytes. */
typedef struct CruxUtf8Scalar {
    uint32_t value;
    size_t width;
} CruxUtf8Scalar;

static inline CruxUtf8Scalar crux_utf8_decode(const unsigned char* bytes, size_t length) {
    CruxUtf8Scalar result = {0, 0};
    if (length == 0) {
        return result;
    }
    const unsigned first = bytes[0];
    if (first < 0x80) {
        result.value = first;
        result.width = 1;
        return result;
    }
    const size_t width = first >= 0xc2 && first <= 0xdf   ? 2
                         : first >= 0xe0 && first <= 0xef ? 3
                         : first >= 0xf0 && first <= 0xf4 ? 4
                                                          : 0;
    if (width == 0 || length < width) {
        return result;
    }
    uint32_t value = first & ((1u << (7 - width)) - 1u);
    for (size_t i = 1; i < width; ++i) {
        const unsigned next = bytes[i];
        if ((next & 0xc0u) != 0x80u) {
            return result;
        }
        value = (value << 6) | (next & 0x3fu);
    }
    if ((width == 3 && value < 0x800) || (width == 4 && value < 0x10000) || value > 0x10ffff ||
        (value >= 0xd800 && value <= 0xdfff)) {
        return result;
    }
    result.value = value;
    result.width = width;
    return result;
}

/* Bytes of the maximal ill-formed subpart at bytes (Unicode 3.9 "U+FFFD Substitution of
   Maximal Subparts"): the longest prefix that starts a well-formed sequence but cannot finish
   it, or 1 when bytes[0] starts none. 0 when length is 0 or a well-formed sequence starts there.
   A lossy decoder emits one U+FFFD per subpart (reference for std String.from_utf8_lossy). */
static inline size_t crux_utf8_maximal_subpart(const unsigned char* bytes, size_t length) {
    if (length == 0 || crux_utf8_decode(bytes, length).width != 0) {
        return 0;
    }
    const unsigned first = bytes[0];
    unsigned low = 0x80, high = 0xbf;
    size_t width = 0;
    if (first >= 0xc2 && first <= 0xdf) {
        width = 2;
    } else if (first >= 0xe0 && first <= 0xef) {
        width = 3;
        low = first == 0xe0 ? 0xa0 : 0x80;
        high = first == 0xed ? 0x9f : 0xbf;
    } else if (first >= 0xf0 && first <= 0xf4) {
        width = 4;
        low = first == 0xf0 ? 0x90 : 0x80;
        high = first == 0xf4 ? 0x8f : 0xbf;
    } else {
        return 1;
    }
    size_t taken = 1;
    while (taken < width && taken < length) {
        const unsigned next = bytes[taken];
        const unsigned min = taken == 1 ? low : 0x80u, max = taken == 1 ? high : 0xbfu;
        if (next < min || next > max) {
            break;
        }
        ++taken;
    }
    return taken;
}

typedef struct CruxUtf8Validation {
    int valid;
    size_t error_offset;
    size_t scalar_count;
} CruxUtf8Validation;

/* On error, error_offset starts the first invalid sequence. scalar_count is
   the count in the valid prefix. On success, error_offset equals length. */
static inline CruxUtf8Validation crux_utf8_validate(const unsigned char* bytes, size_t length) {
    CruxUtf8Validation result = {1, 0, 0};
    while (result.error_offset < length) {
        if (bytes[result.error_offset] < 0x80) {
            ++result.error_offset;
            ++result.scalar_count;
            continue;
        }
        const CruxUtf8Scalar scalar =
            crux_utf8_decode(bytes + result.error_offset, length - result.error_offset);
        if (scalar.width == 0) {
            result.valid = 0;
            return result;
        }
        result.error_offset += scalar.width;
        ++result.scalar_count;
    }
    return result;
}

/* bytes must point to four writable bytes. Invalid scalar values write nothing. */
static inline size_t crux_utf8_encode(uint32_t value, unsigned char* bytes) {
    if (value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff)) {
        return 0;
    }
    if (value < 0x80) {
        bytes[0] = (unsigned char)value;
        return 1;
    }
    if (value < 0x800) {
        bytes[0] = (unsigned char)(0xc0u | (value >> 6));
        bytes[1] = (unsigned char)(0x80u | (value & 0x3fu));
        return 2;
    }
    if (value < 0x10000) {
        bytes[0] = (unsigned char)(0xe0u | (value >> 12));
        bytes[1] = (unsigned char)(0x80u | ((value >> 6) & 0x3fu));
        bytes[2] = (unsigned char)(0x80u | (value & 0x3fu));
        return 3;
    }
    bytes[0] = (unsigned char)(0xf0u | (value >> 18));
    bytes[1] = (unsigned char)(0x80u | ((value >> 12) & 0x3fu));
    bytes[2] = (unsigned char)(0x80u | ((value >> 6) & 0x3fu));
    bytes[3] = (unsigned char)(0x80u | (value & 0x3fu));
    return 4;
}

/* Requires already-valid UTF-8. Offsets are bytes, never character indices. */
static inline int crux_utf8_boundary(const unsigned char* bytes, size_t length, size_t offset) {
    return offset == length || (offset < length && (bytes[offset] & 0xc0u) != 0x80u);
}

#endif
