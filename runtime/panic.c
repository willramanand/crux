#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
// Variant marker for tests/runtime_embed.cpp (clang defines __OPTIMIZE__ at -O1 and up).
// Unreferenced and in its own section (-fdata-sections): linker GC drops it from programs.
#ifdef __OPTIMIZE__
#define CRUX_RUNTIME_OPT "O2"
#else
#define CRUX_RUNTIME_OPT "O0"
#endif
#if CRUX_TRACE_RESOURCES
#define CRUX_RUNTIME_TRACE "1"
#else
#define CRUX_RUNTIME_TRACE "0"
#endif
const char crux_runtime_variant[] = "crux-runtime-variant opt=" CRUX_RUNTIME_OPT " trace=" CRUX_RUNTIME_TRACE;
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
// H1.5 (D84, D511): test-only fault, ASan variants only (trace or not): one byte read past the
// new block, so ASan reports heap-buffer-overflow with the Crux allocation site as caller frame.
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define CRUX_ASAN_FAULT 1
static void crux_asan_fault(const void* block, size_t bytes) {
    static int fault = -1;
    if (fault < 0) {
        const char* value = getenv("CRUX_INTERNAL_RUNTIME_FAULT");
        fault = value && value[0] == 'h' && !strcmp(value, "heap-overflow");
    }
    if (fault) {
        volatile const char* past = (const char*)block + bytes;
        (void)*past;
    }
}
// H1.5 slice 5c (D514): the configured absolute llvm-symbolizer (crux_asan_options.h, force-
// included by CMake), so the report names Crux file:line with nothing on PATH. A user's
// ASAN_SYMBOLIZER_PATH still wins (these defaults would override it); ASAN_OPTIONS parses last.
// An empty ASAN_SYMBOLIZER_PATH counts as unset (D514): the baked path stays.
#if defined(CRUX_ASAN_SYMBOLIZER) && !defined(_WIN32)
__attribute__((no_sanitize("address"), used, visibility("default")))
const char* __asan_default_options(void) {
    const char* user = getenv("ASAN_SYMBOLIZER_PATH");
    return user && *user ? "" : "external_symbolizer_path=\"" CRUX_ASAN_SYMBOLIZER "\"";
}
#endif
#endif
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
#ifdef CRUX_ASAN_FAULT
    crux_asan_fault(header + 1, bytes);
#endif
    return header + 1;
#else
    (void)type;
    void* pointer = malloc(bytes);
    if (!pointer) { crux_panic("P0005: allocation failed", file, line, column); }
#ifdef CRUX_ASAN_FAULT
    crux_asan_fault(pointer, bytes);
#endif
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
