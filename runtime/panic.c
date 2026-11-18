#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stddef.h>
_Noreturn void crux_panic(const char* category, const char* file, unsigned line, unsigned column) {
    fprintf(stderr, "%s:%u:%u: %s\n", file, line, column, category);
    fflush(stderr);
#ifdef _WIN32
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
    abort();
}
#if CRUX_TRACE_RESOURCES
typedef union {
    long double alignment;
    void* pointer_alignment;
    struct { uint64_t id; } info;
} CruxHeader;
static uint64_t next_resource;
#endif
void* crux_allocate(size_t bytes, const char* type, const char* file, unsigned line, unsigned column) {
    if (!bytes) { bytes = 1; }
#if CRUX_TRACE_RESOURCES
    if (bytes > SIZE_MAX - sizeof(CruxHeader) || next_resource == UINT64_MAX) {
        crux_panic("P0005: allocation failed", file, line, column);
    }
    CruxHeader* header = malloc(sizeof(CruxHeader) + bytes);
    if (!header) { crux_panic("P0005: allocation failed", file, line, column); }
    header->info.id = ++next_resource;
    fprintf(stderr, "crux.alloc %llu %s\n", (unsigned long long)header->info.id, type);
    return header + 1;
#else
    (void)type;
    void* pointer = malloc(bytes);
    if (!pointer) { crux_panic("P0005: allocation failed", file, line, column); }
    return pointer;
#endif
}
void crux_deallocate(void* pointer, const char* type) {
#if CRUX_TRACE_RESOURCES
    CruxHeader* header = (CruxHeader*)pointer - 1;
    fprintf(stderr, "crux.free %llu %s\n", (unsigned long long)header->info.id, type);
    free(header);
#else
    (void)type;
    free(pointer);
#endif
}
void crux_note_drop(const char* type) {
#if CRUX_TRACE_RESOURCES
    fprintf(stderr, "crux.drop %s\n", type);
#else
    (void)type;
#endif
}
