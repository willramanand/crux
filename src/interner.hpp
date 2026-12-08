#pragma once

#include <array>
#include <atomic>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iosfwd>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace crux {

using SymbolId = uint32_t;

inline constexpr SymbolId kEmptySymbolId = 0;
inline constexpr SymbolId kVoidSymbolId = 1;
inline constexpr uint32_t kBuiltinSymbolCount = 19;

// Thread-safe, lock-free-read string interner mapping strings to 32-bit SymbolIds.
// - SymbolId 0 is "" (empty string).
// - SymbolId 1..19 are pre-seeded built-in type names matching TypeName::builtin_text.
// - Read table uses a 2-level segmented page array (4096 std::string slots per page)
//   so std::string addresses never move/reallocate and str(id) is zero-mutex acquire-load.
// - Insertion uses 64 hash shards fronted by a 4096-slot lock-free thread_local cache.
class StringInterner {
  public:
    static constexpr uint32_t kPageShift = 12;
    static constexpr uint32_t kPageSize = 1u << kPageShift; // 4096
    static constexpr uint32_t kPageMask = kPageSize - 1;
    static constexpr uint32_t kMaxPages = 1u << 16; // 268M symbols
    static constexpr uint32_t kShardCount = 64;
    static constexpr uint32_t kTlsCacheSize = 4096;

    struct Page {
        std::array<std::string, kPageSize> slots;
    };

    StringInterner() : StringInterner(false) {}
    ~StringInterner();

    StringInterner(const StringInterner&) = delete;
    StringInterner& operator=(const StringInterner&) = delete;

    static StringInterner& instance() noexcept;

    SymbolId intern(std::string_view sv);

    const std::string& str(SymbolId id) const noexcept {
        const uint32_t page_idx = id >> kPageShift;
        const uint32_t slot_idx = id & kPageMask;
        if (page_idx >= kMaxPages || !pages_) {
            return empty_string();
        }
        const Page* page = (*pages_)[page_idx].load(std::memory_order_acquire);
        if (!page) {
            return empty_string();
        }
        return page->slots[slot_idx];
    }

    // Number of distinct strings published (including empty string 0 and builtins 1..19).
    uint32_t size() const noexcept {
        return published_count_.load(std::memory_order_acquire);
    }

  private:
    explicit StringInterner(bool is_singleton);

    struct SvHash {
        size_t operator()(std::string_view sv) const noexcept;
    };
    struct Shard {
        std::mutex mu;
        std::unordered_map<std::string_view, SymbolId, SvHash, std::equal_to<>> map;
    };

    static const std::string& empty_string() noexcept;
    Page* ensure_page(uint32_t page_idx);
    void seed_builtins();

    bool is_singleton_ = false;
    std::unique_ptr<std::array<std::atomic<Page*>, kMaxPages>> pages_;
    std::atomic<uint32_t> next_id_{0};
    std::atomic<uint32_t> published_count_{0};
    std::mutex page_mu_;
    std::array<Shard, kShardCount> shards_{};
};

// 4-byte interned string handle, drop-in compatible with std::string_view / const std::string&.
class InternedString {
    SymbolId id_ = kEmptySymbolId;

    struct RawTag {};
    constexpr InternedString(RawTag, SymbolId id) noexcept : id_(id) {}

  public:
    constexpr InternedString() noexcept = default;
    InternedString(std::string_view sv) : id_(StringInterner::instance().intern(sv)) {}
    InternedString(const std::string& s)
        : id_(StringInterner::instance().intern(std::string_view(s))) {}
    InternedString(const char* s)
        : id_(s ? StringInterner::instance().intern(std::string_view(s)) : kEmptySymbolId) {}

    static constexpr InternedString from_id(SymbolId id) noexcept {
        return InternedString(RawTag{}, id);
    }

    InternedString& operator=(std::string_view sv) {
        id_ = StringInterner::instance().intern(sv);
        return *this;
    }
    InternedString& operator=(const std::string& s) {
        id_ = StringInterner::instance().intern(std::string_view(s));
        return *this;
    }
    InternedString& operator=(const char* s) {
        id_ = s ? StringInterner::instance().intern(std::string_view(s)) : kEmptySymbolId;
        return *this;
    }

    constexpr SymbolId id() const noexcept {
        return id_;
    }
    constexpr SymbolId symbol_id() const noexcept {
        return id_;
    }

    const std::string& str() const noexcept {
        return StringInterner::instance().str(id_);
    }
    operator const std::string&() const noexcept {
        return str();
    }
    operator std::string_view() const noexcept {
        return str();
    }

    constexpr bool empty() const noexcept {
        return id_ == kEmptySymbolId;
    }
    size_t size() const noexcept {
        return str().size();
    }
    const char* c_str() const noexcept {
        return str().c_str();
    }
    const char* data() const noexcept {
        return str().data();
    }

    constexpr void clear() noexcept {
        id_ = kEmptySymbolId;
    }
    constexpr void swap(InternedString& other) noexcept {
        std::swap(id_, other.id_);
    }

    char operator[](size_t index) const noexcept {
        return str()[index];
    }
    char front() const noexcept {
        return str().front();
    }
    char back() const noexcept {
        return str().back();
    }
    auto begin() const noexcept {
        return str().begin();
    }
    auto end() const noexcept {
        return str().end();
    }

    bool starts_with(std::string_view prefix) const noexcept {
        return std::string_view(str()).starts_with(prefix);
    }
    bool starts_with(char ch) const noexcept {
        return std::string_view(str()).starts_with(ch);
    }
    bool ends_with(std::string_view suffix) const noexcept {
        return std::string_view(str()).ends_with(suffix);
    }
    bool ends_with(char ch) const noexcept {
        return std::string_view(str()).ends_with(ch);
    }
    size_t find(std::string_view needle, size_t pos = 0) const noexcept {
        return str().find(needle, pos);
    }
    size_t find(char ch, size_t pos = 0) const noexcept {
        return str().find(ch, pos);
    }
    size_t rfind(std::string_view needle, size_t pos = std::string::npos) const noexcept {
        return str().rfind(needle, pos);
    }
    size_t rfind(char ch, size_t pos = std::string::npos) const noexcept {
        return str().rfind(ch, pos);
    }
    std::string substr(size_t pos = 0, size_t count = std::string::npos) const {
        return str().substr(pos, count);
    }

    friend constexpr bool operator==(InternedString a, InternedString b) noexcept {
        return a.id_ == b.id_;
    }
    friend bool operator==(InternedString a, std::string_view b) noexcept {
        return std::string_view(a.str()) == b;
    }
    friend bool operator==(InternedString a, const std::string& b) noexcept {
        return a.str() == b;
    }
    friend bool operator==(InternedString a, const char* b) noexcept {
        return b ? a.str() == b : a.empty();
    }

    friend std::strong_ordering operator<=>(InternedString a, InternedString b) noexcept {
        return a.id_ == b.id_ ? std::strong_ordering::equal : (a.str() <=> b.str());
    }
    friend std::strong_ordering operator<=>(InternedString a, std::string_view b) noexcept {
        return std::string_view(a.str()) <=> b;
    }
    friend std::strong_ordering operator<=>(InternedString a, const std::string& b) noexcept {
        return a.str() <=> b;
    }
    friend std::strong_ordering operator<=>(InternedString a, const char* b) noexcept {
        return std::string_view(a.str()) <=> (b ? std::string_view(b) : std::string_view{});
    }

    friend std::string operator+(InternedString a, InternedString b) {
        return a.str() + b.str();
    }
    friend std::string operator+(InternedString a, const std::string& b) {
        return a.str() + b;
    }
    friend std::string operator+(const std::string& a, InternedString b) {
        return a + b.str();
    }
    friend std::string operator+(InternedString a, std::string_view b) {
        std::string out;
        out.reserve(a.size() + b.size());
        out += a.str();
        out += b;
        return out;
    }
    friend std::string operator+(std::string_view a, InternedString b) {
        std::string out;
        out.reserve(a.size() + b.size());
        out += a;
        out += b.str();
        return out;
    }
    friend std::string operator+(InternedString a, const char* b) {
        return a.str() + (b ? b : "");
    }
    friend std::string operator+(const char* a, InternedString b) {
        return std::string(a ? a : "") + b.str();
    }
    friend std::string operator+(InternedString a, char b) {
        return a.str() + b;
    }
    friend std::string operator+(char a, InternedString b) {
        return a + b.str();
    }

    friend std::ostream& operator<<(std::ostream& out, InternedString s);
};

static_assert(sizeof(InternedString) == sizeof(SymbolId), "InternedString must remain 4 bytes");

} // namespace crux

template <> struct std::hash<crux::InternedString> {
    size_t operator()(crux::InternedString s) const noexcept {
        return std::hash<crux::SymbolId>{}(s.id());
    }
};
