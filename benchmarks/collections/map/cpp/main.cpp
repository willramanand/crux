// R5.10b bench twin (C++): std::unordered_map / unordered_set with the same rows, keys and op
// counts as ../crux/main.cx. absl::flat_hash_map is not on the host (bench-ref not fetched):
// scripts/bench_collections.py notes the missing comparator. Prints `<row> <n> <ns per op>`.
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <unordered_map>
#include <unordered_set>

namespace {

std::uint64_t key(std::uint64_t i) {
    return i * 0x9E3779B97F4A7C15ull;
}

void report(const char* row, std::uint64_t n, std::chrono::nanoseconds t, std::uint64_t ops) {
    const auto ps = static_cast<std::uint64_t>(t.count()) * 1000 / ops;
    std::printf("%s %llu %llu.%llu\n", row, static_cast<unsigned long long>(n),
                static_cast<unsigned long long>(ps / 1000),
                static_cast<unsigned long long>(ps % 1000 / 100));
}

using Clock = std::chrono::steady_clock;

void bench(std::uint64_t n, std::uint64_t& acc) {
    std::uint64_t rounds = 4000000 / n;
    if (rounds == 0) {
        rounds = 1;
    }
    const std::uint64_t ops = rounds * n;
    auto t = Clock::now();
    for (std::uint64_t r = 0; r < rounds; ++r) {
        std::unordered_map<std::uint64_t, std::uint64_t> m;
        for (std::uint64_t i = 0; i < n; ++i) {
            m.insert_or_assign(key(i), i);
        }
        acc += m.size();
    }
    report("map_insert", n, Clock::now() - t, ops);
    std::unordered_map<std::uint64_t, std::uint64_t> m;
    for (std::uint64_t i = 0; i < n; ++i) {
        m.insert_or_assign(key(i), i);
    }
    t = Clock::now();
    for (std::uint64_t r = 0; r < rounds; ++r) {
        for (std::uint64_t i = 0; i < n; ++i) {
            auto it = m.find(key(i));
            if (it != m.end()) {
                acc += it->second;
            }
        }
    }
    report("map_get_hit", n, Clock::now() - t, ops);
    t = Clock::now();
    for (std::uint64_t r = 0; r < rounds; ++r) {
        for (std::uint64_t i = 0; i < n; ++i) {
            if (m.contains(key(i + n))) {
                acc += 1;
            }
        }
    }
    report("map_get_miss", n, Clock::now() - t, ops);
    t = Clock::now();
    for (std::uint64_t r = 0; r < rounds; ++r) {
        for (std::uint64_t i = 0; i < n; ++i) {
            auto it = m.find(key(i));
            if (it != m.end()) {
                acc += it->second;
                m.erase(it);
            }
        }
        for (std::uint64_t i = 0; i < n; ++i) {
            m.insert_or_assign(key(i), i);
        }
    }
    report("map_remove_insert", n, Clock::now() - t, ops);
    t = Clock::now();
    for (std::uint64_t r = 0; r < rounds; ++r) {
        std::unordered_set<std::uint64_t> s;
        for (std::uint64_t i = 0; i < n; ++i) {
            s.insert(key(i));
        }
        acc += s.size();
    }
    report("set_insert", n, Clock::now() - t, ops);
    std::unordered_set<std::uint64_t> s;
    for (std::uint64_t i = 0; i < n; ++i) {
        s.insert(key(i));
    }
    t = Clock::now();
    for (std::uint64_t r = 0; r < rounds; ++r) {
        for (std::uint64_t i = 0; i < n; ++i) {
            if (s.contains(key(i))) {
                acc += 1;
            }
        }
    }
    report("set_contains", n, Clock::now() - t, ops);
}

} // namespace

int main() {
    std::uint64_t acc = 0;
    for (std::uint64_t n : {8ull, 64ull, 1000ull, 100000ull, 1000000ull}) {
        bench(n, acc);
    }
    std::printf("checksum %llu\n", static_cast<unsigned long long>(acc));
    return 0;
}
