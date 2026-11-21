/* vendored-c.md step 3 carry: a caller that includes the installed zlib-ng.h and defines globals
   named like zlib-ng internals (`deflate_fast`, `insert_string`, `static_ltree`: all defined
   globals of the archive) keeps its own symbols, because the public prefix header renames API
   names only. zng_deflateInit pulls deflate.o, whose config table pulls deflate_fast.o: with
   internals renamed in callers too, this TU's `deflate_fast` would clash with it. */
#include <stdio.h>
#include <string.h>
#include "zlib-ng.h"

int deflate_fast(int x) { return x + 40; }
int insert_string(int x) { return x * 3; }
int static_ltree = 7;

int main(void) {
    zng_stream strm;
    memset(&strm, 0, sizeof strm);
    if (zng_deflateInit(&strm, 1) != Z_OK) return 1;
    zng_deflateEnd(&strm);
    printf("own names %d %d %d\n", deflate_fast(1), insert_string(2), static_ltree);
    return deflate_fast(1) == 41 && insert_string(2) == 6 && static_ltree == 7 ? 0 : 2;
}
