#include "utf8.h"

#include <array>
#include <cstdio>
#include <memory>

namespace {
std::FILE* open_file(const char* path, const char* mode) {
#ifdef _WIN32
    std::FILE* result = nullptr;
    return fopen_s(&result, path, mode) == 0 ? result : nullptr;
#else
    return std::fopen(path, mode);
#endif
}
} // namespace
int main(int argc, char** argv) {
    if (argc != 3) {
        return 2;
    }
    std::unique_ptr<std::FILE, decltype(&std::fclose)> input(open_file(argv[1], "rb"),
                                                             &std::fclose);
    std::unique_ptr<std::FILE, decltype(&std::fclose)> output(open_file(argv[2], "wb"),
                                                              &std::fclose);
    if (!input || !output) {
        return 3;
    }
    int failure = 0;
    int length;
    while ((length = std::fgetc(input.get())) != EOF) {
        const auto amount = static_cast<size_t>(length);
        auto bytes = std::make_unique<unsigned char[]>(amount != 0 ? amount : 1);
        if (std::fread(bytes.get(), 1, amount, input.get()) != amount) {
            failure = 4;
            break;
        }
        const auto validation = coval_utf8_validate(bytes.get(), amount);
        const std::array<unsigned char, 3> result{
            static_cast<unsigned char>(validation.valid),
            static_cast<unsigned char>(validation.scalar_count),
            static_cast<unsigned char>(validation.error_offset)};
        if (std::fwrite(result.data(), 1, result.size(), output.get()) != result.size()) {
            failure = 5;
            break;
        }
    }
    const bool failed = std::ferror(input.get()) != 0 || std::fflush(output.get()) != 0;
    const int input_closed = std::fclose(input.release());
    const int output_closed = std::fclose(output.release());
    return failure != 0 ? failure : failed || input_closed != 0 || output_closed != 0 ? 6 : 0;
}
