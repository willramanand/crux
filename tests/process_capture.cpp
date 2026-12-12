// capture_process limits: each stream keeps at most `limit` bytes and sets `truncated` only when
// a stream had more. The test re-runs itself as the chatty child (`--emit OUT ERR` writes OUT
// bytes to stdout and ERR bytes to stderr, then exits 7).
#include "crux.hpp"
#include "process_tuning.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <sys/resource.h>
#endif

namespace {
void require(bool value, const std::string& message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}
#ifdef _WIN32
DWORD_PTR affinity() {
    DWORD_PTR mask = 0, system = 0;
    require(GetProcessAffinityMask(GetCurrentProcess(), &mask, &system) && mask,
            "cannot read the process affinity");
    return mask;
}
#endif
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
        if (argc == 4 && std::string(argv[1]) == "--emit-text") {
            // ARGV[2] as hex bytes, ARGV[3] times on stdout (keeps non-ASCII out of argv).
            std::string text;
            const std::string hex = argv[2];
            for (size_t i = 0; i + 1 < hex.size(); i += 2) {
                text += static_cast<char>(std::stoi(hex.substr(i, 2), nullptr, 16));
            }
#ifdef _WIN32
            _setmode(_fileno(stdout), _O_BINARY);
#endif
            for (auto n = std::stoull(argv[3]); n > 0; --n) {
                std::fwrite(text.data(), 1, text.size(), stdout);
            }
            std::fflush(nullptr);
            return 0;
        }
        if (argc >= 3 && std::string(argv[1]) == "--dump-env") {
            for (int i = 2; i < argc; ++i) {
                const auto val = crux::environment_value(argv[i]);
                std::printf("%s=%s\n", argv[i], val ? val->c_str() : "<unset>");
            }
            std::fflush(nullptr);
            return 0;
        }
#if defined(__linux__)
        if (argc == 2 && std::string(argv[1]) == "--print-nice") {
            errno = 0;
            const int nice = getpriority(PRIO_PROCESS, 0);
            std::printf("%d", errno == 0 ? nice : -100);
            std::fflush(nullptr);
            return 0;
        }
#endif
        const std::string self = crux::executable_path().string();
#ifdef _WIN32
        if (argc == 2 && std::string(argv[1]) == "--print-affinity") {
            std::fputs(std::to_string(affinity()).c_str(), stdout);
            std::fputs("linker stderr", stderr);
            return 7;
        }
        if (GetActiveProcessorGroupCount() == 1) {
            const auto parent = affinity();
            for (const auto jobs : {1, 4, 128}) {
                const auto linked =
                    crux::capture_linker({self, "--print-affinity"}, static_cast<size_t>(jobs));
                require(linked.exit_code == 7 && linked.err == "linker stderr",
                        "linker exit status and stderr must survive capture");
                const auto mask = std::stoull(linked.out);
                require((mask & parent) == mask &&
                            std::popcount(mask) == std::min(jobs, std::popcount(parent)),
                        "linker must stay within both its job budget and inherited affinity");
                require(affinity() == parent, "linker changed the parent affinity");
            }
            bool refused = false;
            try {
                crux::capture_linker({self + ".missing.exe"}, 1);
            } catch (const std::runtime_error&) {
                refused = true;
            }
            require(refused && affinity() == parent, "failed linker launch affected the parent");
        }
#endif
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
        // Tail mode starts at a line / UTF-8 boundary, never mid-sequence (5f review nit).
        auto text = [&](const std::string& hex, size_t times, size_t limit) {
            return crux::capture_process({self, "--emit-text", hex, std::to_string(times)}, limit,
                                         true);
        };
        // "é" = C3 A9; a 101-byte tail of 2-byte sequences starts on a continuation byte.
        auto utf8 = text("c3a9", 1000, 101);
        require(utf8.truncated && utf8.out.size() == 100 &&
                    static_cast<unsigned char>(utf8.out[0]) == 0xC3,
                "tail without line breaks starts at a UTF-8 lead byte");
        // "line-1\n" x 1000 with a 20-byte tail: the partial first line is dropped.
        auto lines = text("6c696e652d310a", 1000, 20);
        require(lines.out == "line-1\nline-1\n", "tail starts at the next line");
        auto whole_tail = text("6c696e652d310a", 2, 20);
        require(!whole_tail.truncated && whole_tail.out == "line-1\nline-1\n",
                "a tail that fits is kept whole");
        // Concurrent capture_process calls isolate each child's stdout and stderr cleanly.
        constexpr size_t worker_count = 8;
        std::array<std::string, worker_count> errors;
        std::vector<std::thread> workers;
        workers.reserve(worker_count);
        for (size_t i = 0; i < worker_count; ++i) {
            workers.emplace_back([&, i] {
                try {
                    const size_t out_n = 128 + i * 37;
                    const size_t err_n = 64 + i * 29;
                    const auto res = crux::capture_process(
                        {self, "--emit", std::to_string(out_n), std::to_string(err_n)}, 10000);
                    if (res.exit_code != 7 || res.out != std::string(out_n, 'o') ||
                        res.err != std::string(err_n, 'e')) {
                        errors[i] = "concurrent capture mismatch";
                    }
                } catch (const std::exception& e) {
                    errors[i] = e.what();
                }
            });
        }
        for (auto& w : workers) {
            w.join();
        }
        for (const auto& err : errors) {
            require(err.empty(), err);
        }
        // Child-only environment block: underscore vs letter keys (Windows CompareStringOrdinal
        // uppercase ordinal sort) are all visible to the child without mutating the parent.
        const std::vector<std::pair<std::string, std::string>> child_env{
            {"CRUX_CAP_Z", "z"},
            {"CRUX_CAP_A_B", "a_b"},
            {"CRUX_CAP_AA", "aa"},
            {"CRUX_CAP__UNDER", "under"},
        };
        const std::vector<std::string> unset_env{"CRUX_CAP_Z"};
        const auto env_res = crux::capture_process(
            {self, "--dump-env", "CRUX_CAP_A_B", "CRUX_CAP_AA", "CRUX_CAP__UNDER", "CRUX_CAP_Z"},
            10000, false, 0, nullptr, &unset_env, &child_env);
        require(env_res.exit_code == 0, "dump-env child exited nonzero");
        std::string normalized = env_res.out;
        normalized.erase(std::remove(normalized.begin(), normalized.end(), '\r'), normalized.end());
        require(normalized == "CRUX_CAP_A_B=a_b\nCRUX_CAP_AA=aa\nCRUX_CAP__UNDER=under\n"
                              "CRUX_CAP_Z=z\n",
                "unexpected child environment output: " + normalized);
        require(!crux::environment_value("CRUX_CAP_A_B").has_value() &&
                    !crux::environment_value("CRUX_CAP_AA").has_value(),
                "capture_process must not mutate parent environment");
#if defined(__linux__)
        // --priority=below-normal: from a pool worker lowered to nice 10 (tune_worker_thread), a
        // toolchain child inherits the lowered nice, while a `user_program` child (the user's
        // test / run / bench binary) keeps this process's own nice (run_at_process_priority).
        errno = 0;
        const int base_nice = getpriority(PRIO_PROCESS, 0);
        require(errno == 0, "getpriority failed");
        if (base_nice < 10) {
            crux::set_process_priority(crux::ProcessPriority::BelowNormal);
            std::string tool_nice, user_nice, failure;
            std::thread worker([&] {
                try {
                    crux::tune_worker_thread();
                    tool_nice = crux::capture_process({self, "--print-nice"}).out;
                    user_nice =
                        crux::capture_process({self, "--print-nice"}, SIZE_MAX, false, 0, nullptr,
                                              nullptr, nullptr, nullptr, false, true)
                            .out;
                } catch (const std::exception& e) {
                    failure = e.what();
                }
            });
            worker.join();
            require(failure.empty(), failure);
            require(tool_nice == "10", "toolchain child from a lowered worker: nice " + tool_nice);
            require(user_nice == std::to_string(base_nice),
                    "user program from a lowered worker: nice " + user_nice + ", want " +
                        std::to_string(base_nice));
        }
#endif
        std::puts("Process capture tests passed.");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Process capture test failed: %s\n", error.what());
        return 1;
    }
}
