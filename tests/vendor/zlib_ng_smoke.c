/* Vendored zlib-ng smoke (vendored-c.md step 1): deflate + inflate round trip through the archive
 * built by scripts/vendor_c.py. Exit 0 = bytes and length survive, adler32 matches. */
#include <stdio.h>
#include <string.h>

#include "zlib-ng.h"

int main(void) {
    static unsigned char input[64 * 1024];
    static unsigned char packed[80 * 1024];
    static unsigned char unpacked[64 * 1024];
    for (size_t i = 0; i < sizeof input; ++i) {
        input[i] = (unsigned char)((i * 7u) ^ (i >> 5));
    }
    zng_stream deflater;
    memset(&deflater, 0, sizeof deflater);
    if (zng_deflateInit(&deflater, 9) != Z_OK) {
        return 2;
    }
    deflater.next_in = input;
    deflater.avail_in = sizeof input;
    deflater.next_out = packed;
    deflater.avail_out = sizeof packed;
    if (zng_deflate(&deflater, Z_FINISH) != Z_STREAM_END) {
        return 3;
    }
    size_t packed_size = (size_t)deflater.total_out;
    zng_deflateEnd(&deflater);

    zng_stream inflater;
    memset(&inflater, 0, sizeof inflater);
    if (zng_inflateInit(&inflater) != Z_OK) {
        return 4;
    }
    inflater.next_in = packed;
    inflater.avail_in = (uint32_t)packed_size;
    inflater.next_out = unpacked;
    inflater.avail_out = sizeof unpacked;
    if (zng_inflate(&inflater, Z_FINISH) != Z_STREAM_END) {
        return 5;
    }
    size_t unpacked_size = (size_t)inflater.total_out;
    zng_inflateEnd(&inflater);
    if (unpacked_size != sizeof input || memcmp(input, unpacked, sizeof input) != 0) {
        return 6;
    }
    if (zng_adler32(1, input, sizeof input) != zng_adler32(1, unpacked, (uint32_t)unpacked_size)) {
        return 7;
    }
    printf("zlib-ng %s round trip ok: %zu -> %zu bytes\n", zlibng_version(), sizeof input, packed_size);
    return 0;
}
