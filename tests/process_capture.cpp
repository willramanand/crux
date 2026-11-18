// capture_process limits: each stream keeps at most `limit` bytes and sets `truncated` only when
// a stream had more. The test re-runs itself as the chatty child (`--emit OUT ERR` writes OUT
// bytes to stdout and ERR bytes to stderr, then exits 7).
#include "crux.hpp"

#include <algorithm>
#include <cstdio>
#include <stdexcept>
#include <string>

namespace {
void require(bool value, const std::string& message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}
int emit(size_t out, size_t err) {
    const std::string chunk(4096, 'o'), error_chunk(4096, 'e');
    for (size_t written = 0; written < out; written += chunk.size()) {
        std::fwrite(chunk.data(), 1, std::min(chunk.size(), out - written), stdout);
    }
    for (size_t written = 0; written < err; written += error_chunk.size()) {
        std::fwrite(error_chunk.data(), 1, std::min(error_chunk.size(), err - written), stderr);
    }
    std::fflush(nullptr);
    return 7;
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 4 && std::string(argv[1]) == "--emit") {
            return emit(std::stoull(argv[2]), std::stoull(argv[3]));
        }
        const std::string self = crux::executable_path().string();
        auto run = [&](size_t out, size_t err, size_t limit) {
            return crux::capture_process({self, "--emit", std::to_string(out), std::to_string(err)},
                                         limit);
        };
        // A chatty child (1 MiB on each stream) against a 1000-byte limit: both cut, flagged,
        // and the child still ran to completion (its exit status survives).
        auto chatty = run(1 << 20, 1 << 20, 1000);
        require(chatty.exit_code == 7, "child exit status is kept");
        require(chatty.truncated, "output past the limit sets truncated");
        require(chatty.out == std::string(1000, 'o') && chatty.err == std::string(1000, 'e'),
                "each stream keeps exactly the first `limit` bytes");
        // Exactly the limit is not truncation; one byte more on either stream is.
        auto exact = run(1000, 1000, 1000);
        require(!exact.truncated && exact.out.size() == 1000 && exact.err.size() == 1000,
                "output of exactly the limit is complete");
        require(run(1001, 0, 1000).truncated, "one stdout byte past the limit is truncation");
        require(run(0, 1001, 1000).truncated, "one stderr byte past the limit is truncation");
        // The default is unbounded.
        auto whole = crux::capture_process({self, "--emit", "300000", "5"});
        require(!whole.truncated && whole.out.size() == 300000 && whole.err.size() == 5,
                "unlimited capture keeps everything");
        std::puts("Process capture tests passed.");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Process capture test failed: %s\n", error.what());
        return 1;
    }
}
