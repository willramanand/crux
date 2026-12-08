// P3.2 parser hook (frontend-crux.md "C ABI seam"): under --frontend=crux, parse() and
// parse_lazy_body run the Crux parser (compiler/src/syntax/parse.cx via cxf_parse) and its AST
// arena is rebuilt here into the C++ Module / lazy body (ast_schema.hpp = the field list). The
// Reader bounds every id, index and offset of the view: a malformed view is E9000, never UB.
// `unsupported` falls back to the C++ parser (counted: CRUX_INTERNAL_PARSE_STATS=1 prints
// `parse fallback <n> of <m>` and `lazy fallback <n> of <m>` at exit).
// CRUX_INTERNAL_AST_ROUNDTRIP=1 (test-only) runs the C++ parser instead, exports its result with
// ast_export.cpp and imports that back, proving the arena format carries every parsed field.
#include "daemon_cache.hpp"
#include "frontend_cx/ast_schema.hpp"
#include "frontend_cx/bridge.hpp"
#include "frontend_cx/host.hpp"
#include "stack.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string_view>
#include <tuple>
#include <unordered_map>

namespace crux::frontend_cx {
namespace ast {
namespace {
template <class T> constexpr uint32_t enum_max();
template <> constexpr uint32_t enum_max<TargetPredicate::Kind>() {
    return TargetPredicate::Not;
}
template <> constexpr uint32_t enum_max<Expr::Literal>() {
    return static_cast<uint32_t>(Expr::Literal::DirEntries);
}
template <> constexpr uint32_t enum_max<Abi>() {
    return static_cast<uint32_t>(Abi::VectorCall);
}
template <> constexpr uint32_t enum_max<Function::CAbi>() {
    return static_cast<uint32_t>(Function::CAbi::Local);
}
template <> constexpr uint32_t enum_max<Type::Form>() {
    return Type::FnPointer;
}
template <> constexpr uint32_t enum_max<Expr::Kind>() {
    return Expr::PointerMethod;
}
template <> constexpr uint32_t enum_max<Stmt::Kind>() {
    return Stmt::ConstFor;
}
template <> constexpr uint32_t enum_max<MatchPattern::Kind>() {
    return static_cast<uint32_t>(MatchPattern::Kind::Variant);
}

[[noreturn]] void malformed(const std::string& what) {
    throw Malformed(what);
}

class Reader {
  public:
    Reader(const CxfAst& view, const ImportLimits& limits) : v(view), limits(limits) {
        validate();
        budget = uint64_t{8} * v.node_count + 64;
    }

    uint32_t root() const {
        return v.root;
    }
    // The node `id` of kind `kind` read into `x` (its pairs all consumed).
    template <class X> void read(uint32_t id, X& x) {
        Enter entered(*this, id, KindOf<X>::value);
        schema(*this, x);
        entered.done();
        remember(id, &x);
    }
    // The Module node with the literal flags.
    void module(uint32_t id, ImportedModule& out) {
        Enter entered(*this, id, k_module);
        schema(*this, out.module);
        flag(CxfTag_text_literals, out.text_literals);
        flag(CxfTag_c_text_literals, out.c_text_literals);
        entered.done();
    }

    // Visitor (ast_schema.hpp).
    void span(Span& s) {
        const uint32_t id = cur().id;
        s = {v.starts[id], v.ends[id]};
    }
    void text(std::string& s) {
        s = string(v.texts[cur().id]);
    }
    void text(InternedString& s) {
        s = string(v.texts[cur().id]);
    }
    template <class K> void kind(K& k) {
        const uint32_t sub = v.subs[cur().id];
        if (sub > enum_max<K>()) {
            malformed("sub-kind " + std::to_string(sub) + " out of range");
        }
        k = static_cast<K>(sub);
    }
    void str(uint32_t tag, std::string& s) {
        if (const auto id = one(tag)) {
            s = string(*id);
        }
    }
    void str(uint32_t tag, CompactString& s) {
        if (const auto id = one(tag)) {
            s = string(*id);
        }
    }
    void opt_str(uint32_t tag, std::optional<std::string>& s) {
        if (const auto id = one(tag)) {
            s = string(*id);
        }
    }
    void flag(uint32_t tag, bool& b) {
        if (const auto value = one(tag)) {
            b = boolean(*value);
        }
    }
    template <class T> void num(uint32_t tag, T& x, T /*fallback*/) {
        if (const auto value = one(tag)) {
            x = small<T>(*value);
        }
    }
    template <class T> void wide(uint32_t tag, uint32_t hi, T& x, T /*fallback*/) {
        if (const auto value = wide_value(tag, hi)) {
            x = static_cast<T>(*value);
        }
    }
    template <class T> void opt_wide(uint32_t tag, uint32_t hi, std::optional<T>& x) {
        if (const auto value = wide_value(tag, hi)) {
            x = static_cast<T>(*value);
        }
    }
    void strs(uint32_t tag, std::vector<std::string>& values) {
        const auto [first, last] = take_range(tag);
        if (first == last) {
            return;
        }
        values.reserve(values.size() + (last - first));
        for (size_t i = first; i < last; ++i) {
            values.push_back(string(pair_pool[i].second));
        }
    }
    template <class T> void nums(uint32_t tag, std::vector<T>& values) {
        const auto [first, last] = take_range(tag);
        if (first == last) {
            return;
        }
        values.reserve(values.size() + (last - first));
        for (size_t i = first; i < last; ++i) {
            values.push_back(small<T>(pair_pool[i].second));
        }
    }
    void bools(uint32_t tag, std::vector<bool>& values) {
        const auto [first, last] = take_range(tag);
        if (first == last) {
            return;
        }
        values.reserve(values.size() + (last - first));
        for (size_t i = first; i < last; ++i) {
            values.push_back(boolean(pair_pool[i].second));
        }
    }
    void span_field(uint32_t tag, uint32_t end_tag, Span& s) {
        const auto start = one(tag);
        const auto end = one(end_tag);
        if (!start != !end) {
            malformed("a Span field without its other half");
        }
        if (start) {
            s = checked_span(*start, *end);
        }
    }
    void spans(uint32_t tag, uint32_t end_tag, std::vector<Span>& values) {
        const auto [s_first, s_last] = take_range(tag);
        const auto [e_first, e_last] = take_range(end_tag);
        const size_t count = s_last - s_first;
        if (count != e_last - e_first) {
            malformed("a Span list without its other half");
        }
        if (count == 0) {
            return;
        }
        values.reserve(values.size() + count);
        for (size_t i = 0; i < count; ++i) {
            values.push_back(
                checked_span(pair_pool[s_first + i].second, pair_pool[e_first + i].second));
        }
    }
    void type(uint32_t tag, Type& t) {
        if (const auto id = one(tag)) {
            t = type_at(*id);
        }
    }
    void type(uint32_t tag, CompactType& t) {
        if (const auto id = one(tag)) {
            t = type_at(*id);
        }
    }
    void opt_type(uint32_t tag, std::optional<Type>& t) {
        if (const auto id = one(tag)) {
            t = type_at(*id);
        }
    }
    void opt_type(uint32_t tag, OptionalType& t) {
        if (const auto id = one(tag)) {
            t = type_at(*id);
        }
    }
    void types(uint32_t tag, std::vector<Type>& values) {
        const auto [first, last] = take_range(tag);
        if (first == last) {
            return;
        }
        values.reserve(values.size() + (last - first));
        for (size_t i = first; i < last; ++i) {
            values.push_back(type_at(pair_pool[i].second));
        }
    }
    void type_rows(uint32_t tag, std::vector<std::vector<Type>>& rows) {
        const auto [first, last] = take_range(tag);
        if (first == last) {
            return;
        }
        rows.reserve(rows.size() + (last - first));
        for (size_t i = first; i < last; ++i) {
            const uint32_t id = pair_pool[i].second;
            Enter entered(*this, id, k_list);
            std::vector<Type> row;
            const auto [r_first, r_last] = take_range(CxfTag_item);
            row.reserve(r_last - r_first);
            for (size_t j = r_first; j < r_last; ++j) {
                row.push_back(type_at(pair_pool[j].second));
            }
            entered.done();
            rows.push_back(std::move(row));
        }
    }
    void type_args(uint32_t tag, std::shared_ptr<const TypeArguments>& args) {
        if (const auto id = one(tag)) {
            args = args_at(*id);
        }
    }
    void type_args_list(uint32_t tag, std::vector<std::shared_ptr<const TypeArguments>>& list) {
        const auto [first, last] = take_range(tag);
        if (first == last) {
            return;
        }
        list.reserve(list.size() + (last - first));
        for (size_t i = first; i < last; ++i) {
            const uint32_t id = pair_pool[i].second;
            list.push_back(id ? args_at(id) : nullptr);
        }
    }
    void expr(uint32_t tag, E& e) {
        if (const auto id = one(tag)) {
            e = unique<Expr>(*id);
        }
    }
    void shared_expr(uint32_t tag, std::shared_ptr<const Expr>& e) {
        if (const auto id = one(tag)) {
            e = shared<Expr>(*id);
        }
    }
    void exprs(uint32_t tag, std::vector<E>& values) {
        const auto [first, last] = take_range(tag);
        if (first == last) {
            return;
        }
        values.reserve(values.size() + (last - first));
        for (size_t i = first; i < last; ++i) {
            const uint32_t id = pair_pool[i].second;
            values.push_back(id ? unique<Expr>(id) : nullptr);
        }
    }
    void stmt(uint32_t tag, S& s) {
        if (const auto id = one(tag)) {
            s = unique<Stmt>(*id);
        }
    }
    void stmts(uint32_t tag, std::vector<S>& values) {
        const auto [first, last] = take_range(tag);
        if (first == last) {
            return;
        }
        values.reserve(values.size() + (last - first));
        for (size_t i = first; i < last; ++i) {
            const uint32_t id = pair_pool[i].second;
            values.push_back(id ? unique<Stmt>(id) : nullptr);
        }
    }
    void arms(uint32_t tag, std::vector<AstPtr<MatchArm>>& values) {
        const auto [first, last] = take_range(tag);
        if (first == last) {
            return;
        }
        values.reserve(values.size() + (last - first));
        for (size_t i = first; i < last; ++i) {
            const uint32_t id = pair_pool[i].second;
            values.push_back(id ? unique<MatchArm>(id) : nullptr);
        }
    }
    template <class X> void nodes(uint32_t tag, std::vector<X>& values) {
        const auto [first, last] = take_range(tag);
        if (first == last) {
            return;
        }
        values.reserve(values.size() + (last - first));
        for (size_t i = first; i < last; ++i) {
            const uint32_t id = pair_pool[i].second;
            X x{};
            read(id, x);
            values.push_back(std::move(x));
        }
    }
    template <class X> void shared_node(uint32_t tag, std::shared_ptr<const X>& x) {
        if (const auto id = one(tag)) {
            x = shared<X>(*id);
        }
    }
    template <class X> void shared_node(uint32_t tag, std::shared_ptr<X>& x) {
        if (const auto id = one(tag)) {
            AstArenaPauseGuard pause;
            auto node_val = std::make_shared<X>();
            read(*id, *node_val);
            x = std::move(node_val);
        }
    }
    void pattern(uint32_t tag, std::shared_ptr<MatchPattern>& p) {
        if (const auto id = one(tag)) {
            p = owned_pattern(*id);
        }
    }
    void patterns(uint32_t tag, std::vector<std::shared_ptr<MatchPattern>>& values) {
        const auto [first, last] = take_range(tag);
        if (first == last) {
            return;
        }
        values.reserve(values.size() + (last - first));
        for (size_t i = first; i < last; ++i) {
            values.push_back(owned_pattern(pair_pool[i].second));
        }
    }
    void ref(uint32_t tag, Expr*& pointer) {
        pointer = static_cast<Expr*>(pointer_to(tag, exprs_by_id));
    }
    void ref(uint32_t tag, Stmt*& pointer) {
        pointer = static_cast<Stmt*>(pointer_to(tag, stmts_by_id));
    }
    void ref(uint32_t tag, MatchArm*& pointer) {
        pointer = static_cast<MatchArm*>(pointer_to(tag, arms_by_id));
    }
    void unencoded(bool /*is_default*/, const char* /*what*/) {}

  private:
    struct Cursor {
        uint32_t id;
        // Slice [begin, end) into `pair_pool`, stably sorted by tag.
        size_t begin = 0;
        size_t end = 0;
        size_t consumed = 0;
    };
    // Scope of one node: done() at the scope's normal end rejects unread tags; the destructor
    // only pops, so a throw mid-node unwinds without a second (throwing) check.
    struct Enter {
        Reader& r;
        Enter(Reader& reader, uint32_t id, Kind kind) : r(reader) {
            r.enter(id, kind);
        }
        void done() {
            r.require_consumed();
        }
        ~Enter() {
            r.leave();
        }
        Enter(const Enter&) = delete;
        Enter& operator=(const Enter&) = delete;
    };

    const CxfAst& v;
    ImportLimits limits;
    uint64_t budget = 0;
    bool needs_refs = false;
    std::vector<Cursor> stack;
    std::vector<std::pair<uint32_t, uint32_t>> pair_pool;
    std::vector<uint8_t> open;
    std::unordered_map<uint32_t, std::shared_ptr<const void>> shared_by_id;
    std::unordered_map<uint32_t, std::shared_ptr<const TypeArguments>> args_by_id;
    std::unordered_map<uint32_t, void*> exprs_by_id, stmts_by_id, arms_by_id;

    void validate() {
        if (v.node_count == 0 || !v.kinds || !v.subs || !v.starts || !v.ends || !v.texts ||
            !v.firsts || !v.lens) {
            malformed("view without node columns");
        }
        if (v.extra_len != 0 && !v.extra) {
            malformed("view without its extra column");
        }
        if (v.string_count != 0 && !v.string_ends) {
            malformed("view without string ends");
        }
        uint64_t previous = 0;
        for (uint32_t j = 0; j < v.string_count; ++j) {
            if (v.string_ends[j] < previous) {
                malformed("string ends out of order");
            }
            previous = v.string_ends[j];
        }
        if (previous != 0 && !v.strings) {
            malformed("view without string bytes");
        }
        if (v.root == 0 || v.root >= v.node_count) {
            malformed("root " + std::to_string(v.root) + " out of bounds");
        }
        for (uint32_t k = 0; k < v.node_count; ++k) {
            const uint8_t kind = v.kinds[k];
            if (kind > k_last) {
                malformed("node " + std::to_string(k) + " kind out of range");
            }
            if (kind == k_embed || kind == k_condition_block) {
                needs_refs = true;
            }
            if (uint64_t{v.firsts[k]} + 2 * uint64_t{v.lens[k]} > v.extra_len) {
                malformed("node " + std::to_string(k) + " pairs out of bounds");
            }
            // `c enum E { ... }` without `: T` sets the synthetic `repr` field span to
            // `{brace.start, name.end}` (src/parser.cpp), so `starts[k] > ends[k]` is valid there.
            if (v.starts[k] > limits.source_size || v.ends[k] > limits.source_size ||
                (kind != k_field && v.starts[k] > v.ends[k])) {
                malformed("node " + std::to_string(k) + " span out of bounds");
            }
            if (v.texts[k] > v.string_count) {
                malformed("node " + std::to_string(k) + " text out of bounds");
            }
        }
        open.assign(v.node_count, 0);
        stack.reserve(64);
        pair_pool.reserve(256);
    }
    Cursor& cur() noexcept {
        return stack.back();
    }
    void enter(uint32_t id, Kind kind) {
        if (id == 0 || id >= v.node_count) {
            malformed("child " + std::to_string(id) + " out of bounds");
        }
        if (v.kinds[id] != kind) {
            malformed("child " + std::to_string(id) + " has kind " + std::to_string(v.kinds[id]) +
                      ", expected " + std::to_string(kind));
        }
        if (open[id]) {
            malformed("node " + std::to_string(id) + " contains itself");
        }
        if (stack.size() >= limits.depth) {
            malformed("tree deeper than " + std::to_string(limits.depth));
        }
        if (budget == 0) {
            malformed("more node visits than the view allows");
        }
        --budget;
        const size_t begin = pair_pool.size();
        const size_t count = v.lens[id];
        if (count > 0) {
            const uint32_t* at = v.extra + v.firsts[id];
            bool sorted = true;
            uint32_t prev_tag = 0;
            pair_pool.reserve(begin + count);
            for (size_t i = 0; i < count; ++i) {
                const uint32_t tag = at[2 * i];
                if (tag == CxfTag_none || tag >= CxfTag_tag_limit) {
                    pair_pool.resize(begin);
                    malformed("node " + std::to_string(id) + " has tag " + std::to_string(tag) +
                              " out of range");
                }
                if (tag < prev_tag) {
                    sorted = false;
                }
                prev_tag = tag;
                pair_pool.emplace_back(tag, at[2 * i + 1]);
            }
            if (!sorted) {
                const auto first_it = pair_pool.begin() + static_cast<std::ptrdiff_t>(begin);
                if (count <= 16) {
                    // In-place stable insertion sort: zero heap allocation for small nodes.
                    for (size_t i = begin + 1; i < begin + count; ++i) {
                        const auto key = pair_pool[i];
                        size_t j = i;
                        while (j > begin && pair_pool[j - 1].first > key.first) {
                            pair_pool[j] = pair_pool[j - 1];
                            --j;
                        }
                        pair_pool[j] = key;
                    }
                } else {
                    std::stable_sort(first_it, pair_pool.end(), [](const auto& a, const auto& b) {
                        return a.first < b.first;
                    });
                }
            }
        }
        open[id] = 1;
        stack.push_back(Cursor{id, begin, begin + count, 0});
    }
    void require_consumed() {
        const Cursor& c = cur();
        if (c.consumed != (c.end - c.begin)) {
            malformed("node " + std::to_string(c.id) + " has an unknown tag");
        }
    }
    // NOLINTNEXTLINE(bugprone-exception-escape): only shrinks pair_pool and pops stack from ~Enter
    void leave() noexcept {
        const Cursor c = cur();
        open[c.id] = 0;
        pair_pool.resize(c.begin);
        stack.pop_back();
    }
    std::pair<size_t, size_t> take_range(uint32_t tag) {
        auto& c = cur();
        if (c.begin == c.end) {
            return {c.begin, c.begin};
        }
        size_t lo = c.begin;
        const size_t n = c.end - c.begin;
        if (n <= 12) {
            while (lo < c.end && pair_pool[lo].first < tag) {
                ++lo;
            }
        } else {
            const auto first_it = pair_pool.begin() + static_cast<std::ptrdiff_t>(c.begin);
            const auto last_it = pair_pool.begin() + static_cast<std::ptrdiff_t>(c.end);
            const auto it = std::lower_bound(first_it, last_it, tag,
                                             [](const auto& p, uint32_t t) { return p.first < t; });
            lo = static_cast<size_t>(it - pair_pool.begin());
        }
        size_t hi = lo;
        while (hi < c.end && pair_pool[hi].first == tag) {
            ++hi;
        }
        c.consumed += (hi - lo);
        return {lo, hi};
    }
    std::optional<uint32_t> one(uint32_t tag) {
        const auto [lo, hi] = take_range(tag);
        if (hi - lo > 1) {
            malformed("tag " + std::to_string(tag) + " repeated in node " +
                      std::to_string(cur().id));
        }
        return lo == hi ? std::nullopt : std::optional<uint32_t>(pair_pool[lo].second);
    }
    std::optional<uint64_t> wide_value(uint32_t tag, uint32_t hi) {
        const auto low = one(tag);
        const auto high = one(hi);
        if (high && !low) {
            malformed("a high word without its number");
        }
        if (!low) {
            return std::nullopt;
        }
        return uint64_t{*low} | (uint64_t{high.value_or(0)} << 32);
    }
    static bool boolean(uint32_t value) {
        if (value > 1) {
            malformed("bool value " + std::to_string(value));
        }
        return value == 1;
    }
    template <class T> static T small(uint32_t value) {
        if constexpr (std::is_enum_v<T>) {
            if (value > enum_max<T>()) {
                malformed("enum value " + std::to_string(value) + " out of range");
            }
            return static_cast<T>(value);
        } else if constexpr (std::is_same_v<T, bool>) {
            return boolean(value);
        } else if constexpr (std::is_signed_v<T>) {
            return static_cast<T>(static_cast<int32_t>(value));
        } else {
            if (value > std::numeric_limits<T>::max()) {
                malformed("number " + std::to_string(value) + " out of range");
            }
            return static_cast<T>(value);
        }
    }
    Span checked_span(uint32_t start, uint32_t end) const {
        if (start > end || end > limits.source_size) {
            malformed("span field out of bounds");
        }
        return {start, end};
    }
    std::string string(uint32_t id) const {
        if (id > v.string_count) {
            malformed("string " + std::to_string(id) + " out of bounds");
        }
        if (id == 0) {
            return {};
        }
        const uint32_t from = id == 1 ? 0 : v.string_ends[id - 2];
        const uint32_t to = v.string_ends[id - 1];
        if (to == from) {
            return {};
        }
        return std::string(reinterpret_cast<const char*>(v.strings) + from, to - from);
    }
    template <class X> void remember(uint32_t id, X* x) {
        if (!needs_refs) {
            return;
        }
        if constexpr (std::is_same_v<X, Expr>) {
            exprs_by_id.emplace(id, x);
        } else if constexpr (std::is_same_v<X, Stmt>) {
            stmts_by_id.emplace(id, x);
        } else if constexpr (std::is_same_v<X, MatchArm>) {
            arms_by_id.emplace(id, x);
        }
    }
    void* pointer_to(uint32_t tag, const std::unordered_map<uint32_t, void*>& by_id) {
        const auto id = one(tag);
        if (!id) {
            return nullptr;
        }
        const auto found = by_id.find(*id);
        if (found == by_id.end()) {
            malformed("a Module pointer to node " + std::to_string(*id) + " outside the tree");
        }
        return found->second;
    }
    template <class X> AstPtr<X> unique(uint32_t id) {
        if constexpr (std::is_same_v<X, Expr>) {
            auto x = make_expr();
            read(id, *x);
            return x;
        } else if constexpr (std::is_same_v<X, Stmt>) {
            auto x = make_stmt();
            read(id, *x);
            return x;
        } else {
            auto x = make_match_arm();
            read(id, *x);
            return x;
        }
    }
    template <class X> std::shared_ptr<const X> shared(uint32_t id) {
        if (id == 0 || id >= v.node_count || v.kinds[id] != KindOf<X>::value) {
            enter(id, KindOf<X>::value); // reports the bound
        }
        if (const auto found = shared_by_id.find(id); found != shared_by_id.end()) {
            return std::static_pointer_cast<const X>(found->second);
        }
        AstArenaPauseGuard pause;
        auto x = std::make_shared<X>();
        read(id, *x);
        shared_by_id.emplace(id, x);
        return x;
    }
    // A pattern tree child: never shared (the checker writes no pattern state), so a node id seen
    // twice is read twice and the open-node check still refuses a cycle.
    std::shared_ptr<MatchPattern> owned_pattern(uint32_t id) {
        AstArenaPauseGuard pause;
        auto p = std::make_shared<MatchPattern>();
        read(id, *p);
        return p;
    }
    std::shared_ptr<const TypeArguments> args_at(uint32_t id) {
        if (const auto found = args_by_id.find(id); found != args_by_id.end()) {
            if (v.kinds[id] != k_list) {
                malformed("type arguments of the wrong kind");
            }
            return found->second;
        }
        Enter entered(*this, id, k_list);
        auto args = std::make_shared<TypeArguments>();
        const auto [first, last] = take_range(CxfTag_item);
        args->reserve(last - first);
        for (size_t i = first; i < last; ++i) {
            TypeArgument a{};
            read(pair_pool[i].second, a);
            args->push_back(std::move(a));
        }
        entered.done();
        args_by_id.emplace(id, args);
        return args;
    }
    Type type_at(uint32_t id) {
        Enter entered(*this, id, k_type);
        TypeParts parts;
        const uint32_t recipe = v.subs[id];
        if (recipe > ty_tuple) {
            malformed("Type recipe " + std::to_string(recipe) + " out of range");
        }
        parts.recipe = static_cast<TypeRecipe>(recipe);
        const auto part = [&](uint32_t tag) -> std::optional<Type> {
            if (const auto child = one(tag)) {
                return type_at(*child);
            }
            return std::nullopt;
        };
        switch (parts.recipe) {
        case ty_named:
            parts.text = string(v.texts[id]);
            break;
        case ty_compose:
            num(CxfTag_form, parts.form, Type::Named);
            parts.element = part(CxfTag_element);
            break;
        case ty_array:
            parts.element = part(CxfTag_element);
            wide(CxfTag_length, CxfTag_length_hi, parts.length, uint64_t{0});
            str(CxfTag_length_text, parts.length_text);
            break;
        case ty_result:
            parts.element = part(CxfTag_element);
            parts.error = part(CxfTag_error);
            break;
        case ty_fn_pointer:
        case ty_fn_interface:
            types(CxfTag_params, parts.params);
            parts.element = part(CxfTag_element);
            if (parts.recipe == ty_fn_interface) {
                parts.text = string(v.texts[id]);
            } else {
                flag(CxfTag_c_abi, parts.c_abi);
                flag(CxfTag_variadic, parts.variadic);
                num(CxfTag_abi, parts.abi, Abi::C);
            }
            break;
        case ty_tuple:
            types(CxfTag_params, parts.params);
            break;
        }
        const bool named = parts.recipe == ty_named;
        auto made = replay_type(std::move(parts));
        if (!made) {
            malformed("Type node " + std::to_string(id) + " lacks a part its recipe needs");
        }
        Type t = std::move(*made);
        type_args(CxfTag_args, t.args);
        flag(CxfTag_self_spelled, t.self_spelled);
        str(CxfTag_spelling, t.spelling);
        shared_expr(CxfTag_length_expr, t.length_expr);
        if (named) {
            Type::Form form = Type::Named;
            num(CxfTag_form, form, Type::Named);
            // A leaf form only: the composite forms need the parts their recipes build.
            if (form != Type::Named && form != Type::Parameter && form != Type::Interface) {
                malformed("a named Type with a composite form");
            }
            t.form = form;
        }
        entered.done();
        return t;
    }
};

// The diagnostic records (abi.cx CxfAst): every word and text in bounds.
struct DiagnosticRecord {
    uint32_t code;
    std::string message;
    Span span;
    std::vector<std::pair<Span, std::string>> related;
};
std::vector<DiagnosticRecord> read_diagnostics(const CxfAst& v, size_t source_size) {
    if ((v.diag_words != 0 && !v.diags) || (v.diag_bytes_len != 0 && !v.diag_bytes)) {
        malformed("diagnostics without their columns");
    }
    size_t at = 0;
    const auto word = [&]() {
        if (at >= v.diag_words) {
            malformed("diagnostic record past its words");
        }
        return v.diags[at++];
    };
    const auto text = [&]() {
        const uint32_t from = word(), to = word();
        if (from > to || to > v.diag_bytes_len) {
            malformed("diagnostic text out of bounds");
        }
        if (to == from) {
            return std::string();
        }
        return std::string(reinterpret_cast<const char*>(v.diag_bytes) + from, to - from);
    };
    const auto span = [&]() {
        const uint32_t from = word(), to = word();
        if (from > to || to > source_size) {
            malformed("diagnostic span out of bounds");
        }
        return Span{from, to};
    };
    std::vector<DiagnosticRecord> records;
    for (uint32_t k = 0; k < v.diag_count; ++k) {
        DiagnosticRecord r;
        r.code = word();
        if (r.code > 9999) {
            malformed("diagnostic code " + std::to_string(r.code) + " out of range");
        }
        r.message = text();
        r.span = span();
        const uint32_t notes = word();
        if (notes > (v.diag_words - at) / 4) {
            malformed("diagnostic notes past its words");
        }
        for (uint32_t n = 0; n < notes; ++n) {
            const Span note = span();
            r.related.emplace_back(note, text());
        }
        records.push_back(std::move(r));
    }
    if (at != v.diag_words) {
        malformed("diagnostic words left over");
    }
    return records;
}

ImportLimits limits_for(const Source& source) {
    const auto depth = depth_limits();
    return {depth.nesting + depth.expression + 256, source.text.size()};
}
} // namespace

ImportedModule import_module(const CxfAst& view, const ImportLimits& limits) {
    auto arena = std::make_shared<AstArena>();
    ImportedModule out;
    {
        AstArenaScope scope(arena.get());
        Reader reader(view, limits);
        reader.module(reader.root(), out);
    }
    out.module.arena = std::move(arena);
    return out;
}

S import_lazy_body(const CxfAst& view, const ImportLimits& limits) {
    Reader reader(view, limits);
    auto body = make_stmt();
    reader.read(reader.root(), *body);
    return body;
}

void replay_diagnostics(Source& source, const CxfAst& view) {
    const auto records = read_diagnostics(view, source.text.size());
    for (const auto& r : records) {
        std::array<char, 16> code{};
        std::snprintf(code.data(), code.size(), "E%04u", r.code);
        Diagnostic d{code.data(), r.message, r.span, source.locate(r.span)};
        for (const auto& [span, note] : r.related) {
            d.related.emplace_back(source.locate(span), note);
        }
        try {
            source.fail(std::move(d)); // records the diagnostic, then stops
        } catch (const Stop&) {
            continue; // recorded: replay the next one
        }
    }
}
} // namespace ast

namespace {
std::atomic<uint64_t> file_parses{0}, file_fallbacks{0}, lazy_parses{0}, lazy_fallbacks{0};

void print_stats() {
    std::fprintf(stderr, "parse fallback %llu of %llu\nlazy fallback %llu of %llu\n",
                 static_cast<unsigned long long>(file_fallbacks.load()),
                 static_cast<unsigned long long>(file_parses.load()),
                 static_cast<unsigned long long>(lazy_fallbacks.load()),
                 static_cast<unsigned long long>(lazy_parses.load()));
}

bool roundtrip() {
    static const bool on = environment_value("CRUX_INTERNAL_AST_ROUNDTRIP").value_or("") == "1";
    return on;
}

[[noreturn]] void internal_error(Source& source, const std::string& what) {
    source.fail("E9000", "internal compiler error: Crux " + what + "; please report", {0, 0});
}

// The C++ token vector as cxf_parse columns (kind 7 = a skipped `{..}` body).
struct TokenColumns {
    std::vector<uint8_t> kinds;
    std::vector<uint32_t> starts, ends;
    std::string locals;
    std::vector<uint32_t> local_ends;

    explicit TokenColumns(const std::vector<Token>& tokens) {
        kinds.reserve(tokens.size());
        starts.reserve(tokens.size());
        ends.reserve(tokens.size());
        for (const auto& t : tokens) {
            kinds.push_back(t.text == lazy_body_text ? 7 : static_cast<uint8_t>(t.kind));
            // Source::validate bounds every text below 2^32 bytes.
            starts.push_back(static_cast<uint32_t>(t.span.start));
            ends.push_back(static_cast<uint32_t>(t.span.end));
        }
    }
    CxfParseInput input(const Source& source, uint32_t mode) const {
        CxfParseInput in{};
        in.text = reinterpret_cast<const uint8_t*>(source.text.data());
        in.len = source.text.size();
        in.count = static_cast<uint32_t>(kinds.size());
        in.kinds = kinds.data();
        in.starts = starts.data();
        in.ends = ends.data();
        in.mode = mode;
        in.local_count = static_cast<uint32_t>(local_ends.size());
        in.locals = reinterpret_cast<const uint8_t*>(locals.data());
        in.local_ends = local_ends.data();
        in.nesting_limit = depth_limits().nesting;
        in.expression_limit = depth_limits().expression;
        in.error_limit = error_limit();
        in.base_errors = source.diagnostics.size();
        return in;
    }
};

CxfParseStatus call_parser(Source& source, const TokenColumns& columns, uint32_t mode,
                           CxfAst& out) {
    CxfSession* session = thread_session();
    if (!session) {
        internal_error(source, "frontend session refused");
    }
    const auto in = columns.input(source, mode);
    return cxf_parse(session, &in, &out);
}

// A parsed / stopped file view -> the finished Module (or Stop); nullopt = unsupported.
std::optional<Module> take_file(Source& source, const std::vector<Token>& tokens,
                                CxfParseStatus status, const CxfAst& view) {
    if (status == CxfParseStatus_unsupported) {
        file_fallbacks.fetch_add(1, std::memory_order_relaxed);
        // CRUX_INTERNAL_PARSE_STATS=2 also names each fallback's stop token (port coverage).
        static const bool sites =
            environment_value("CRUX_INTERNAL_PARSE_STATS").value_or("") == "2";
        if (sites && view.unsupported_at < tokens.size()) {
            const auto& t = tokens[view.unsupported_at];
            std::fprintf(stderr, "parse fallback at %s:%u `%s`\n", source.path.c_str(),
                         static_cast<unsigned>(t.span.start), t.text.c_str());
        }
        return std::nullopt;
    }
    if (status != CxfParseStatus_parsed && status != CxfParseStatus_stopped) {
        internal_error(source, "parser status " + std::to_string(status));
    }
    try {
        if (status == CxfParseStatus_stopped) {
            ast::replay_diagnostics(source, view);
            throw Stop{};
        }
        auto imported = ast::import_module(view, ast::limits_for(source));
        ast::replay_diagnostics(source, view);
        finish_module(imported.module, tokens, imported.text_literals, imported.c_text_literals,
                      false);
        return std::move(imported.module);
    } catch (const ast::Malformed& e) {
        internal_error(source, std::string("AST ") + e.what());
    }
}

std::optional<S> take_lazy(Source& source, CxfParseStatus status, const CxfAst& view) {
    if (status == CxfParseStatus_unsupported) {
        lazy_fallbacks.fetch_add(1, std::memory_order_relaxed);
        return std::nullopt;
    }
    if (status == CxfParseStatus_refused) {
        return S{};
    }
    if (status != CxfParseStatus_parsed && status != CxfParseStatus_stopped) {
        internal_error(source, "parser status " + std::to_string(status));
    }
    try {
        if (status == CxfParseStatus_stopped) {
            ast::replay_diagnostics(source, view);
            throw Stop{};
        }
        auto body = ast::import_lazy_body(view, ast::limits_for(source));
        ast::replay_diagnostics(source, view);
        return body;
    } catch (const ast::Malformed& e) {
        internal_error(source, std::string("AST ") + e.what());
    }
}

// The diagnostics a C++ parse added, moved out of the source into the arena (the import
// reports them again).
void move_diagnostics(Source& source, size_t before, ast::Arena& arena) {
    std::vector<Diagnostic> added(
        std::make_move_iterator(source.diagnostics.begin() + static_cast<std::ptrdiff_t>(before)),
        std::make_move_iterator(source.diagnostics.end()));
    source.diagnostics.resize(before);
    ast::export_diagnostics(added, arena);
}

std::optional<Module> roundtrip_file(Source& source, const std::vector<Token>& tokens) {
    const size_t before = source.diagnostics.size();
    ast::Arena arena;
    CxxParse parsed;
    bool stopped = false;
    try {
        parsed = parse_unfinished(source, tokens);
    } catch (const Stop&) {
        stopped = true;
    }
    try {
        move_diagnostics(source, before, arena);
        if (!stopped) {
            ast::export_module(parsed.module, parsed.text_literals, parsed.c_text_literals, arena);
        }
    } catch (const ast::Unencodable& e) {
        internal_error(source, std::string("AST round trip: ") + e.what());
    }
    if (stopped) {
        arena.root = 0;
    }
    return take_file(source, tokens, stopped ? CxfParseStatus_stopped : CxfParseStatus_parsed,
                     arena.view());
}

std::optional<S> roundtrip_lazy(Source& source, const std::vector<Token>& tokens,
                                const Function& f) {
    const size_t before = source.diagnostics.size();
    ast::Arena arena;
    S body;
    bool stopped = false;
    try {
        body = parse_lazy_cxx(source, tokens, f);
    } catch (const Stop&) {
        stopped = true;
    }
    if (!stopped && !body) {
        return S{};
    }
    try {
        move_diagnostics(source, before, arena);
        if (!stopped) {
            ast::export_lazy_body(*body, arena);
        }
    } catch (const ast::Unencodable& e) {
        internal_error(source, std::string("AST round trip: ") + e.what());
    }
    return take_lazy(source, stopped ? CxfParseStatus_stopped : CxfParseStatus_parsed,
                     arena.view());
}

std::optional<Module> parse_file(Source& source, const std::vector<Token>& tokens) {
    file_parses.fetch_add(1, std::memory_order_relaxed);
    if (roundtrip()) {
        return roundtrip_file(source, tokens);
    }
    const TokenColumns columns(tokens);
    CxfAst out{};
    const auto status = call_parser(source, columns, 0, out);
    return take_file(source, tokens, status, out);
}

std::optional<S> parse_lazy(Source& source, const std::vector<Token>& tokens, const Function& f) {
    lazy_parses.fetch_add(1, std::memory_order_relaxed);
    if (roundtrip()) {
        return roundtrip_lazy(source, tokens, f);
    }
    TokenColumns columns(tokens);
    for (const auto& p : f.parameters) {
        columns.locals += p.name;
        columns.local_ends.push_back(static_cast<uint32_t>(columns.locals.size()));
    }
    CxfAst out{};
    const auto status = call_parser(source, columns, 1, out);
    return take_lazy(source, status, out);
}

// ---- CRUX_INTERNAL_FRONTEND_SELFTEST=ast / ast:<case>: one tampered view per Reader bound ----

struct Sample {
    ast::Arena arena;
    Source source;
};
uint32_t find_node(const ast::Arena& a, ast::Kind kind, uint32_t sub = UINT32_MAX) {
    for (uint32_t k = 1; k < a.kinds.size(); ++k) {
        if (a.kinds[k] == kind && (sub == UINT32_MAX || a.subs[k] == sub)) {
            return k;
        }
    }
    return 0;
}
// The extra index of the first pair of `tag` in node `id` (SIZE_MAX: none).
size_t find_pair(const ast::Arena& a, uint32_t id, uint32_t tag) {
    for (uint32_t i = 0; i < a.lens[id]; ++i) {
        if (a.extra[a.firsts[id] + 2 * i] == tag) {
            return a.firsts[id] + 2 * i;
        }
    }
    return SIZE_MAX;
}
bool make_sample(Sample& s) {
    s.source.path = "<ast selftest>";
    s.source.text =
        "module t;\nfn f(x: i32): i32 {\n    let y = \"a\";\n    return (x);\n}\n"
        "fn g(t: (i32, i32)): i32 {\n    return match t {\n        (a, _) => a,\n    };\n}\n";
    s.source.validate();
    const auto tokens = lex(s.source);
    auto parsed = parse_unfinished(s.source, tokens);
    if (parsed.module.functions.empty() || !parsed.module.functions[0].body ||
        parsed.module.functions[0].body->statements.empty()) {
        return false;
    }
    parsed.module.embeds.push_back({parsed.module.functions[0].body->statements[0]->expr.get(), 0});
    ast::export_module(parsed.module, parsed.text_literals, parsed.c_text_literals, s.arena);
    Diagnostic note{"E0003", "sample", {10, 12}, s.source.locate({10, 12})};
    note.related.emplace_back(s.source.locate({10, 12}), "note");
    ast::export_diagnostics({note}, s.arena);
    return true;
}
// Tampers `a` (and `view`, `limits`) for one bound; false = unknown case or sample shape.
bool tamper(const std::string& which, ast::Arena& a, CxfAst& view, ast::ImportLimits& limits) {
    const uint32_t module = a.root;
    const uint32_t fn = find_node(a, ast::k_function);
    const uint32_t block = find_node(a, ast::k_stmt, Stmt::Block);
    const uint32_t named = find_node(a, ast::k_type, ast::ty_named);
    const uint32_t embed = find_node(a, ast::k_embed);
    const uint32_t pattern = find_node(a, ast::k_match_pattern);
    const uint32_t tuple = find_node(a, ast::k_type, ast::ty_tuple);
    const uint32_t text = find_node(a, ast::k_expr, Expr::Integer);
    const size_t functions = find_pair(a, module, CxfTag_functions);
    const size_t parameters = find_pair(a, fn, CxfTag_parameters);
    const size_t statements = block ? find_pair(a, block, CxfTag_statements) : SIZE_MAX;
    const size_t literal = text ? find_pair(a, text, CxfTag_literal) : SIZE_MAX;
    const uint32_t paren = find_node(a, ast::k_expr, Expr::Name);
    const size_t parenthesized = paren ? find_pair(a, paren, CxfTag_parenthesized) : SIZE_MAX;
    const size_t embed_node = embed ? find_pair(a, embed, CxfTag_node) : SIZE_MAX;
    if (!fn || !block || !named || functions == SIZE_MAX || parameters == SIZE_MAX ||
        statements == SIZE_MAX || literal == SIZE_MAX || parenthesized == SIZE_MAX ||
        embed_node == SIZE_MAX || !pattern || !tuple || a.lens[tuple] < 2 ||
        a.string_ends.size() < 2 || a.diags.size() < 3) {
        return false;
    }
    const auto node_count = static_cast<uint32_t>(a.kinds.size());
    if (which == "root") {
        a.root = node_count + 5;
    } else if (which == "kind") {
        a.kinds[fn] = 200;
    } else if (which == "pairs") {
        a.lens[fn] = static_cast<uint32_t>(a.extra.size());
    } else if (which == "child") {
        a.extra[functions + 1] = node_count + 7;
    } else if (which == "child-kind") {
        a.extra[functions + 1] = block;
    } else if (which == "string") {
        a.texts[fn] = static_cast<uint32_t>(a.string_ends.size()) + 1;
    } else if (which == "string-ends") {
        a.string_ends[0] = UINT32_MAX;
    } else if (which == "span") {
        a.starts[fn] = a.ends[fn] + 1;
    } else if (which == "span-past") {
        a.ends[fn] = static_cast<uint32_t>(limits.source_size) + 1;
    } else if (which == "tag") {
        a.extra[parameters] = CxfTag_text_literals; // a real tag a Function never has
    } else if (which == "tag-range") {
        a.extra[parameters] = CxfTag_tag_limit;
    } else if (which == "duplicate") {
        a.extra[parameters] = CxfTag_body;
    } else if (which == "cycle") {
        a.extra[statements + 1] = block;
    } else if (which == "depth") {
        limits.depth = 2;
    } else if (which == "enum") {
        a.extra[literal + 1] = 99;
    } else if (which == "flag") {
        a.extra[parenthesized + 1] = 2;
    } else if (which == "type") {
        a.subs[named] = ast::ty_compose;
    } else if (which == "recipe") {
        a.subs[named] = ast::ty_tuple + 1;
    } else if (which == "pattern-kind") {
        a.subs[pattern] = static_cast<uint8_t>(MatchPattern::Kind::Variant) + 1;
    } else if (which == "tuple-arity") {
        a.lens[tuple] = 1; // a tuple type keeps one element
    } else if (which == "ref") {
        a.extra[embed_node + 1] = block;
    } else if (which == "diag") {
        a.diags.pop_back();
    } else if (which == "diag-text") {
        a.diags[2] = static_cast<uint32_t>(a.diag_bytes.size()) + 1;
    } else if (which == "diag-code") {
        a.diags[0] = 10000;
    } else if (which == "diag-notes") {
        a.diags[5] = 99;
    } else if (which == "diag-span") {
        a.diags[3] = a.diags[4] + 1;
    } else if (which == "diag-leftover") {
        a.diags.push_back(0);
    } else if (which == "wide-hi" || which == "span-half") {
        const uint32_t new_first = static_cast<uint32_t>(a.extra.size());
        a.extra.insert(a.extra.end(), a.extra.begin() + static_cast<ptrdiff_t>(a.firsts[fn]),
                       a.extra.begin() + static_cast<ptrdiff_t>(a.firsts[fn]) +
                           2 * static_cast<ptrdiff_t>(a.lens[fn]));
        a.extra.push_back(which == "wide-hi" ? CxfTag_owner_generics_hi : CxfTag_doc);
        a.extra.push_back(1);
        a.firsts[fn] = new_first;
        a.lens[fn] += 1;
    } else if (which != "null-column") {
        return false;
    }
    view = a.view();
    if (which == "null-column") {
        view.kinds = nullptr;
    }
    return true;
}
} // namespace

const std::vector<std::string>& ast_selftest_cases() {
    static const std::vector<std::string> cases = {
        "root",          "kind",    "pairs",     "child",       "child-kind",   "string",
        "string-ends",   "span",    "span-past", "tag",         "tag-range",    "duplicate",
        "cycle",         "depth",   "enum",      "flag",        "type",         "recipe",
        "ref",           "diag",    "diag-text", "diag-code",   "diag-notes",   "diag-span",
        "diag-leftover", "wide-hi", "span-half", "null-column", "pattern-kind", "tuple-arity"};
    return cases;
}

bool ast_selftest(Source& source, const std::string& which) {
    Sample sample;
    if (!make_sample(sample)) {
        return false;
    }
    const auto run = [&](Source& target, const CxfAst& view, const ast::ImportLimits& limits) {
        ast::import_module(view, limits);
        ast::replay_diagnostics(target, view);
    };
    ast::ImportLimits limits{1024, sample.source.text.size()};
    if (which.empty()) {
        // The untampered sample imports; every tampered one is Malformed.
        Source scratch = sample.source;
        run(scratch, sample.arena.view(), limits);
        if (scratch.diagnostics.size() != 1 || scratch.diagnostics[0].related.size() != 1) {
            return false;
        }
        for (const auto& name : ast_selftest_cases()) {
            ast::Arena arena = sample.arena;
            CxfAst view{};
            auto bounded = limits;
            if (!tamper(name, arena, view, bounded)) {
                return false;
            }
            Source target = sample.source;
            bool rejected = false;
            try {
                run(target, view, bounded);
            } catch (const ast::Malformed&) {
                rejected = true;
            }
            if (!rejected) {
                std::fprintf(stderr, "ast selftest %s: accepted\n", name.c_str());
                return false;
            }
            if (target.diagnostics.size() != 0) {
                return false; // nothing reported before the bound tripped
            }
        }
        return true;
    }
    // One case through the real report path: E9000 on `source`.
    ast::Arena arena = sample.arena;
    CxfAst view{};
    if (!tamper(which, arena, view, limits)) {
        return false;
    }
    try {
        run(sample.source, view, limits);
    } catch (const ast::Malformed& e) {
        internal_error(source, std::string("AST ") + e.what());
    }
    return false;
}

// ---- CRUX_INTERNAL_FRONTEND_SELFTEST=parse: the cxf_parse boundary (frontend-crux.md
// "Security review points"), one check per mitigation ----

namespace {
struct ParseCase {
    Source source;
    std::vector<Token> tokens;
    std::unique_ptr<TokenColumns> columns;
    explicit ParseCase(const std::string& text) {
        source.path = "<parse selftest>";
        source.text = text;
        source.validate();
        tokens = lex(source);
        columns = std::make_unique<TokenColumns>(tokens);
    }
};
CxfParseStatus parse_with(CxfSession* session, const CxfParseInput& in, CxfAst& out) {
    return cxf_parse(session, &in, &out);
}
} // namespace

bool parse_selftest() {
    CxfSession* session = thread_session();
    if (!session) {
        return false;
    }
    ParseCase file("module m;\nfn f(a: i32): i32 {\n    return a;\n}\n");
    CxfAst out{};
    const auto good = file.columns->input(file.source, 0);
    if (parse_with(session, good, out) != CxfParseStatus_parsed || out.root == 0 ||
        out.kinds[out.root] != ast::k_module) {
        return false;
    }
    const auto imported = ast::import_module(out, ast::limits_for(file.source));
    if (imported.module.functions.size() != 1 || imported.module.functions[0].name != "f") {
        return false;
    }
    // Each malformed input is `invalid` before any token is read past its column.
    const auto invalid = [&](CxfParseInput in) {
        return parse_with(session, in, out) == CxfParseStatus_invalid;
    };
    auto too_long = good;
    too_long.len = uint64_t{1} << 32;
    auto empty = good;
    empty.count = 0;
    auto mode = good;
    mode.mode = 2;
    auto no_kinds = good;
    no_kinds.kinds = nullptr;
    auto no_text = good;
    no_text.text = nullptr;
    std::vector<uint8_t> kinds = file.columns->kinds;
    std::vector<uint32_t> starts = file.columns->starts, ends = file.columns->ends;
    auto with = [&](auto edit) {
        auto k = kinds;
        auto s = starts;
        auto e = ends;
        edit(k, s, e);
        return std::tuple{k, s, e};
    };
    const auto columns_invalid = [&](auto edit) {
        auto [k, s, e] = with(edit);
        auto in = good;
        in.kinds = k.data();
        in.starts = s.data();
        in.ends = e.data();
        return invalid(in);
    };
    const bool bounds =
        cxf_parse(nullptr, &good, &out) == CxfParseStatus_invalid &&
        cxf_parse(session, nullptr, &out) == CxfParseStatus_invalid &&
        cxf_parse(session, &good, nullptr) == CxfParseStatus_invalid && invalid(too_long) &&
        invalid(empty) && invalid(mode) && invalid(no_kinds) && invalid(no_text) &&
        columns_invalid([](auto&, auto& s, auto& e) { s[1] = e[1] + 1; }) && // order
        columns_invalid([&](auto&, auto&, auto& e) {
            e[1] = static_cast<uint32_t>(file.source.text.size()) + 1;
        }) &&
        columns_invalid([](auto& k, auto&, auto&) { k[1] = 8; }) &&     // kind
        columns_invalid([](auto& k, auto&, auto&) { k.back() = 0; }) && // no End
        columns_invalid([](auto& k, auto&, auto&) { k[1] = 4; });       // End early
    if (!bounds) {
        return false;
    }
    // Lazy mode: the locals table must be ordered; a body the full parse would change is refused.
    ParseCase body("{ return a; }");
    auto lazy = body.columns->input(body.source, 1);
    const std::string names = "ab";
    const std::vector<uint32_t> ordered{1, 2}, unordered{2, 1};
    lazy.locals = reinterpret_cast<const uint8_t*>(names.data());
    lazy.local_ends = ordered.data();
    lazy.local_count = 2;
    if (parse_with(session, lazy, out) != CxfParseStatus_parsed || out.root == 0 ||
        out.kinds[out.root] != ast::k_stmt) {
        return false;
    }
    lazy.local_ends = unordered.data();
    if (parse_with(session, lazy, out) != CxfParseStatus_invalid) {
        return false;
    }
    lazy.local_ends = ordered.data();
    lazy.locals = nullptr;
    if (parse_with(session, lazy, out) != CxfParseStatus_invalid) {
        return false;
    }
    lazy.locals = reinterpret_cast<const uint8_t*>(names.data());
    lazy.local_ends = nullptr;
    if (parse_with(session, lazy, out) != CxfParseStatus_invalid) {
        return false;
    }
    ParseCase changed("{ return StringView; }");
    if (parse_with(session, changed.columns->input(changed.source, 1), out) !=
        CxfParseStatus_refused) {
        return false;
    }
    // Nesting / expression depth past the host's limits and any source error stop the parse
    // (`unsupported`: the C++ parser reports it), never recurse past the limit.
    ParseCase nested("module m;\nfn f() { { { { { } } } } }\n");
    auto shallow = nested.columns->input(nested.source, 0);
    shallow.nesting_limit = 3;
    ParseCase chain("module m;\nfn f(): i32 { return 1 + 2 + 3 + 4 + 5 + 6; }\n");
    auto short_chain = chain.columns->input(chain.source, 0);
    short_chain.expression_limit = 2;
    ParseCase broken("module m;\nfn f( {\n");
    return parse_with(session, shallow, out) == CxfParseStatus_unsupported &&
           parse_with(session, short_chain, out) == CxfParseStatus_unsupported &&
           parse_with(session, broken.columns->input(broken.source, 0), out) ==
               CxfParseStatus_unsupported &&
           out.unsupported_at > 0;
}

// CRUX_INTERNAL_PARSE_BENCH = a file listing one source path per line: the C++ parser and the
// Crux parser (cxf_parse, no import) over each file the Crux parser takes (best of 5 rounds,
// one thread), throughput on stderr (the P3.2 perf row).
bool parse_bench() {
    const auto list = environment_value("CRUX_INTERNAL_PARSE_BENCH").value_or("");
    const std::string paths = list.empty() ? std::string() : read_file(list);
    std::vector<std::unique_ptr<ParseCase>> cases;
    size_t at = 0, skipped = 0;
    CxfSession* session = thread_session();
    CxfAst out{};
    while (at < paths.size()) {
        size_t end = paths.find('\n', at);
        end = end == std::string::npos ? paths.size() : end;
        std::string path = paths.substr(at, end - at);
        at = end + 1;
        if (!path.empty() && path.back() == '\r') {
            path.pop_back();
        }
        if (path.empty()) {
            continue;
        }
        std::unique_ptr<ParseCase> c;
        try {
            c = std::make_unique<ParseCase>(read_file(path));
        } catch (const Stop&) { // a lex error: not a parser input
            ++skipped;
            continue;
        }
        if (parse_with(session, c->columns->input(c->source, 0), out) == CxfParseStatus_parsed) {
            cases.push_back(std::move(c));
        } else {
            ++skipped;
        }
    }
    if (cases.empty()) {
        return false;
    }
    using clock = std::chrono::steady_clock;
    double cpp_best = 1e30, cx_best = 1e30;
    size_t bytes = 0, cpp_stopped = 0;
    for (const auto& c : cases) {
        bytes += c->source.text.size();
    }
    for (int round = 0; round < 5; ++round) {
        double cpp_seconds = 0, cx_seconds = 0;
        for (auto& c : cases) {
            const auto t0 = clock::now();
            try {
                Source copy = c->source;
                auto parsed = parse_unfinished(copy, c->tokens);
            } catch (const Stop&) {
                ++cpp_stopped; // timed all the same: the C++ parser gave up on a Crux-parsed file
            }
            const auto t1 = clock::now();
            parse_with(session, c->columns->input(c->source, 0), out);
            const auto t2 = clock::now();
            cpp_seconds += std::chrono::duration<double>(t1 - t0).count();
            cx_seconds += std::chrono::duration<double>(t2 - t1).count();
        }
        cpp_best = std::min(cpp_best, cpp_seconds);
        cx_best = std::min(cx_best, cx_seconds);
    }
    const double mb = static_cast<double>(bytes) / 1e6;
    std::fprintf(stderr,
                 "parse-bench files %zu (unsupported %zu) bytes %zu cpp %.1f MB/s crux %.1f MB/s"
                 " (cpp stops %zu)\n",
                 cases.size(), skipped, bytes, mb / cpp_best, mb / cx_best, cpp_stopped / 5);
    return true;
}

void install_parser() {
    set_parse_hook(&parse_file, &parse_lazy);
    if (const auto stats = environment_value("CRUX_INTERNAL_PARSE_STATS").value_or("");
        stats == "1" || stats == "2") {
        static std::once_flag once;
        std::call_once(once, [] { std::atexit(print_stats); });
    }
}

namespace {
struct ArenaAstBlob final : ParsedAstBlob {
    ast::Arena arena;
    [[nodiscard]] size_t estimated_bytes() const noexcept override {
        return sizeof(ArenaAstBlob) + arena.kinds.size() + arena.subs.size() +
               (arena.starts.size() + arena.ends.size() + arena.texts.size() + arena.firsts.size() +
                arena.lens.size() + arena.extra.size() + arena.string_ends.size() +
                arena.diags.size()) *
                   sizeof(uint32_t) +
               arena.strings.size() + arena.diag_bytes.size();
    }
};

std::shared_ptr<const ParsedAstBlob> encode_parsed_ast(const Module& module) {
    try {
        auto blob = std::make_shared<ArenaAstBlob>();
        ast::export_module(module, false, false, blob->arena);
        return blob;
    } catch (...) {
        return nullptr;
    }
}

bool decode_parsed_ast(const ParsedAstBlob& blob, size_t source_size, Module& out) {
    const auto* arena_blob = dynamic_cast<const ArenaAstBlob*>(&blob);
    if (!arena_blob) {
        return false;
    }
    try {
        const auto limits = depth_limits();
        ast::ImportLimits import_limits;
        import_limits.depth = limits.nesting + limits.expression + 256;
        import_limits.source_size = source_size;
        auto imported = ast::import_module(arena_blob->arena.view(), import_limits);
        out = std::move(imported.module);
        return true;
    } catch (...) {
        return false;
    }
}
} // namespace

void install_ast_cache_codec() {
    set_parsed_ast_codec(&encode_parsed_ast, &decode_parsed_ast);
}
} // namespace crux::frontend_cx
