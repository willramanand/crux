#include "interner.hpp"

#include <cstdlib>
#include <cstring>
#include <ostream>
#include <stdexcept>

namespace crux {
namespace {

uint64_t read_u64_unaligned(const char* p) noexcept {
    uint64_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

uint64_t fmix64(uint64_t k) noexcept {
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdULL;
    k ^= k >> 33;
    k *= 0xc4ceb9fe1a85ec53ULL;
    k ^= k >> 33;
    return k;
}

// Fast 64-bit hash with strong avalanche across both top 6 bits (shard) and low 12 bits (TLS).
uint64_t hash_sv64(std::string_view sv) noexcept {
    const char* data = sv.data();
    size_t len = sv.size();
    uint64_t h = 0x9e3779b97f4a7c15ULL ^ (static_cast<uint64_t>(len) * 0xbf58476d1ce4e5b9ULL);
    while (len >= 8) {
        const uint64_t w = read_u64_unaligned(data);
        h ^= fmix64(w);
        h = (h << 27) | (h >> 37);
        h = h * 5ULL + 0x52dce729ULL;
        data += 8;
        len -= 8;
    }
    uint64_t tail = 0;
    for (size_t i = 0; i < len; ++i) {
        tail |= static_cast<uint64_t>(static_cast<unsigned char>(data[i])) << (8 * i);
    }
    h ^= tail;
    return fmix64(h);
}

struct TlsCacheSlot {
    uint64_t hash64 = 0;
    uint32_t len = 0;
    SymbolId id = 0;
};

} // namespace

size_t StringInterner::SvHash::operator()(std::string_view sv) const noexcept {
    return static_cast<size_t>(hash_sv64(sv));
}

const std::string& StringInterner::empty_string() noexcept {
    static const std::string* s = []() noexcept {
        try {
            return new std::string();
        } catch (...) {
            std::abort();
        }
    }();
    return *s;
}

StringInterner& StringInterner::instance() noexcept {
    // Immortal singleton: avoids static destruction order issues while remaining reachable
    // from a static pointer root for leak sanitizers.
    static StringInterner* inst = []() noexcept {
        try {
            return new StringInterner(true);
        } catch (...) {
            std::abort();
        }
    }();
    return *inst;
}

StringInterner::StringInterner(bool is_singleton)
    : is_singleton_(is_singleton),
      pages_(std::make_unique<std::array<std::atomic<Page*>, kMaxPages>>()) {
    for (auto& p : *pages_) {
        p.store(nullptr, std::memory_order_relaxed);
    }
    seed_builtins();
}

StringInterner::~StringInterner() {
    if (is_singleton_) {
        return;
    }
    // Clear shard maps before freeing backing pages because shard keys are string_views into
    // Page::slots strings.
    for (auto& shard : shards_) {
        shard.map.clear();
    }
    if (pages_) {
        for (auto& p : *pages_) {
            delete p.load(std::memory_order_relaxed);
        }
    }
}

void StringInterner::seed_builtins() {
    Page* page0 = new Page();
    page0->slots[kEmptySymbolId] = "";
    static constexpr const char* kBuiltins[kBuiltinSymbolCount] = {
        "void", "bool", "i8",  "i16",  "i32", "i64", "i128", "u8",    "u16",   "u32",
        "u64",  "u128", "f16", "bf16", "f32", "f64", "char", "isize", "usize",
    };
    for (uint32_t i = 0; i < kBuiltinSymbolCount; ++i) {
        const SymbolId id = i + 1;
        page0->slots[id] = kBuiltins[i];
    }
    (*pages_)[0].store(page0, std::memory_order_release);
    next_id_.store(kBuiltinSymbolCount + 1, std::memory_order_release);
    published_count_.store(kBuiltinSymbolCount + 1, std::memory_order_release);
    for (uint32_t i = 0; i < kBuiltinSymbolCount; ++i) {
        const SymbolId id = i + 1;
        const std::string_view sv(page0->slots[id]);
        const uint64_t h = hash_sv64(sv);
        shards_[h >> 58].map.emplace(sv, id);
    }
}

StringInterner::Page* StringInterner::ensure_page(uint32_t page_idx) {
    Page* page = (*pages_)[page_idx].load(std::memory_order_acquire);
    if (page) {
        return page;
    }
    std::lock_guard<std::mutex> lock(page_mu_);
    page = (*pages_)[page_idx].load(std::memory_order_relaxed);
    if (!page) {
        page = new Page();
        (*pages_)[page_idx].store(page, std::memory_order_release);
    }
    return page;
}

SymbolId StringInterner::intern(std::string_view sv) {
    if (sv.empty()) {
        return kEmptySymbolId;
    }
    const uint64_t h = hash_sv64(sv);
    thread_local std::array<TlsCacheSlot, kTlsCacheSize> tls_cache{};
    TlsCacheSlot* tls_slot = nullptr;
    if (is_singleton_) {
        tls_slot = &tls_cache[h & (kTlsCacheSize - 1)];
        if (tls_slot->id != kEmptySymbolId && tls_slot->hash64 == h && tls_slot->len == sv.size() &&
            str(tls_slot->id) == sv) {
            return tls_slot->id;
        }
    }

    Shard& shard = shards_[h >> 58];
    SymbolId id = kEmptySymbolId;
    {
        std::lock_guard<std::mutex> lock(shard.mu);
        if (const auto it = shard.map.find(sv); it != shard.map.end()) {
            id = it->second;
        } else {
            uint32_t cur = next_id_.load(std::memory_order_relaxed);
            for (;;) {
                if ((cur >> kPageShift) >= kMaxPages) {
                    throw std::length_error("string interner symbol capacity exceeded");
                }
                if (next_id_.compare_exchange_weak(cur, cur + 1, std::memory_order_relaxed,
                                                   std::memory_order_relaxed)) {
                    id = cur;
                    break;
                }
            }
            const uint32_t page_idx = id >> kPageShift;
            Page* page = ensure_page(page_idx);
            std::string& slot_str = page->slots[id & kPageMask];
            slot_str.assign(sv.data(), sv.size());
            shard.map.emplace(std::string_view(slot_str), id);
            published_count_.fetch_add(1, std::memory_order_release);
        }
    }

    if (tls_slot && sv.size() <= UINT32_MAX) {
        tls_slot->hash64 = h;
        tls_slot->len = static_cast<uint32_t>(sv.size());
        tls_slot->id = id;
    }
    return id;
}

std::ostream& operator<<(std::ostream& out, InternedString s) {
    return out << s.str();
}

} // namespace crux
