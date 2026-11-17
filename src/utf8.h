#ifndef COVAL_UTF8_H
#define COVAL_UTF8_H

#include <stddef.h>
#include <stdint.h>

/* Strict UTF-8 scalar operations (RFC 3629). No allocation or locale state.
   A nonempty input must point to at least length readable bytes. */
typedef struct CovalUtf8Scalar {
    uint32_t value;
    size_t width;
} CovalUtf8Scalar;

static inline CovalUtf8Scalar coval_utf8_decode(const unsigned char* bytes, size_t length) {
    CovalUtf8Scalar result = {0, 0};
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

typedef struct CovalUtf8Validation {
    int valid;
    size_t error_offset;
    size_t scalar_count;
} CovalUtf8Validation;

/* On error, error_offset starts the first invalid sequence. scalar_count is
   the count in the valid prefix. On success, error_offset equals length. */
static inline CovalUtf8Validation coval_utf8_validate(const unsigned char* bytes, size_t length) {
    CovalUtf8Validation result = {1, 0, 0};
    while (result.error_offset < length) {
        if (bytes[result.error_offset] < 0x80) {
            ++result.error_offset;
            ++result.scalar_count;
            continue;
        }
        const CovalUtf8Scalar scalar =
            coval_utf8_decode(bytes + result.error_offset, length - result.error_offset);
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
static inline size_t coval_utf8_encode(uint32_t value, unsigned char* bytes) {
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
static inline int coval_utf8_boundary(const unsigned char* bytes, size_t length, size_t offset) {
    return offset == length || (offset < length && (bytes[offset] & 0xc0u) != 0x80u);
}

#endif
