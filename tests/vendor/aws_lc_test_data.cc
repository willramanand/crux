// Stand-in for AWS-LC's generated crypto_test_data.cc (upstream builds it with Go's
// util/embed_test_data.go): the vendored test harness reads the same files from the extracted tree
// instead of embedding them. Test-only, never shipped (vendored-c.md step 4 slice 2).
// compile_commands.json does not list this file (tests/vendor/test_vendor_aws_lc_upstream.py
// compiles it), so clang-tidy (G8) parses it without the harness flags: the two guards below
// give it what the harness passes, and an unset root fails loudly at the first open.
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS 1 // NOLINT(bugprone-reserved-identifier): MSVC CRT switch
#endif
#ifndef CRUX_AWS_LC_TEST_DATA_ROOT
#define CRUX_AWS_LC_TEST_DATA_ROOT "<CRUX_AWS_LC_TEST_DATA_ROOT unset>"
#endif
#include <cstdio>
#include <cstdlib>
#include <string>

std::string GetTestData(const char* path) {
    std::string full = std::string(CRUX_AWS_LC_TEST_DATA_ROOT) + "/" + path;
    std::FILE* file = std::fopen(full.c_str(), "rb");
    if (file == nullptr) {
        std::fprintf(stderr, "GetTestData: cannot open %s\n", full.c_str());
        std::abort();
    }
    std::string data;
    char buffer[1 << 16];
    // A short read ends the loop (end of file or error), so no read follows a failed one.
    for (;;) {
        const size_t n = std::fread(buffer, 1, sizeof(buffer), file);
        data.append(buffer, n);
        if (n < sizeof(buffer)) {
            break;
        }
    }
    const bool failed = std::ferror(file) != 0;
    std::fclose(file);
    if (failed) {
        std::fprintf(stderr, "GetTestData: cannot read %s\n", full.c_str());
        std::abort();
    }
    return data;
}
