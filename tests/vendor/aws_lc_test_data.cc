// Stand-in for AWS-LC's generated crypto_test_data.cc (upstream builds it with Go's
// util/embed_test_data.go): the vendored test harness reads the same files from the extracted tree
// instead of embedding them. Test-only, never shipped (vendored-c.md step 4 slice 2).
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
    size_t n;
    while ((n = std::fread(buffer, 1, sizeof(buffer), file)) > 0) {
        data.append(buffer, n);
    }
    std::fclose(file);
    return data;
}
