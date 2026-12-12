#include "borrow_cfg.hpp"
#include "borrow_facts.hpp"
#include "borrow_place.hpp"
#include "borrow_results.hpp"
#include "borrow_sparse.hpp"
#include "borrow_ssa.hpp"
#include "borrow_view.hpp"
#include "codegen/pool.hpp"
#include "crux.hpp"
#include "diagnostic_render.hpp"
#include "hash.hpp"
#include "progress.hpp"
#include "summary.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <queue>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace crux {
namespace {
std::atomic<uint64_t> borrow_runs{0};
// Activates this thread's TypeFlags memo for the body checks of a check_borrows run.
class TypeFlagsScope {
    TypeFlagsMemo* outer = active_type_flags;

  public:
    explicit TypeFlagsScope(const Program& program) {
        if (program.borrow_run == 0 || (outer && type_flags_run(*outer) != program.borrow_run)) {
            active_type_flags = nullptr; // outside a run, or nested in another program's
            return;
        }
        if (outer) {
            return; // nested in this run's own scope
        }
        active_type_flags = type_flags_for_run(program.borrow_run);
    }
    TypeFlagsScope(const TypeFlagsScope&) = delete;
    TypeFlagsScope& operator=(const TypeFlagsScope&) = delete;
    ~TypeFlagsScope() {
        active_type_flags = outer;
    }
};

// These small analysis sets move without allocating, including with MSVC's debug STL.
template <class T> class Facts {
    std::vector<T> values;

  public:
    Facts() = default;
    Facts(std::initializer_list<T> items) {
        insert(items.begin(), items.end());
    }
    void insert(const T& value) {
        auto at = std::lower_bound(values.begin(), values.end(), value);
        if (at == values.end() || *at != value) {
            values.insert(at, value);
        }
    }
    template <class Iterator> void insert(Iterator first, const Iterator& last) {
        for (; first != last; ++first) {
            insert(*first);
        }
    }
    bool contains(const T& value) const {
        return std::binary_search(values.begin(), values.end(), value);
    }
    auto begin() const {
        return values.begin();
    }
    auto end() const {
        return values.end();
    }
    auto rbegin() const {
        return values.rbegin();
    }
    bool empty() const {
        return values.empty();
    }
    size_t size() const {
        return values.size();
    }
    void clear() {
        values.clear();
    }
    template <class Predicate> void erase_if(Predicate predicate) {
        std::erase_if(values, predicate);
    }
    // Union in one linear pass (insert() per element is a vector insertion each).
    void merge(const Facts& other) {
        std::vector<T> joined;
        joined.reserve(values.size() + other.values.size());
        std::set_union(values.begin(), values.end(), other.values.begin(), other.values.end(),
                       std::back_inserter(joined));
        values = std::move(joined);
    }
    bool operator==(const Facts&) const = default;
    bool operator<(const Facts& other) const {
        return values < other.values;
    }
};

// Borrow-check work meter (borrow-stopgap.md, D52): units = analysis facts touched by the
// operations whose cost grows with the analysed body (State copies, joins, equality tests,
// unknown() summaries, statement / expression visits, |head set| per liveness loop-head visit
// (D141)). Reset per function
// by BorrowChecker::run; deterministic, so equal programs spend equal units on every host.
uint64_t& borrow_work() {
    thread_local uint64_t units = 0;
    return units;
}
// The current body's budget (D52, S2): charge() throws WorkBudgetExceeded once the meter passes
// it; BorrowChecker::run turns that into E0002. UINT64_MAX outside run() and under scale 0.
uint64_t& borrow_budget() {
    thread_local uint64_t units = UINT64_MAX;
    return units;
}
// D186 (sp6d3): true while the sparse engine runs a body. Its states may keep stale references
// on a local the holder index dropped (index-only prune, sp6d4); the view masks them (a local's
// references count only while it is indexed) at unite, local_mut and ==.
bool& stale_masked() {
    thread_local bool on = false;
    return on;
}
// D186 revives (local_mut cleared a stale local's references before a write) in the current
// body run: the forward-work `revives` counter (reset per run).
uint64_t& revive_count() {
    thread_local uint64_t count = 0;
    return count;
}
// D188 (sp6d3): a loan whose root is outside A (Graph::addressed) under the sparse engine. Thrown
// past run() to check_body, which reruns the body dense; borrowing.cpp catches only Stop and
// WorkBudgetExceeded on the way, so it always reaches check_body.
struct AddressedMiss : std::exception {
    const char* what() const noexcept override {
        return "borrow-check loan root outside the addressed set";
    }
};
// borrowing.cpp catches only Stop between charge() and run(), so this always reaches run().
struct WorkBudgetExceeded : std::exception {
    const char* what() const noexcept override {
        return "borrow-check work budget exceeded";
    }
};
// Calibration (borrow-stopgap.md Notes S1, R4a.5, R4a+.7; D144, D445): F bounded by D87 (refusal
// <= 10 s Debug CPU on every over-budget shape), k = 16 x the legit corpus's max units per source
// byte (1.97, lowering_mix, sparse engine; scripts/borrow_calibrate.py).
constexpr uint64_t borrow_work_floor = 5'200'000;
constexpr uint64_t borrow_work_per_byte = 32;
// D449 (sp8, D87 DoS bound): k x bytes alone lets a large superlinear body scale its refusal
// work unbounded (k = 32: 1.3 MB refused after 41M units, 14 s Debug; 5 MB 59 s). A unit costs
// more CPU in a body with ~10^5 locals (0.36 -> ~1.3 us Debug), so the ceiling sits at
// 8M units (16M: 1.3 MB 8.4 s, 5 MB 19.9 s with ~10 s frontend). A legit body at the corpus's
// 1.97 u/B fits with 2x headroom up to ~2 MB (largest legit body today: 3227 units).
constexpr uint64_t borrow_work_ceiling = 8'000'000;
uint64_t saturating_multiply(uint64_t a, uint64_t b) {
    return b != 0 && a > UINT64_MAX / b ? UINT64_MAX : a * b;
}
uint64_t work_budget(uint64_t source_bytes, uint64_t scale) {
    if (scale == 0) {
        return UINT64_MAX;
    }
    const uint64_t base = std::min(
        borrow_work_ceiling,
        std::max(borrow_work_floor, saturating_multiply(borrow_work_per_byte, source_bytes)));
    return saturating_multiply(base, scale);
}
// sp6g3b dovetail (borrow-sparse.md sp6 §6): the meter reading at which the current H / C
// attempt stops (UINT64_MAX = no attempt running). Thrown past it, caught by `dovetail` only.
uint64_t& dovetail_limit() {
    thread_local uint64_t units = UINT64_MAX;
    return units;
}
struct DovetailCap : std::exception {
    const char* what() const noexcept override {
        return "borrow-check dovetail attempt cap";
    }
};
// sp7 per-site meter (borrow-sparse.md Steps sp7): units split by the site that charged them,
// printed on the forward-work line (reset per body). A `SiteScope` names the site for the calls
// under it (innermost wins); everything else is `other` (statements, evaluation, copies). The
// split never changes the total, so budgets and the perf-gate counter stay as they were.
enum class Site : uint8_t { other, version, edge, interval, region, count };
std::array<uint64_t, static_cast<size_t>(Site::count)>& site_units() {
    thread_local std::array<uint64_t, static_cast<size_t>(Site::count)> units{};
    return units;
}
Site& current_site() {
    thread_local Site site = Site::other;
    return site;
}
struct SiteScope {
    Site saved;
    explicit SiteScope(Site site) : saved(current_site()) {
        current_site() = site;
    }
    ~SiteScope() {
        current_site() = saved;
    }
    SiteScope(const SiteScope&) = delete;
    SiteScope& operator=(const SiteScope&) = delete;
};
// D431 (sp7 slice 4): a charge that crosses a running dovetail attempt's limit (<= the budget)
// books only up to the limit and throws DovetailCap, so a cut attempt pays exactly its cap, not
// the whole lump it was about to spend (the work after a charge never runs once it throws).
void charge(uint64_t units) {
    auto& site = site_units()[static_cast<size_t>(current_site())];
    auto& total = borrow_work();
    const uint64_t limit = dovetail_limit();
    const uint64_t next = units > UINT64_MAX - total ? UINT64_MAX : total + units;
    if (next > limit && limit <= borrow_budget()) {
        const uint64_t booked = limit > total ? limit - total : 0;
        site = booked > UINT64_MAX - site ? UINT64_MAX : site + booked;
        total = std::max(total, limit);
        throw DovetailCap{};
    }
    site = units > UINT64_MAX - site ? UINT64_MAX : site + units;
    total = next;
    if (total > borrow_budget()) {
        throw WorkBudgetExceeded{};
    }
}
// Runs H and C (same answer, pure but for memo / index fills that are valid when cut short)
// in turns with a doubling cap, so the first to finish decides at <= ~4x the cheaper one's
// units (+ the first cap): H's O(1) accesses never pay C's walk and the reverse (reborrows:
// H; long holder lists: C). The answer of a cut attempt is discarded, its units stay charged.
constexpr uint64_t dovetail_first_cap = 16;
// Which side decided and the units cut attempts spent (printed + reset on the
// `forward-work` line; tests pin the dovetail with them).
struct DovetailCounts {
    uint64_t h = 0, c = 0, cut_units = 0;
};
DovetailCounts& dovetail_counts() {
    thread_local DovetailCounts counts;
    return counts;
}
template <class H, class C> auto dovetail(H h_query, C c_query) -> decltype(h_query()) {
    struct Restore {
        uint64_t limit = dovetail_limit();
        ~Restore() {
            dovetail_limit() = limit;
        }
    } restore;
    for (uint64_t cap = dovetail_first_cap;; cap = cap > UINT64_MAX / 2 ? UINT64_MAX : cap * 2) {
        for (int side = 0; side < 2; ++side) {
            const uint64_t start = borrow_work();
            const uint64_t end = cap > UINT64_MAX - start ? UINT64_MAX : start + cap;
            // A nested dovetail never lifts an outer attempt's limit (min). D431: the clamp
            // leaves the meter at the limit it hit, so whose cap it was is decided here, before
            // the attempt (`own`), not from the reading after it.
            const bool own = end < restore.limit;
            dovetail_limit() = own ? end : restore.limit;
            try {
                auto answer = side == 0 ? h_query() : c_query(); // Restore resets the limit
                ++(side == 0 ? dovetail_counts().h : dovetail_counts().c);
                return answer;
            } catch (const DovetailCap&) {
                if (!own) {
                    throw; // the outer attempt's cap: cut there, not a turn of this one
                }
                dovetail_counts().cut_units += borrow_work() - start;
            }
        }
    }
}

using borrow_place::Root;
using borrow_place::RootHash;

// Interned sets (borrow-sparse.md sp2, D172): the body's pools, installed by BorrowChecker::run for
// the analysis of one body (thread-local: bodies may be checked on several threads).
borrow_place::IdPool*& id_pool() {
    thread_local borrow_place::IdPool* pool = nullptr;
    return pool;
}
borrow_place::IdPool& ids() {
    if (!id_pool()) {
        throw std::logic_error("internal error: interned id set used outside a borrow-check run");
    }
    return *id_pool();
}

// A hash-consed set of ints (loan ids, local symbols): copy and == are O(1), unions memoized.
class IdSet {
    borrow_place::IdPool::Id id = 0;

  public:
    class Iterator {
        borrow_place::IdPool::Iterator at;

      public:
        using value_type = int;
        using difference_type = std::ptrdiff_t;
        using reference = int;
        using pointer = void;
        using iterator_category = std::forward_iterator_tag;
        Iterator() = default;
        explicit Iterator(borrow_place::IdPool::Iterator at) : at(std::move(at)) {}
        int operator*() const {
            return at.key();
        }
        Iterator& operator++() {
            ++at;
            return *this;
        }
        bool operator==(const Iterator&) const = default;
    };
    IdSet() = default;
    IdSet(std::initializer_list<int> items) {
        for (int item : items) {
            insert(item);
        }
    }
    Iterator begin() const {
        return id ? Iterator(borrow_place::IdPool::Iterator(&ids(), id)) : Iterator();
    }
    Iterator end() const {
        return {};
    }
    void insert(int value) {
        id = ids().insert(id, value, {});
    }
    bool contains(int value) const {
        return id != 0 && ids().contains(id, value);
    }
    size_t size() const {
        return id ? ids().size(id) : 0;
    }
    bool empty() const {
        return id == 0;
    }
    void clear() {
        id = 0;
    }
    void merge(const IdSet& other) {
        id = ids().unite(id, other.id);
    }
    IdSet minus(const IdSet& other) const {
        IdSet result;
        result.id = id ? ids().minus(id, other.id) : 0;
        return result;
    }
    borrow_place::IdPool::Id raw() const {
        return id;
    }
    bool operator==(const IdSet&) const = default;
    // Lexicographic over the ascending elements: the order of the sorted vector it replaced.
    bool operator<(const IdSet& other) const {
        if (id == other.id) {
            return false;
        }
        return std::lexicographical_compare(begin(), end(), other.begin(), other.end());
    }
};

struct Path {
    Root root;
    std::vector<size_t> fields;
    bool operator==(const Path&) const = default;
    bool operator<(const Path& other) const {
        return root != other.root ? root < other.root : fields < other.fields;
    }
};

// A returned reference can designate any subplace of its published input.
// Distinct symbolic origins may overlap. Relative fields of the same returned
// place retain their ordinary disjointness without guessing a field of the input.
// Origins count down from returned_projection; real field and variant indices are below 2^31 (a
// declaration lies in one source file, at most INT32_MAX - 1 bytes), so the two ranges never
// meet. The span is a representation bound, checked where an origin is allocated.
constexpr size_t returned_projection = static_cast<size_t>(-3);
constexpr size_t returned_origin_span = size_t{1} << 62;
bool returned_origin(size_t field) {
    return field <= returned_projection && field > returned_projection - returned_origin_span;
}
// DF.3c slice 4 (D124, K16c): the lower half of the returned origins are split origins, the
// result of a `from p.field` call through a reference on an exclusive loan the field holds.
// Every impl of such a contract returns a value that left the field through a move-out and
// split (K16b / K16d E0204 in verify_return), so results of different calls are disjoint by
// construction: two split origins at one position never overlap (each still overlaps the
// loaned place, its prefixes and every other origin, like any returned origin).
constexpr size_t split_origin_span = returned_origin_span >> 1;
constexpr size_t split_projection = returned_projection - split_origin_span;
bool split_origin(size_t field) {
    return returned_origin(field) && field <= split_projection;
}
// HX1.2 (D1000): the lowest split origin, never allocated to a call (the allocation cap stops one
// short). A use of a borrow-carrying value that may reach through its loans (`&t` / `&mut t`,
// `move t`, its destructor at scope end) accesses each carried loan's place below this origin:
// it overlaps the loan's place and a reborrow taken through a field (`&mut *t.f`, a child at
// the loan's place), but not the split items given out of the value (K16c, disjoint by
// construction, never reached through the value again).
constexpr size_t carried_use_origin = split_projection - (split_origin_span - 1);
// R4b b7 (D745): a `&R` parameter's carried loans (the loans its ref struct referent holds) root
// at {parameter, [carried_loans, field..]}: below 2^62 origins, above every real field index.
constexpr size_t carried_loans = size_t{1} << 40;
// R5.6a (D838): a sealed fresh-loan call's result (`Arena.create`) roots at {input place,
// [fresh_origin + call origin, ..]}: disjoint from the input place itself and from every other
// fresh origin, so results of different calls never conflict and shared loans on the arena do
// not reach them. Reset / drop / move still conflict through the input's shared loan, which the
// result's permits keep live. The range [2^62, 2^63) lies above carried_loans and below the
// returned origins.
constexpr size_t fresh_origin = size_t{1} << 62;
bool fresh_field(size_t field) {
    return field >= fresh_origin && field < fresh_origin + returned_origin_span;
}
// CX-688: the pointee of a raw-pointer anchor loan (`&*p` / `&mut *p`, D662) roots at
// {pointer place, [pointee_origin + anchor loan id]}: a place of its own below the shared
// anchor, disjoint from the pointer place itself and from every other anchor's pointee (two
// raw derefs of one pointer are the unsafe block's contract). Reborrows of one anchored
// reference meet there and exclude each other; writes / moves of the pointer still conflict
// through the anchor loan, which the reborrows' permits keep live. Loan ids are ints, so the
// range [2^63, 2^63 + 2^61) lies above the fresh origins and below the returned origins.
constexpr size_t pointee_origin = size_t{1} << 63;
bool pointee_field(size_t field) {
    return field >= pointee_origin && field < pointee_origin + (size_t{1} << 61);
}
// A field that names new storage outside every place below its prefix (fresh / pointee).
bool detached_field(size_t field) {
    return fresh_field(field) || pointee_field(field);
}

bool overlaps(const Path& a, const Path& b) {
    if (a.root != b.root) {
        return false;
    }
    const size_t common = std::min(a.fields.size(), b.fields.size());
    // A fresh place lies outside the place it was created from (and every place there), as
    // does an anchor's pointee (CX-688).
    if (a.fields.size() != b.fields.size() &&
        detached_field((a.fields.size() > b.fields.size() ? a.fields : b.fields)[common])) {
        return false;
    }
    for (size_t i = 0; i < common; ++i) {
        // R4-5 slice 3 (D1033): a fresh place is new memory, outside what any returned origin
        // of the same input designates (`g.pass(arena.create(..))` with `g` holding a
        // `from arena` loan). Reset / move of the input still overlaps both (a prefix).
        if (a.fields[i] != b.fields[i] &&
            (detached_field(a.fields[i]) || detached_field(b.fields[i]))) {
            return false;
        }
        if (returned_origin(a.fields[i]) || returned_origin(b.fields[i])) {
            if (a.fields[i] != b.fields[i]) {
                return !split_origin(a.fields[i]) || !split_origin(b.fields[i]);
            }
            continue;
        }
        if (a.fields[i] != b.fields[i]) {
            return false;
        }
    }
    return true;
}

using Projection = std::vector<size_t>;
// The payload of an owning handle (`*p`, `p.f` through `own T`).
constexpr size_t owner_deref = static_cast<size_t>(-1);
constexpr size_t optional_payload = static_cast<size_t>(-2);
// Result-position summary marker (D105): a path {base.., every_result, k} stands for every
// result position of BorrowChecker::summary_types[k] below `base`.
constexpr size_t every_result = static_cast<size_t>(-4);
// E0902 when a result is matched or read through a reference with more than one possible
// referent: which obligation to clear is unknown (D148; `discharge` and place reads).
constexpr const char* unidentified_referent =
    "the result this reference designates could not be identified; match the owner or a "
    "reference with one target";
bool summary(const Projection& path) {
    return path.size() >= 2 && path[path.size() - 2] == every_result;
}

struct Reference {
    int loan;
    IdSet permits;
    // Position of the pointer inside the carried value, independent of its referent path.
    Projection at = {};
    bool operator==(const Reference&) const = default;
    bool operator<(const Reference& other) const {
        if (loan != other.loan) {
            return loan < other.loan;
        }
        return at != other.at ? at < other.at : permits < other.permits;
    }
};

struct ReferenceTraits {
    static size_t hash(const Reference& reference) {
        size_t hash =
            borrow_place::mix(static_cast<size_t>(reference.loan), reference.permits.raw());
        for (size_t field : reference.at) {
            hash = borrow_place::mix(hash, field);
        }
        return hash;
    }
    static uint64_t words(const Reference& reference) {
        return reference.at.size();
    }
};
using LoanPool = borrow_place::SetPool<Reference, ReferenceTraits>;
LoanPool*& loan_pool() {
    thread_local LoanPool* pool = nullptr;
    return pool;
}
LoanPool& loan_sets() {
    if (!loan_pool()) {
        throw std::logic_error("internal error: interned loan set used outside a borrow-check run");
    }
    return *loan_pool();
}

// The references a value carries (D172 `LoanSet`): hash-consed, keyed by loan, iterated in (loan,
// at, permits) order like the sorted vector it replaced. Copy / == O(1), union memoized and
// metered.
class LoanSet {
    LoanPool::Id id = 0;

  public:
    using iterator = LoanPool::Iterator;
    iterator begin() const {
        return id ? iterator(&loan_sets(), id) : iterator();
    }
    iterator end() const {
        return {};
    }
    size_t size() const {
        return id ? loan_sets().size(id) : 0;
    }
    bool empty() const {
        return id == 0;
    }
    // The interned set's id: equal sets, equal keys (the sp6e1 region table hash-conses by it).
    LoanPool::Id key() const {
        return id;
    }
    void clear() {
        id = 0;
    }
    void insert(const Reference& reference) {
        id = loan_sets().insert(id, reference.loan, reference);
    }
    void merge(const LoanSet& other) {
        id = loan_sets().unite(id, other.id);
    }
    bool operator==(const LoanSet&) const = default;
};
// The empty set, for `region_checks ? set.check() : no_loans()` (a reference, no copy).
const LoanSet& no_loans() {
    static const LoanSet empty;
    return empty;
}

// sp6e2 (borrow-sparse.md sp6 §1): the body's loan regions, owned by its checker and installed
// by BorrowChecker::run while the sparse engine runs it (thread-local like the pools). Null under
// the dense engine: every RefSet is then eager.
struct RegionOps {
    static void unite(LoanSet& mine, const LoanSet& theirs) {
        mine.merge(theirs);
    }
    static uint64_t key(const LoanSet& refs) {
        return refs.key();
    }
};
using RefRegions = borrow_sparse::Regions<LoanSet, RegionOps>;
RefRegions*& ref_regions() {
    thread_local RefRegions* table = nullptr;
    return table;
}
// sp6e3 (borrow-sparse.md sp6 §2): keyed joins. While `forward` joins a block's entry under the
// sparse engine it names the block (and whether it is a loop head); join_local names the slot
// (the symbol) and join_deferred a defer site's argument (a negative slot, numbered per body),
// so RefSet::join makes the (block, slot) phi instead of a pair union: a loop head's phi gains
// subs in place and its handle stays the same round to round.
struct JoinKey {
    uint32_t block = 0;
    bool head = false;
    std::optional<int> slot; // set only inside one local / argument join
    // sp6i (D422): at a loop head, the head whose phi a local slot joins into (shared phis);
    // unset = the block itself. A plain function + context (no std::function per slot join);
    // it gets this key, so the context never points back at it.
    uint32_t (*owner)(const void*, const JoinKey&, int) = nullptr;
    const void* owner_context = nullptr;
    std::map<std::pair<const Stmt*, size_t>, int> arguments;
    int argument_slot(const Stmt* site, size_t index) {
        auto [found, fresh] =
            arguments.try_emplace({site, index}, -1 - static_cast<int>(arguments.size()));
        return found->second;
    }
};
JoinKey*& join_key() {
    thread_local JoinKey* key = nullptr;
    return key;
}
// Names `key`'s slot for one join (nothing when no keyed join is running).
struct JoinSlot {
    JoinKey* key = join_key();
    explicit JoinSlot(int slot) {
        if (key) {
            key->slot = slot;
        }
    }
    JoinSlot(const JoinSlot&) = delete;
    JoinSlot& operator=(const JoinSlot&) = delete;
    ~JoinSlot() {
        if (key) {
            key->slot.reset();
        }
    }
};

// A value's references (sp6a, D160 region-dense). Every use goes through an accessor named after
// its sp6 tag (borrow-sparse.md Notes `### sp6a`), so the region engine can change each kind
// separately:
//   Copy / Join: copy, ==, empty, clear, join (handle operations).
//   Def: add + def() (places, reborrows, projections, field writes: materialized).
//   Check: check() (store, active, escape checks: materialized; phase-2 queries from sp6f).
//   Message: message() (certain / may wording: materialized; replay only from sp6f).
// sp6e2: under the sparse engine (a region table installed) a RefSet is a handle into it (null =
// empty): copy = handle copy, clear = null, join = the pair union memo, add = the base of the
// materialized set + the reference. Def / Check / Message materialize (phase-1 snapshot,
// charged; D408: a region under a phi is memoized per table version, hit = 1 unit). sp6e3: a
// block entry join is the keyed (block, slot) phi (`JoinKey`), so loop-head handles stay put
// and == is handle identity. Dense / default: eager (`loans_`),
// behaviour as before.
class RefSet {
    LoanSet loans_;                       // eager (no region table)
    RefRegions::Handle region_ = nullptr; // symbolic (region table installed)

    LoanSet loans() const {
        const RefRegions* table = ref_regions();
        return table ? table->materialize(region_) : loans_;
    }
    // The symbolic invariant empty() and == rely on: null = empty, a non-null region holds a
    // loan (base() makes none for an empty set; unions / phis only join non-null handles).
    // Checked off the meter under CROSSCHECK (an uncached walk per call).
    void verify() const {
        static const bool on =
            environment_value("CRUX_INTERNAL_SPARSE_CROSSCHECK").value_or("") == "1";
        const RefRegions* table = ref_regions();
        if (on && region_ && table && !table->holds_loans(region_)) {
            throw std::logic_error("internal error: a non-null loan region holds no loans");
        }
    }

  public:
    bool empty() const {
        verify();
        return !region_ && loans_.empty();
    }
    void clear() {
        loans_.clear();
        region_ = nullptr;
    }
    void join(const RefSet& other) {
        if (RefRegions* table = ref_regions()) {
            const JoinKey* key = join_key();
            if (key && key->slot) { // a block entry join (sp6e3): the slot's keyed phi
                std::vector<RefRegions::Handle> operands;
                for (RefRegions::Handle side : {region_, other.region_}) {
                    if (side &&
                        std::find(operands.begin(), operands.end(), side) == operands.end()) {
                        operands.push_back(side);
                    }
                }
                const uint32_t block = key->head && *key->slot >= 0 && key->owner
                                           ? key->owner(key->owner_context, *key, *key->slot)
                                           : key->block;
                region_ = table->phi({block, *key->slot}, std::move(operands), key->head);
                return;
            }
            region_ = table->unite(region_, other.region_);
        } else {
            loans_.merge(other.loans_);
        }
    }
    void add(const Reference& reference) {
        if (RefRegions* table = ref_regions()) {
            LoanSet loans = table->materialize(region_);
            loans.insert(reference);
            region_ = table->base(loans);
        } else {
            loans_.insert(reference);
        }
    }
    // sp6i (D422): an owner head's first run puts its anticipated (head, slot) phi here.
    void anticipate(uint32_t head, int slot) {
        if (RefRegions* table = ref_regions(); table && region_) {
            region_ = table->anticipate({head, slot}, region_);
        }
    }
    LoanSet def() const {
        return loans();
    }
    LoanSet check() const {
        return loans();
    }
    LoanSet message() const {
        return loans();
    }
    // D410: the same loans as an eager set (handle materialized), valid with or without a
    // region table installed; the oracle-first crosscheck compares and seeds with these.
    // sp6f H side (D414): the region handle (null when eager or empty), for memos keyed by it.
    RefRegions::Handle region() const {
        return region_;
    }
    RefSet frozen() const {
        RefSet result;
        const RefRegions* table = ref_regions();
        result.loans_ = table && region_ ? table->materialize(region_) : loans_;
        return result;
    }
    bool operator==(const RefSet& other) const {
        verify();
        other.verify();
        // Symbolic: handle identity only (I1; sp6e3 dropped D406's materialized compare). A phi
        // that grew in place compares equal to its old self: phase 2 finds the stale outs.
        return region_ == other.region_ && loans_ == other.loans_;
    }
};

// sp6g2b: lists holder `key` (a local symbol, RefRegions::kDeferred / kHeld) under `refs`'
// region in the region -> holders index the C side reads (sparse engine only: no table else).
// `site` names the call site for the test fault below.
enum class NoteSite { none, join_deferred, join_local, reinstate, retain, store, defer, field };
// Test hook (sp6g3): CRUX_INTERNAL_BORROW_SPARSE_FAULT=note_<site> drops every index note from
// that one call site, so CROSSCHECK's `check_holder_index` (E9000 'a live holder is missing')
// is shown firing per site (test_sparse_holder_index_fault).
NoteSite skipped_note_site() {
    static const NoteSite site = [] {
        const auto value = environment_value("CRUX_INTERNAL_BORROW_SPARSE_FAULT").value_or("");
        return value == "note_join_deferred" ? NoteSite::join_deferred
               : value == "note_join_local"  ? NoteSite::join_local
               : value == "note_reinstate"   ? NoteSite::reinstate
               : value == "note_retain"      ? NoteSite::retain
               : value == "note_store"       ? NoteSite::store
               : value == "note_defer"       ? NoteSite::defer
               : value == "note_field"       ? NoteSite::field
                                             : NoteSite::none;
    }();
    return site;
}
void note_holder(const RefSet& refs, int key, NoteSite site) {
    if (site == skipped_note_site()) {
        return;
    }
    if (const RefRegions* table = ref_regions()) {
        table->note_holder(refs.region(), key);
    }
}

bool within(const Projection& path, const Projection& prefix) {
    return path.size() >= prefix.size() && std::equal(prefix.begin(), prefix.end(), path.begin());
}

void replace(Facts<Projection>& paths, const Projection& prefix,
             const Facts<Projection>& replacement) {
    Facts<Projection> result;
    for (const auto& path : paths) {
        if (!within(path, prefix)) {
            result.insert(path);
        }
    }
    for (const auto& path : replacement) {
        auto combined = prefix;
        combined.insert(combined.end(), path.begin(), path.end());
        result.insert(combined);
    }
    paths = std::move(result);
}

struct Value {
    RefSet references;
    Facts<int> absences;
    Facts<int> moves;
    Facts<Projection> results;
    std::vector<std::pair<Projection, Facts<size_t>>> tags;
    bool terminal = true;
    bool operator==(const Value&) const = default;
    bool present() const {
        return terminal || (!absences.empty() && *absences.rbegin() > 0);
    }
};

const Facts<size_t>* tags_at(const Value& value, const Projection& prefix) {
    for (const auto& [path, tags] : value.tags) {
        if (path == prefix) {
            return &tags;
        }
    }
    return nullptr;
}
bool may_tag(const Value& value, const Projection& prefix, size_t tag) {
    auto tags = tags_at(value, prefix);
    return !tags || tags->contains(tag);
}
void set_tags(Value& value, const Projection& prefix, Facts<size_t> tags) {
    for (auto& [path, current] : value.tags) {
        if (path == prefix) {
            current = std::move(tags);
            return;
        }
    }
    value.tags.emplace_back(prefix, std::move(tags));
    std::sort(value.tags.begin(), value.tags.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
}
void refresh_presence(Value& value, const Type& type) {
    value.absences.clear();
    value.terminal = true;
    const Type* current = &type;
    Projection prefix;
    for (int depth = 0; current->form == Type::Optional; ++depth) {
        if (may_tag(value, prefix, 0)) {
            value.absences.insert(depth);
        }
        if (!may_tag(value, prefix, 1)) {
            value.terminal = false;
            break;
        }
        prefix.push_back(optional_payload);
        current = current->element.get();
    }
}
bool certain_reference(const Value& value, const Reference& reference) {
    if (!value.terminal || !value.absences.empty() || value.references.message().size() != 1) {
        return false;
    }
    Projection prefix;
    for (size_t i = 0; i < reference.at.size();) {
        auto tags = tags_at(value, prefix);
        size_t tag = reference.at[i] == optional_payload ? 1 : reference.at[i];
        if (!tags || tags->size() != 1 || !tags->contains(tag)) {
            return false;
        }
        prefix.push_back(reference.at[i++]);
        if (prefix.back() != optional_payload) {
            if (i == reference.at.size()) {
                throw std::logic_error("internal error: incomplete carried-reference projection");
            }
            prefix.push_back(reference.at[i++]);
        }
    }
    return true;
}

Value basic_value(const Type& type) {
    Value value;
    const Type* current = &type;
    int depth = 0;
    while (current->form == Type::Optional) {
        value.absences.insert(depth++);
        current = current->element.get();
    }
    return value;
}

// Words in a set of result positions (projection paths): what building them writes.
uint64_t words(const Facts<Projection>& paths) {
    uint64_t total = 0;
    for (const auto& path : paths) {
        total += 1 + path.size();
    }
    return total;
}

// Facts a value carries: what copying, joining or comparing it walks.
// The references are one interned set (one word); joining them is metered by the pool (D172).
uint64_t facts(const Value& value) {
    uint64_t total = 2 + value.absences.size() + value.moves.size() + value.results.size();
    for (const auto& [path, tags] : value.tags) {
        total += 1 + path.size() + tags.size();
    }
    return total;
}

Value unite(Value a, const Value& b) {
    charge(facts(b));
    a.references.join(b.references);
    a.absences.insert(b.absences.begin(), b.absences.end());
    a.moves.insert(b.moves.begin(), b.moves.end());
    a.results.insert(b.results.begin(), b.results.end());
    a.terminal = a.terminal || b.terminal;
    std::vector<std::pair<Projection, Facts<size_t>>> common;
    for (auto& [path, tags] : a.tags) {
        if (auto other = tags_at(b, path)) {
            tags.insert(other->begin(), other->end());
            common.emplace_back(std::move(path), std::move(tags));
        }
    }
    a.tags = std::move(common);
    return a;
}

// D110: a field moved out of a local (a pure field path below it), on every incoming path
// (`certain`) or on some only. `span` is one move site, for the diagnostic note.
struct MovedField {
    Projection path;
    bool certain = true;
    Span span;
    bool operator==(const MovedField& other) const {
        return path == other.path && certain == other.certain && span.start == other.span.start &&
               span.end == other.span.end;
    }
};
bool prefix_of(const Projection& prefix, const Projection& path) {
    return prefix.size() <= path.size() && std::equal(prefix.begin(), prefix.end(), path.begin());
}

// R3d.5 (D260): a `move` of a whole local reaching here, for the E0201 / E0203 "moved here"
// note. Display only: never part of state equality, so fixpoints compare exactly as before.
struct MoveSite {
    Span span;
    bool operator==(const MoveSite&) const {
        return true;
    }
};
struct Local {
    enum Status { Ready, Moved, MaybeMoved } status = Ready;
    Type type;
    Value value;
    int scope = 0;
    // A fallible Task local can still receive an output through an executor's
    // registered pointer. Nonnegative values identify that executor's local.
    static constexpr int unknown_executor = -2, idle = -1;
    int task_executor = unknown_executor;
    Facts<Projection> pending_results;
    // Sorted by path. One path never nests another (moving x.a requires all of x.a) except
    // after a join, where x.a from one side and x.a.b from the other are both kept.
    std::vector<MovedField> moved_fields;
    MoveSite move_site = {};
    bool operator==(const Local&) const = default;
};
uint64_t facts(const Local& local) {
    return 1 + facts(local.value) + local.pending_results.size() + local.moved_fields.size();
}
// Lower bound of `path` in a sorted moved-field list: `path` itself when it is moved, else the
// first moved path under it (all of them are contiguous from here), else a later entry or end.
std::vector<MovedField>::const_iterator moved_at(const std::vector<MovedField>& moved,
                                                 const Projection& path) {
    return std::lower_bound(
        moved.begin(), moved.end(), path,
        [](const MovedField& field, const Projection& key) { return field.path < key; });
}
std::vector<MovedField>::iterator moved_at(std::vector<MovedField>& moved, const Projection& path) {
    return std::lower_bound(
        moved.begin(), moved.end(), path,
        [](const MovedField& field, const Projection& key) { return field.path < key; });
}
// Join of two locals' moved fields: a path moved on one side only becomes "maybe moved". Entries
// of the two sides may nest (x.a on one, x.a.b on the other): both are kept, each checked. When
// both sides moved the same paths (a branch that moved nothing new) only the flags change, in
// place: no copy of every path.
void unite(std::vector<MovedField>& a, const std::vector<MovedField>& b) {
    if (std::ranges::equal(a, b, {}, &MovedField::path, &MovedField::path)) {
        for (size_t i = 0; i < a.size(); ++i) {
            a[i].certain = a[i].certain && b[i].certain;
        }
        return;
    }
    std::vector<MovedField> out;
    size_t i = 0, j = 0;
    while (i < a.size() || j < b.size()) {
        if (j == b.size() || (i < a.size() && a[i].path < b[j].path)) {
            out.push_back(a[i++]);
            out.back().certain = false;
        } else if (i == a.size() || b[j].path < a[i].path) {
            out.push_back(b[j++]);
            out.back().certain = false;
        } else {
            out.push_back(a[i]);
            out.back().certain = a[i++].certain && b[j++].certain;
        }
    }
    a = std::move(out);
}

// Persistent map symbol -> Local (D105): a 16-way trie whose nodes and leaves are shared between
// states. Copying a State is O(1); a write copies only the path to its leaf (when shared); joins
// and comparisons skip every subtree both sides share, so their work follows what differs.
class Locals {
    struct Node {
        std::array<std::shared_ptr<Node>, 16> child;
        std::shared_ptr<Local> leaf; // height 0 only
    };
    std::shared_ptr<Node> root;
    int height = 1; // keys < 16^height

    static Node& own(std::shared_ptr<Node>& node) {
        if (!node) {
            node = std::make_shared<Node>();
        } else if (node.use_count() > 1) {
            node = std::make_shared<Node>(*node);
        }
        return *node;
    }
    static size_t digit(int key, int level) {
        return (static_cast<uint32_t>(key) >> (4 * level)) & 15U;
    }
    void grow(int to) {
        for (; height < to; ++height) {
            if (root) {
                auto parent = std::make_shared<Node>();
                parent->child[0] = std::move(root);
                root = std::move(parent);
            }
        }
    }
    static int height_for(int key) {
        int needed = 1;
        while (needed < 8 &&
               (static_cast<uint64_t>(static_cast<uint32_t>(key)) >> (4 * needed)) != 0) {
            ++needed;
        }
        return needed;
    }
    const Node* leaf_node(int key) const {
        if (key < 0 || height_for(key) > height) {
            return nullptr;
        }
        const Node* node = root.get();
        for (int level = height - 1; node && level >= 0; --level) {
            node = node->child[digit(key, level)].get();
        }
        return node;
    }
    template <class F> static void visit(const Node* node, int level, uint32_t key, F& f) {
        if (!node) {
            return;
        }
        if (level < 0) {
            f(static_cast<int>(key), *node->leaf);
            return;
        }
        for (uint32_t d = 0; d < 16; ++d) {
            visit(node->child[d].get(), level - 1, key | (d << (4 * level)), f);
        }
    }
    static bool erase(std::shared_ptr<Node>& node, int key, int level) {
        if (level < 0) {
            node.reset();
            return true;
        }
        auto& child = own(node).child[digit(key, level)];
        if (!erase(child, key, level - 1)) {
            return false;
        }
        for (const auto& c : node->child) {
            if (c) {
                return false;
            }
        }
        node.reset();
        return true;
    }
    template <class Join>
    static void merge(std::shared_ptr<Node>& a, const std::shared_ptr<Node>& b, int level,
                      uint32_t key, Join& join) {
        if (a == b || !b) {
            return;
        }
        if (!a) {
            charge(1);
            a = b;
            return;
        }
        if (level < 0) {
            if (a->leaf != b->leaf) {
                if (ref_regions() && *a->leaf == *b->leaf) {
                    // sp6i (D423): an equal leaf keeps its node, so loop states keep sharing
                    // it (the identity merge skips); charged as equal() charges a leaf.
                    charge(facts(*b->leaf));
                    return;
                }
                auto& node = own(a);
                if (node.leaf.use_count() > 1) {
                    node.leaf = std::make_shared<Local>(*node.leaf);
                }
                join(static_cast<int>(key), *node.leaf, *b->leaf);
            }
            return;
        }
        auto& node = own(a);
        for (uint32_t d = 0; d < 16; ++d) {
            merge(node.child[d], b->child[d], level - 1, key | (d << (4 * level)), join);
        }
    }
    static bool equal(const Node* a, const Node* b, int level) {
        if (a == b) {
            return true;
        }
        if (!a || !b) {
            return false;
        }
        if (level < 0) {
            if (a->leaf == b->leaf) {
                return true;
            }
            charge(facts(*b->leaf));
            return *a->leaf == *b->leaf;
        }
        for (size_t d = 0; d < 16; ++d) {
            if (!equal(a->child[d].get(), b->child[d].get(), level - 1)) {
                return false;
            }
        }
        return true;
    }

  public:
    const Local* find(int key) const {
        const Node* node = leaf_node(key);
        return node ? node->leaf.get() : nullptr;
    }
    bool contains(int key) const {
        return find(key) != nullptr;
    }
    // Read access: no copy.
    const Local& at(int key) const {
        const Local* local = find(key);
        if (!local) {
            throw std::out_of_range("internal error: missing local in borrow checking");
        }
        return *local;
    }
    // Mutable access: copies the shared path and leaf first.
    Local& at(int key) {
        if (!contains(key)) {
            throw std::out_of_range("internal error: missing local in borrow checking");
        }
        std::shared_ptr<Node>* node = &root;
        for (int level = height - 1; level >= 0; --level) {
            node = &own(*node).child[digit(key, level)];
        }
        auto& leaf = own(*node).leaf;
        if (leaf.use_count() > 1) {
            leaf = std::make_shared<Local>(*leaf);
        }
        return *leaf;
    }
    void set(int key, Local local) {
        if (key < 0) {
            throw std::logic_error("internal error: negative local symbol in borrow checking");
        }
        grow(height_for(key));
        std::shared_ptr<Node>* node = &root;
        for (int level = height - 1; level >= 0; --level) {
            node = &own(*node).child[digit(key, level)];
        }
        own(*node).leaf = std::make_shared<Local>(std::move(local));
    }
    void erase(int key) {
        if (contains(key)) {
            erase(root, key, height - 1);
        }
    }
    // Calls f(symbol, local) in symbol order.
    template <class F> void for_each(F f) const {
        visit(root.get(), height - 1, 0, f);
    }
    // Joins b into this map: shared subtrees are skipped, subtrees only b has are shared in (one
    // unit each), and join(symbol, mine, theirs) runs on each pair of distinct leaves (sp6d3:
    // the symbol lets the sparse engine mask a side's stale references, D186).
    template <class Join> void merge(const Locals& b, Join join) {
        Locals other = b;
        const int to = std::max(height, other.height);
        grow(to);
        other.grow(to);
        merge(root, other.root, height - 1, 0, join);
    }
    bool operator==(const Locals& b) const {
        if (root == b.root && height == b.height) {
            return true;
        }
        Locals mine = *this, other = b;
        const int to = std::max(height, other.height);
        mine.grow(to);
        other.grow(to);
        return equal(mine.root.get(), other.root.get(), to - 1);
    }
};

// A statement temporary's loans: one reference, or (D165, sparse engine) one retained value
// whose references (its RefSet handle) are all held; such a reference is certain iff `certain`
// and certain_reference(value, it), computed where the live loans are read.
struct Held {
    Reference reference;
    bool certain;
    std::optional<Value> value = {};
    bool operator==(const Held&) const = default;
};
struct Deferred {
    const Stmt* site;
    int scope;
    std::vector<Value> arguments;
    bool certain = true;
    bool operator==(const Deferred&) const = default;
};
uint64_t facts(const Deferred& action) {
    uint64_t total = 1;
    for (const auto& argument : action.arguments) {
        total += facts(argument);
    }
    return total;
}
// The dense flow state behind the rule code's view (borrow_view.hpp, sp4 D156).
struct StateTraits {
    using Locals = crux::Locals;
    using Local = crux::Local;
    using Ids = IdSet;
    using Held = crux::Held;
    using Deferred = crux::Deferred;
    static void charge(uint64_t units) {
        crux::charge(units);
    }
    static uint64_t facts(const Deferred& action) {
        return crux::facts(action);
    }
    static void join_deferred(std::vector<Deferred>& a, const std::vector<Deferred>& b) {
        // Sites are unique within one state: match them through an index, linear in the list.
        std::unordered_map<const Stmt*, size_t> in_a, in_b;
        for (size_t i = 0; i < a.size(); ++i) {
            in_a.emplace(a[i].site, i);
        }
        for (size_t i = 0; i < b.size(); ++i) {
            in_b.emplace(b[i].site, i);
        }
        for (auto& action : a) {
            if (!in_b.contains(action.site)) {
                action.certain = false;
            }
        }
        for (const auto& action : b) {
            auto found = in_a.find(action.site);
            if (found == in_a.end()) {
                auto conditional = action;
                conditional.certain = false;
                a.push_back(std::move(conditional));
            } else {
                auto& target = a[found->second];
                target.certain = target.certain && action.certain;
                for (size_t i = 0; i < action.arguments.size(); ++i) {
                    JoinKey* key = join_key();
                    const JoinSlot slot(key ? key->argument_slot(action.site, i) : 0);
                    target.arguments[i] =
                        unite(std::move(target.arguments[i]), action.arguments[i]);
                    note_holder(target.arguments[i].references, RefRegions::kDeferred,
                                NoteSite::join_deferred);
                }
            }
        }
    }
    static void wrote(int id) {
        borrow_sparse::wrote(id);
    }
    // D186: stale references are masked only under the sparse engine.
    static bool masked() {
        return stale_masked();
    }
    static bool has_refs(const Local& local) {
        return !local.value.references.empty();
    }
    static void drop_refs(Local& local) {
        local.value.references.clear();
    }
    static void revived() {
        ++revive_count();
    }
    static void join_local(int id, Local& mine, const Local& theirs) {
        const JoinSlot slot(id);
        join_local(mine, theirs);
        note_holder(mine.value.references, id,
                    NoteSite::join_local); // the joined handle (keyed phi / union)
    }
    static void join_local(Local& mine, const Local& theirs) {
        if (mine.task_executor != theirs.task_executor) {
            mine.task_executor = Local::unknown_executor;
        }
        if (mine.status != theirs.status) {
            mine.status = Local::MaybeMoved;
        }
        if (mine.move_site.span.end == 0) { // R3d.5: keep a move site from either side
            mine.move_site = theirs.move_site;
        }
        mine.value = unite(std::move(mine.value), theirs.value);
        mine.pending_results.insert(theirs.pending_results.begin(), theirs.pending_results.end());
        if (!mine.moved_fields.empty() || !theirs.moved_fields.empty()) {
            charge(mine.moved_fields.size() + theirs.moved_fields.size());
            unite(mine.moved_fields, theirs.moved_fields);
        }
    }
};
using State = borrow_view::Dense<StateTraits>;
// sp5 slice 6 (D174): flow-insensitive Steensgaard points-to over one body. A class (union-find
// node) stands for the storage of some locals, field-insensitive (a struct, array or owner
// payload is its local's storage); its pointee class holds what that storage's references
// may point to. `&x` / reference copies / bindings unify; a call conflates its arguments and
// their pointees (returned borrows, writes through `&mut` arguments). An indirect write
// (`*r = v`, `r.f = v`, `(*r).f = v` through references) may define every local of its place's
// slot class: the may-defs a sparse engine needs. The crosscheck asks the dense pass's write
// log to stay inside them (a missed may-def = an unsound sparse accept).
class MayDefs {
  public:
    MayDefs(const Function& function, const Program& program) : program(program) {
        for (const auto& parameter : function.parameters) {
            node(parameter.symbol);
            if (parameter.symbol >= 0 && parameter.type.contains_borrow()) {
                parameters.push_back(parameter.symbol);
            }
        }
        if (function.body) {
            statement(*function.body);
        }
    }
    // sp6h (sp6 §7): the locals of the indirect Assign `st`'s slot class (none: not indirect).
    void slot_members(const Stmt& st, std::vector<int>& out) {
        // A place through a value no reference reached (`*c_call() = 0`: class -1) names no
        // local's storage.
        if (auto slot = slots.find(&st); slot != slots.end() && slot->second >= 0) {
            const uint32_t root = find(static_cast<uint32_t>(slot->second));
            append_members(root, out);
            // A parameter's referent is no local: its facts live on the parameter's own local,
            // so a write through a reborrow of it (`let c = &mut s.n; *c = 1`, a `&mut` match
            // payload) defines the parameter too (DF.4a debt: CROSSCHECK E9000 otherwise).
            for (const int parameter : parameters) {
                std::unordered_set<uint32_t> seen;
                for (uint32_t c = find(nodes.at(parameter)); seen.insert(c).second;) {
                    if (pointee[c] < 0) {
                        break;
                    }
                    c = find(static_cast<uint32_t>(pointee[c]));
                    if (c == root) {
                        out.push_back(parameter);
                        break;
                    }
                }
            }
        }
    }
    // sp6h: the locals of `symbol`'s class and of every class its references reach (a call's
    // writes through `&mut` arguments and their pointees).
    void reach_members(int symbol, std::vector<int>& out) {
        auto at = nodes.find(symbol);
        if (at == nodes.end()) {
            return;
        }
        std::unordered_set<uint32_t> seen;
        for (uint32_t c = find(at->second); seen.insert(c).second;) {
            append_members(c, out);
            if (pointee[c] < 0) {
                break;
            }
            c = find(static_cast<uint32_t>(pointee[c]));
        }
    }
    // Every symbol a statement names (its place, right side, match bindings).
    static void named(const Expr& e, std::vector<int>& out) {
        // A checker temporary (rvalue receiver / scrutinee / array base) is defined here too.
        if ((e.kind == Expr::Name || e.kind == Expr::Temporary) && e.symbol >= 0) {
            out.push_back(e.symbol);
        }
        for (const auto& arg : e.args) {
            if (arg) {
                named(*arg, out);
            }
        }
        for (const auto& arm : e.arms) {
            for (int symbol : arm->symbols) {
                if (symbol >= 0) {
                    out.push_back(symbol);
                }
            }
            if (arm->guard) {
                named(*arm->guard, out);
            }
            if (arm->expr) {
                named(*arm->expr, out);
            }
            if (arm->body) { // RF2.d.2 (D1068): a value match's leaving block arm
                for (const auto& st : arm->body->statements) {
                    if (!st) {
                        continue;
                    }
                    if (st->symbol >= 0) {
                        out.push_back(st->symbol);
                    }
                    for (const E* inner : {&st->place, &st->expr, &st->condition}) {
                        if (*inner) {
                            named(**inner, out);
                        }
                    }
                }
            }
        }
    }

  private:
    const Program& program;
    std::vector<uint32_t> parent, size;
    std::vector<int32_t> pointee;
    std::unordered_map<int, uint32_t> nodes;
    // Borrowing parameters (their referents live outside the body) + raw pointer bindings.
    std::vector<int> parameters;
    std::unordered_map<const Stmt*, int32_t> slots;          // indirect Assign -> its place's class
    std::unordered_map<uint32_t, std::vector<int>> members_; // class root -> its locals (lazy)

    void append_members(uint32_t root, std::vector<int>& out) {
        if (members_.empty()) { // classes are final once built: group the locals once
            for (const auto& [symbol, at] : nodes) {
                members_[find(at)].push_back(symbol);
            }
        }
        if (auto found = members_.find(root); found != members_.end()) {
            out.insert(out.end(), found->second.begin(), found->second.end());
        }
    }

    uint32_t find(uint32_t x) {
        while (parent[x] != x) {
            parent[x] = parent[parent[x]];
            x = parent[x];
        }
        return x;
    }
    int32_t fresh() {
        const auto id = static_cast<uint32_t>(parent.size());
        parent.push_back(id);
        size.push_back(1);
        pointee.push_back(-1);
        return static_cast<int32_t>(id);
    }
    int32_t node(int symbol) {
        if (symbol < 0) {
            return fresh();
        }
        if (auto at = nodes.find(symbol); at != nodes.end()) {
            return static_cast<int32_t>(find(at->second));
        }
        const int32_t id = fresh();
        nodes.emplace(symbol, static_cast<uint32_t>(id));
        return id;
    }
    // Steensgaard join: unify two classes and, recursively, their pointees.
    int32_t unify(int32_t a, int32_t b) {
        if (a < 0) {
            return b;
        }
        if (b < 0) {
            return a;
        }
        std::vector<std::pair<uint32_t, uint32_t>> todo{
            {static_cast<uint32_t>(a), static_cast<uint32_t>(b)}};
        while (!todo.empty()) {
            auto [x, y] = todo.back();
            todo.pop_back();
            x = find(x);
            y = find(y);
            if (x == y) {
                continue;
            }
            if (size[x] < size[y]) {
                std::swap(x, y);
            }
            parent[y] = x;
            size[x] += size[y];
            if (pointee[x] < 0) {
                pointee[x] = pointee[y];
            } else if (pointee[y] >= 0) {
                todo.emplace_back(static_cast<uint32_t>(pointee[x]),
                                  static_cast<uint32_t>(pointee[y]));
            }
        }
        return static_cast<int32_t>(find(static_cast<uint32_t>(a)));
    }
    int32_t deref(int32_t c) {
        if (c < 0) {
            return -1;
        }
        const uint32_t at = find(static_cast<uint32_t>(c));
        if (pointee[at] < 0) {
            const int32_t next = fresh();
            pointee[find(static_cast<uint32_t>(c))] = next;
            return next;
        }
        return static_cast<int32_t>(find(static_cast<uint32_t>(pointee[at])));
    }
    static bool owner(const Expr& e) {
        return e.type.form == Type::Owner;
    }
    // The class whose storage `place` designates.
    int32_t address(const Expr& e) {
        switch (e.kind) {
        case Expr::Name:
            return node(e.symbol);
        case Expr::Member:
        case Expr::Index:
        case Expr::Subslice:
        case Expr::Length: {
            for (size_t i = 1; i < e.args.size(); ++i) {
                value(*e.args[i]);
            }
            const auto& base = *e.args[0];
            return base.type.reference() ? value(base) : address(base);
        }
        case Expr::Dereference:
            return owner(*e.args[0]) ? address(*e.args[0]) : value(*e.args[0]);
        case Expr::Temporary:
            value(e);
            return node(e.symbol);
        default: {
            const int32_t contents = value(e);
            const int32_t slot = fresh();
            pointee[static_cast<size_t>(slot)] = contents;
            return slot;
        }
        }
    }
    // The class `e`'s references may point to (-1: none seen).
    int32_t value(const Expr& e) {
        switch (e.kind) {
        case Expr::Name:
            return e.symbol >= 0 ? deref(node(e.symbol)) : -1;
        case Expr::Borrow:
            return address(*e.args[0]);
        case Expr::Subslice: // HX1.2: a view points into its base's storage (like a borrow)
            return address(e);
        case Expr::RawAddress: // HX1.2: `&raw mut v` points to v's storage
            return address(*e.args[0]);
        case Expr::Temporary: {
            const int32_t v = value(*e.args[0]);
            bind(e.symbol, v, false);
            return v;
        }
        case Expr::Dereference:
            return owner(*e.args[0]) ? value(*e.args[0]) : deref(value(*e.args[0]));
        case Expr::Member:
        case Expr::Index:
        case Expr::Length:
            return deref(address(e));
        case Expr::Match: {
            const int32_t scrutinee = value(*e.args[0]);
            int32_t joined = -1;
            for (const auto& arm : e.arms) {
                for (int symbol : arm->symbols) {
                    bind(symbol, scrutinee, e.args[0]->type.reference());
                }
                if (arm->guard) {
                    value(*arm->guard);
                }
                if (arm->body) { // D1107: an `if` arm's statements run before its value
                    statement(*arm->body);
                }
                if (arm->expr) {
                    joined = unify(joined, value(*arm->expr));
                }
            }
            return joined;
        }
        default: {
            if (e.kind == Expr::Integer) {
                return -1;
            }
            const bool call = e.kind == Expr::Call || e.kind == Expr::MethodCall;
            int32_t joined = -1;
            for (const auto& arg : e.args) {
                if (!arg) {
                    continue;
                }
                const int32_t v = value(*arg);
                joined = unify(joined, v);
                if (call && v >= 0) {
                    joined = unify(joined, deref(joined));
                }
            }
            return joined;
        }
        }
    }
    // A binding of `symbol` from `source`'s references; a borrowed scrutinee may bind either
    // a reference into the referent or a payload copy.
    void bind(int symbol, int32_t source, bool borrowed) {
        if (symbol < 0) {
            return;
        }
        const int32_t mine = deref(node(symbol));
        unify(mine, source);
        if (borrowed) {
            unify(mine, deref(source));
        }
    }
    static bool indirect(const Expr& e) {
        switch (e.kind) {
        case Expr::Dereference:
            return !owner(*e.args[0]) || indirect(*e.args[0]);
        case Expr::Member:
        case Expr::Index:
        case Expr::Subslice:
            return e.args[0]->type.reference() || indirect(*e.args[0]);
        default:
            return false;
        }
    }
    void statement(const Stmt& st) {
        switch (st.kind) {
        case Stmt::Binding:
            if (st.expr) {
                bind(st.symbol, value(*st.expr), false);
            }
            if (st.symbol >= 0 && st.type.pointer()) {
                // HX1.2: a place through a raw pointer roots at the pointer, like a parameter's
                // referent at the parameter (`let m = &mut *p; m.x = 1` defines p).
                parameters.push_back(st.symbol);
            }
            break;
        case Stmt::Assign: {
            const int32_t v = st.expr ? value(*st.expr) : -1;
            const int32_t slot = address(*st.place);
            unify(deref(slot), v);
            // Replacing an executor also invalidates the registrations of its
            // tasks. spawn_in has unified their storage classes with its own.
            if (indirect(*st.place) ||
                program.is_lang_item(LangItem::LocalExecutor, st.place->type)) {
                slots[&st] = slot;
            }
            break;
        }
        case Stmt::IfLet: {
            const int32_t v = value(*st.condition);
            bind(st.symbol, v, false);
            break;
        }
        default:
            for (const E* e : {&st.expr, &st.condition, &st.place}) {
                if (*e) {
                    value(**e);
                }
            }
            break;
        }
        for (const auto& child : st.statements) {
            statement(*child);
        }
        for (const Stmt* child :
             {st.init.get(), st.body.get(), st.otherwise.get(), st.increment.get()}) {
            if (child) {
                statement(*child);
            }
        }
    }
};
// sp6h (sp6 §7, D166): static defs, one CSR row per forward-graph step + one per block branch:
// the symbols a step may define = the symbols it names (place, right side, temporaries,
// binding / if-let / arm symbols), the closing scope's list (Close), the slot class of an
// indirect Assign place and, for each call, the classes its arguments' references reach (M).
// Conservative (I6): a write outside its row is a sparse-engine hole (CROSSCHECK E9000), a row
// wider than the writes only costs precision. Built off the meter, CROSSCHECK only (sp6i
// reads the rows for owners); freed with the forward pass.
class StaticDefs {
  public:
    StaticDefs(MayDefs& classes, const borrow_cfg::Forward& graph, bool skip_m) {
        using borrow_cfg::Step;
        std::vector<int> row;
        for (uint32_t bi = 0; bi < graph.blocks.size(); ++bi) {
            first_row.push_back(static_cast<uint32_t>(offsets.size()));
            for (const auto& step : graph.block_steps(bi)) {
                row.clear();
                switch (step.kind) {
                case Step::Simple:
                    statement(classes, *step.stmt, row, skip_m);
                    break;
                case Step::Close: {
                    const auto scope = graph.scope_symbols(step.scope);
                    row.insert(row.end(), scope.begin(), scope.begin() + step.count);
                    break;
                }
                case Step::ArmExpr:
                    expression(classes, *step.arm->expr, row, skip_m);
                    break;
                case Step::ArmGuard:
                    expression(classes, *step.arm->guard, row, skip_m);
                    break;
                case Step::Return:
                    if (step.stmt->expr) {
                        expression(classes, *step.stmt->expr, row, skip_m);
                    }
                    break;
                default: // Enter / Prune / ClearHeld / End: deaths only
                    break;
                }
                add(row);
            }
            row.clear();
            if (graph.blocks[bi].stmt &&
                graph.blocks[bi].branch != borrow_cfg::ForwardBlock::Goto) {
                statement(classes, *graph.blocks[bi].stmt, row, skip_m);
            }
            add(row);
        }
        offsets.push_back(static_cast<uint32_t>(defs.size()));
    }
    // Block `block`'s step `index` (index == its step count: the branch).
    bool contains(uint32_t block, size_t index, int symbol) const {
        const size_t at = first_row[block] + index;
        return std::binary_search(defs.begin() + offsets[at], defs.begin() + offsets[at + 1],
                                  symbol);
    }
    size_t size() const {
        return defs.size();
    }
    // Every symbol block `block`'s rows name (steps + branch; may repeat).
    template <class F> void each_symbol(uint32_t block, F&& f) const {
        const size_t end = block + 1 < first_row.size() ? first_row[block + 1] : offsets.size() - 1;
        for (size_t row = first_row[block]; row < end; ++row) {
            for (uint32_t i = offsets[row]; i < offsets[row + 1]; ++i) {
                f(defs[i]);
            }
        }
    }

  private:
    std::vector<uint32_t> first_row, offsets;
    std::vector<int> defs;

    void add(std::vector<int>& row) {
        std::sort(row.begin(), row.end());
        row.erase(std::unique(row.begin(), row.end()), row.end());
        offsets.push_back(static_cast<uint32_t>(defs.size()));
        defs.insert(defs.end(), row.begin(), row.end());
    }
    // The statement's own expressions (a compound statement's branch: its condition / scrutinee).
    static void statement(MayDefs& classes, const Stmt& st, std::vector<int>& row, bool skip_m) {
        if (st.symbol >= 0) {
            row.push_back(st.symbol);
        }
        for (const E* e : {&st.place, &st.expr, &st.condition}) {
            if (*e) {
                expression(classes, **e, row, skip_m);
            }
        }
        if (!skip_m && st.kind == Stmt::Assign) {
            classes.slot_members(st, row);
        }
        // D419: `if let v = &opt` / `= r` binds into the referent (as a borrowed match).
        if (!skip_m && st.kind == Stmt::IfLet && st.condition && st.condition->type.reference()) {
            std::vector<int> scrutinee;
            MayDefs::named(*st.condition, scrutinee);
            for (const int symbol : scrutinee) {
                classes.reach_members(symbol, row);
            }
        }
    }
    static void expression(MayDefs& classes, const Expr& e, std::vector<int>& row, bool skip_m) {
        MayDefs::named(e, row);
        if (!skip_m) {
            calls(classes, e, row);
        }
    }
    static void calls(MayDefs& classes, const Expr& e, std::vector<int>& row) {
        // D419: a borrowed `match` scrutinee's payload bindings write the referent's local
        // (the classes its references reach), like a call's `&mut` argument.
        // sp6j slice 2: a read through a reference (`*q` of a Result) may write the referent
        // (its result obligation is observed), so a dereference reaches like one too.
        const bool borrowed = (e.kind == Expr::Match || e.kind == Expr::Dereference) &&
                              !e.args.empty() && e.args[0] && e.args[0]->type.reference();
        if (e.kind == Expr::Call || e.kind == Expr::MethodCall || borrowed) {
            std::vector<int> args;
            for (const auto& arg : e.args) {
                if (arg) {
                    MayDefs::named(*arg, args);
                }
            }
            for (const int symbol : args) {
                classes.reach_members(symbol, row);
            }
        }
        for (const auto& arg : e.args) {
            if (arg) {
                calls(classes, *arg, row);
            }
        }
        for (const auto& arm : e.arms) {
            if (arm->guard) {
                calls(classes, *arm->guard, row);
            }
            if (arm->expr) {
                calls(classes, *arm->expr, row);
            }
            if (arm->body) { // RF2.d.2 (D1068): a value match's leaving block arm
                for (const auto& st : arm->body->statements) {
                    if (!st) {
                        continue;
                    }
                    for (const E* inner : {&st->place, &st->expr, &st->condition}) {
                        if (*inner) {
                            calls(classes, **inner, row);
                        }
                    }
                    if (st->kind == Stmt::Assign) {
                        classes.slot_members(*st, row);
                    }
                }
            }
        }
    }
};

// sp6i slice 2 (sp6 §8, D167, D422): shared loop-head phis. The loop forest over the forward
// graph (borrow_ssa.cpp's union-find: a head's first predecessor is its entry edge, inner heads
// have larger indexes) laid out so each loop is one contiguous position range, and per symbol
// the sorted positions of the blocks whose static-defs rows name it. A head h shares its phi of
// symbol s with its parent p's when every def of s in p lies in h (equal def counts) and h's
// exit reaches p's one latch on a straight path (no branch, no other loop: so that path holds
// no def of s and every value h's back edges bring reaches p's back edge). Then h's phi equals
// p's (h's entry = p's entry + h's back-edge values, which p's latch already carries). The
// owner is the outermost head reached that way; it only needs the counts of h and its top-level
// loop (equal -> every loop in between has the same defs). O(blocks + defs) to build (charged),
// O(log defs) per query.
class ShareForest {
  public:
    static constexpr uint32_t none = UINT32_MAX;
    ShareForest(const borrow_cfg::Forward& graph, const StaticDefs& defs) {
        const auto& blocks = graph.blocks;
        const auto count = static_cast<uint32_t>(blocks.size());
        std::vector<uint32_t> innermost(count, none), rep(count), stamp(count, none), stack;
        parent_.assign(count, none);
        head_.assign(count, false);
        for (uint32_t b = 0; b < count; ++b) {
            rep[b] = b;
        }
        auto find = [&](uint32_t b) {
            uint32_t root = b;
            while (rep[root] != root) {
                root = rep[root];
            }
            while (rep[b] != root) {
                b = std::exchange(rep[b], root);
            }
            return root;
        };
        for (uint32_t h = count; h-- > 0;) {
            const auto preds = graph.block_predecessors(h);
            if (!blocks[h].loop_head || preds.empty()) {
                continue;
            }
            head_[h] = true;
            innermost[h] = h;
            stamp[h] = h;
            for (size_t i = 1; i < preds.size(); ++i) {
                const uint32_t x = find(preds[i].from);
                if (stamp[x] != h) {
                    stamp[x] = h;
                    stack.push_back(x);
                }
            }
            while (!stack.empty()) {
                const uint32_t x = stack.back();
                stack.pop_back();
                if (head_[x]) {
                    parent_[x] = h;
                } else {
                    innermost[x] = h;
                }
                rep[x] = h;
                const auto x_preds = graph.block_predecessors(x);
                units += 1 + x_preds.size();
                for (const auto& edge : x_preds) {
                    const uint32_t y = find(edge.from);
                    if (stamp[y] != h) {
                        stamp[y] = h;
                        stack.push_back(y);
                    }
                }
            }
            if (find(preds[0].from) == h) { // irreducible: no sharing anywhere
                head_.assign(count, false);
                return;
            }
        }
        // Layout (borrow_ssa.cpp): each loop's blocks and inner loops in block order.
        const uint32_t root = count;
        std::vector<std::vector<uint32_t>> children(count + 1);
        for (uint32_t b = 0; b < count; ++b) {
            if (head_[b]) {
                children[parent_[b] == none ? root : parent_[b]].push_back(count + 1 + b);
                children[b].push_back(b);
            } else {
                children[innermost[b] == none ? root : innermost[b]].push_back(b);
            }
        }
        position_.assign(count, none);
        low_.assign(count, none);
        high_.assign(count, 0);
        uint32_t next_position = 0;
        std::vector<std::pair<uint32_t, size_t>> walk{{root, 0}};
        while (!walk.empty()) {
            auto& [node, next] = walk.back();
            if (next == children[node].size()) {
                if (node != root && low_[node] != none) {
                    high_[node] = next_position - 1;
                }
                walk.pop_back();
                continue;
            }
            const uint32_t item = children[node][next++];
            if (item > count) {
                low_[item - count - 1] = next_position;
                walk.emplace_back(item - count - 1, 0);
            } else {
                position_[item] = next_position++;
            }
        }
        units += count;
        // Def positions per symbol, in layout order (sorted).
        std::vector<uint32_t> order(count, none);
        for (uint32_t b = 0; b < count; ++b) {
            if (position_[b] != none) {
                order[position_[b]] = b;
            }
        }
        for (const uint32_t b : order) {
            if (b == none) {
                continue;
            }
            defs.each_symbol(b, [&](int symbol) {
                ++units;
                auto& at = positions_[symbol];
                if (at.empty() || at.back() != position_[b]) {
                    at.push_back(position_[b]);
                }
            });
        }
        // top = outermost loop; link_top = the outermost head reached through linked loops.
        top_.assign(count, none);
        link_top_.assign(count, none);
        for (uint32_t h = 0; h < count; ++h) {
            if (!head_[h]) {
                continue;
            }
            const uint32_t p = parent_[h];
            top_[h] = p == none ? h : top_[p];
            link_top_[h] = p != none && linked(graph, innermost, h, p) ? link_top_[p] : h;
        }
        // Anticipated phis: per symbol and top-level loop T holding defs of it, the innermost
        // loop L holding all of them (ranges nest: the first loop up from the first def's that
        // spans the last); L's owner o != L -> o anticipates the symbol's phi on its first run,
        // so the handle the loop nest copies never changes (inner heads then join into it).
        auto loop_of = [&](uint32_t at) {
            const uint32_t b = order[at];
            return head_[b] ? b : innermost[b];
        };
        for (const auto& [symbol, at] : positions_) {
            for (size_t i = 0; i < at.size();) {
                const uint32_t first = loop_of(at[i]);
                if (first == none) {
                    ++i;
                    continue;
                }
                const uint32_t top = top_[first];
                size_t j = i;
                while (j + 1 < at.size() && at[j + 1] <= high_[top]) {
                    ++j;
                }
                uint32_t loop = first;
                while (high_[loop] < at[j]) {
                    ++units;
                    loop = parent_[loop];
                }
                owned_[link_top_[loop]].push_back(symbol);
                i = j + 1;
            }
        }
        for (auto& [head, symbols] : owned_) {
            std::sort(symbols.begin(), symbols.end());
        }
    }
    // The symbols head `h` anticipates a phi for (none: null).
    const std::vector<int>* owned(uint32_t h) const {
        const auto found = owned_.find(h);
        return found == owned_.end() ? nullptr : &found->second;
    }
    // The head whose (head, s) phi head `h` joins s into (h itself when it does not share).
    uint32_t owner(uint32_t h, int symbol) const {
        if (h >= head_.size() || !head_[h] || link_top_[h] == h) {
            return h;
        }
        const auto found = positions_.find(symbol);
        if (found == positions_.end()) {
            return h;
        }
        const uint32_t inner = defs_in(found->second, h);
        if (inner == 0 || inner != defs_in(found->second, top_[h])) {
            return h;
        }
        return link_top_[h];
    }
    uint64_t units = 0; // build work, charged by the caller

  private:
    std::vector<uint32_t> parent_, position_, low_, high_, top_, link_top_;
    std::vector<bool> head_;
    std::unordered_map<int, std::vector<uint32_t>> positions_;
    std::unordered_map<uint32_t, std::vector<int>> owned_;

    uint32_t defs_in(const std::vector<uint32_t>& at, uint32_t loop) const {
        return static_cast<uint32_t>(std::upper_bound(at.begin(), at.end(), high_[loop]) -
                                     std::lower_bound(at.begin(), at.end(), low_[loop]));
    }
    // h's exit block reaches p's only latch through blocks of p itself, one successor each.
    bool linked(const borrow_cfg::Forward& graph, const std::vector<uint32_t>& innermost,
                uint32_t h, uint32_t p) {
        const auto head_succs = graph.block_successors(h);
        const auto outer_preds = graph.block_predecessors(p);
        if (outer_preds.size() != 2 || head_succs.size() != 2) {
            return false;
        }
        const uint32_t latch = outer_preds[1].from;
        uint32_t at = head_succs[1];
        for (;;) {
            ++units;
            if (at >= innermost.size() || innermost[at] != p || head_[at]) {
                return false;
            }
            if (at == latch) {
                return true;
            }
            const auto succs = graph.block_successors(at);
            if (succs.size() != 1) {
                return false;
            }
            at = succs[0];
        }
    }
};

// Test hooks' own work (crosscheck, static defs) stays off the meter: units and E0002 must not
// depend on a test hook.
struct MeterPause {
    // sp6h (sp6g3b review): memo / index fills made while paused are undone too, so a hook's
    // rerun never pre-pays the metered pass (borrow_undo.hpp).
    borrow_undo::MemoUndoScope undo;
    uint64_t work = borrow_work(), budget = borrow_budget(), limit = dovetail_limit();
    std::array<uint64_t, static_cast<size_t>(Site::count)> sites = site_units();
    MeterPause() {
        borrow_budget() = UINT64_MAX;
        dovetail_limit() = UINT64_MAX;
    }
    MeterPause(const MeterPause&) = delete;
    MeterPause& operator=(const MeterPause&) = delete;
    ~MeterPause() {
        borrow_work() = work;
        site_units() = sites;
        borrow_budget() = budget;
        dovetail_limit() = limit;
    }
};

State unite(State a, const State& b) {
    SiteScope site_scope(Site::edge);
    return State::unite(std::move(a), b);
}

struct Loan {
    Path path;
    bool mut;
    Span span;
    bool handle_read = false;
    // CX-688: a shared loan on a raw pointer's place taken by `&*p` / `&mut *p` (D662). It
    // stands for the untracked pointee: a deref through it reaches the pointee place below it
    // (referent_path), exclusive for `&mut *p` (`anchor_mut`; `let s = &mut *p; f(s)`).
    bool anchor = false, anchor_mut = false;
};
// The place a dereference through `loan` (id `id`) reaches, and whether it may be taken
// exclusively: the loan's own place, or for a raw-pointer anchor its pointee (CX-688).
Path referent_path(const Loan& loan, int id) {
    Path path = loan.path;
    if (loan.anchor) {
        path.fields.push_back(pointee_origin + static_cast<size_t>(id));
    }
    return path;
}
bool referent_mut(const Loan& loan) {
    return loan.anchor ? loan.anchor_mut : loan.mut;
}
struct Access {
    Path path;
    IdSet permits;
    bool mut = true, certain = true;
    int ignore_local = -1;
    std::optional<size_t> held_limit = {};
    bool handle_read = false;
    // sp6g2: the loans of the references this place was reached through (`permits` = the union
    // of their permits), the direct parents of a loan taken here (the C side's child edges).
    IdSet parents = {};
};

// Engine switch (borrow-sparse.md sp6b, D160). The sp6 region-dense engine decides by default
// since the flip (sp6j); CRUX_INTERNAL_BORROW_DENSE=1 forces the dense path, the test-only oracle
// (D176) `tests/borrow_diff.py --oracle` and the fuzz differential compare against.
enum class Engine : uint8_t { dense, sparse };
// D424 (sp6j): the fuzz differential picks the engine per input on its thread.
std::optional<Engine>& engine_override() {
    thread_local std::optional<Engine> engine;
    return engine;
}
Engine borrow_engine() {
    if (const auto forced = engine_override()) {
        return *forced;
    }
    static const Engine engine = [] {
        return environment_value("CRUX_INTERNAL_BORROW_DENSE").value_or("") == "1" ? Engine::dense
                                                                                   : Engine::sparse;
    }();
    return engine;
}
// Test hook (sp6b): CRUX_INTERNAL_BORROW_SPARSE_FAULT=1 makes the sparse engine raise E9000 on
// every body whose analyse() returned without an error, so a harness test can show
// `borrow_diff --oracle` sees a difference. A body analyse() rejected (any error, E0002 included)
// keeps its own first error. The fault is raised before the cross-function E0210 destructor pass,
// which still runs on the faulted bodies. Reject only: it can never turn a rejected program into
// an accepted one. Ignored by the dense engine. `=replay` (D183) raises the same fault but lets
// check_body replay it dense like a real reject, so a test reaches the "dense accepts a sparse
// reject" branch (the fault stays the body's diagnostic). `=replay_stop` (sp6d3) is `=replay` whose
// dense replay throws a bare Stop that adds nothing, so a test shows the sparse diagnostics
// survive. `=addressed` (D188) raises no E9000: the sparse engine runs with A = {}, so every
// local-rooted loan misses the A guard and the body reruns dense (its result is the body's).
// `=close` (sp6g2b) raises no E9000: the sparse store check lets a reference escape to a
// shallower scope (no E0204 at the store), so the scope close meets a live outliving loan and
// raises E0204 itself, CROSSCHECK comparing close H == C on a non-null loan (user code reaches
// no such close: the store check always fires first). Reject only (the store still escapes).
// `=edges` (sp6g3b) records no child-loan edge, so CROSSCHECK's I7 permits hook (`borrow`)
// raises E9000 at the first reference taken through another one.
// static_m (sp6h): static-defs rows without M (no slot class / call reach), so the hook's
// E9000 on an indirect write can be shown.
// permit_fold (sp7g): a permits_of fold miss adds a bogus permit id, so CROSSCHECK's fold ==
// per-reference scan compare is shown firing (E9000); without CROSSCHECK the forced E9000 above.
// oracle (HX1.2, D1002): oracle_verify treats the first live local it compares as differing from
// the dense oracle (a seeded mismatch), so a test shows the D410 compare raises E9000; no forced
// E9000 otherwise (CROSSCHECK only: without it no oracle pass runs).
// lost (F4 review): every borrowed call result drops its loans before availability is judged, so
// a test shows the lost-loan guard (E9000) firing, for a whole result and for a pruned variant;
// no forced E9000 otherwise. Both engines.
enum class Fault {
    off,
    on,
    replay,
    replay_stop,
    addressed,
    close,
    edges,
    static_m,
    permit_fold,
    oracle,
    lost
};
Fault sparse_fault() {
    static const Fault fault = [] {
        const auto value = environment_value("CRUX_INTERNAL_BORROW_SPARSE_FAULT").value_or("");
        return value == "1"             ? Fault::on
               : value == "replay"      ? Fault::replay
               : value == "replay_stop" ? Fault::replay_stop
               : value == "addressed"   ? Fault::addressed
               : value == "close"       ? Fault::close
               : value == "edges"       ? Fault::edges
               : value == "static_m"    ? Fault::static_m
               : value == "permit_fold" ? Fault::permit_fold
               : value == "oracle"      ? Fault::oracle
               : value == "lost"        ? Fault::lost
                                        : Fault::off;
    }();
    return fault;
}
// The env value that selected `fault` (the forced E9000 message names it).
const char* fault_name(Fault fault) {
    switch (fault) {
    case Fault::off:
        return "off";
    case Fault::on:
        return "1";
    case Fault::replay:
        return "replay";
    case Fault::replay_stop:
        return "replay_stop";
    case Fault::addressed:
        return "addressed";
    case Fault::close:
        return "close";
    case Fault::edges:
        return "edges";
    case Fault::static_m:
        return "static_m";
    case Fault::permit_fold:
        return "permit_fold";
    case Fault::oracle:
        return "oracle";
    case Fault::lost:
        return "lost";
    }
    return "?";
}

enum class TaskEffect { None, Create, Spawn, Run, Take };

struct ReceiverViewLookup {
    explicit ReceiverViewLookup(const Program& program);
    std::unordered_map<std::string_view, std::pair<size_t, const Function*>> by_link;
    std::unordered_map<const Function*, size_t> unit_of;
    // Resolved anew from the sealed types in the current program, including on
    // a snapshot hit. No caller or cached body supplies an effect flag.
    const Function* task_new = nullptr;
    const Function* task_spawn = nullptr;
    const Function* task_run = nullptr;
    const Function* task_take = nullptr;

    TaskEffect task_effect(const Expr& e) const {
        if (!task_new || !task_spawn || !task_run || !task_take || e.kind != Expr::Call ||
            e.dyn_slot != -1 || e.args.empty()) {
            return TaskEffect::None;
        }
        if (e.instance_call) {
            const auto* callee = e.instance_call->generic;
            if (callee == task_new) {
                return TaskEffect::Create;
            }
            if (callee == task_spawn) {
                return TaskEffect::Spawn;
            }
            if (callee == task_take) {
                return TaskEffect::Take;
            }
        } else if (!e.link_name.empty() && e.link_name == task_run->link_name) {
            const auto found = by_link.find(e.link_name);
            if (found != by_link.end() && found->second.second == task_run) {
                return TaskEffect::Run;
            }
        }
        return TaskEffect::None;
    }
};

struct PermitEntry {
    uint64_t generation;
    IdSet permits;
};
struct EscapeSummary {
    int max_scope = std::numeric_limits<int>::min();
    bool temp_resource = false;
    bool temp_root = false;
    bool foreign = false; // a root other than the `from` input (verify_return)
    bool operator==(const EscapeSummary&) const = default;
};
struct EscapeEntry {
    uint64_t generation;
    uint64_t scopes;
    EscapeSummary summary;
};
// Phase 5B: reusable per-thread scratch tables for BorrowChecker. On MSVC STL, each empty
// std::unordered_map / std::unordered_set / std::map / std::set allocates 1-2 heap blocks on
// construction and frees them on destruction (~57 alloc/free pairs per function x 4,555 fns
// contending on the heap lock across 10 worker threads). Pooling tables per thread eliminates
// that churn while keeping nested/reentrant BorrowChecker runs completely isolated.
struct BorrowTables {
    std::vector<Loan> loans;
    std::map<const Expr*, std::map<std::pair<Path, bool>, int>> identities;
    std::unordered_map<const MatchArm*, std::vector<Path>> guard_frozen;
    std::map<const Expr*, size_t> returned_origins;
    std::unordered_map<Root, int, RootHash> root_scopes;
    std::unordered_set<Root, RootHash> temporary_resources;
    std::unordered_set<Root, RootHash> temporary_roots;
    std::unordered_map<Root, size_t, RootHash> parameter_roots;
    std::unordered_map<int, std::vector<Reference>> carried_parameters;
    std::unordered_map<int, size_t> value_loan_parameter;
    std::unordered_map<int, std::vector<std::pair<Projection, Reference>>> carried_nested;
    std::unordered_map<int, std::vector<Reference>> borrowed_carried;
    std::unordered_map<int, int> returned_input_of;
    std::set<ReplacementCall> replacement_edges;
    std::unordered_map<const Expr*, S> spawn_sites;
    std::unordered_map<uint64_t, IdSet> exit_memo;
    std::unordered_map<RefRegions::Handle, PermitEntry> permit_memo;
    std::unordered_map<Root, std::vector<int>, RootHash> loans_by_root;
    std::unordered_map<int, std::vector<int>> loan_children;
    std::unordered_set<uint64_t> child_edges;
    std::unordered_map<int, std::vector<RefRegions::Handle>> loan_bases;
    std::unordered_map<RefRegions::Handle, EscapeEntry> escape_memo;
    std::vector<const Type*> summary_types;
    std::unordered_map<const Type*, size_t> summary_index;
    std::unordered_map<std::string, int> global_roots;
    std::vector<const std::string*> global_names;
    std::unordered_set<int> destructured;
    borrow_cfg::Graph cfg;
    borrow_cfg::Forward forward_cfg;
    bool forward_cfg_in_use = false;

    template <typename C> static void reset_hash(C& c) {
        if (!c.empty()) {
            c.clear();
        }
        if (c.bucket_count() > 256) {
            C{}.swap(c);
        }
    }
    void reset() {
        loans.clear();
        if (loans.capacity() > 512) {
            loans.shrink_to_fit();
        }
        if (!identities.empty()) {
            identities.clear();
        }
        reset_hash(guard_frozen);
        if (!returned_origins.empty()) {
            returned_origins.clear();
        }
        reset_hash(root_scopes);
        reset_hash(temporary_resources);
        reset_hash(temporary_roots);
        reset_hash(parameter_roots);
        reset_hash(carried_parameters);
        reset_hash(value_loan_parameter);
        reset_hash(carried_nested);
        reset_hash(borrowed_carried);
        reset_hash(returned_input_of);
        if (!replacement_edges.empty()) {
            replacement_edges.clear();
        }
        reset_hash(spawn_sites);
        reset_hash(exit_memo);
        reset_hash(permit_memo);
        reset_hash(loans_by_root);
        reset_hash(loan_children);
        reset_hash(child_edges);
        reset_hash(loan_bases);
        reset_hash(escape_memo);
        summary_types.clear();
        if (summary_types.capacity() > 256) {
            summary_types.shrink_to_fit();
        }
        reset_hash(summary_index);
        reset_hash(global_roots);
        global_names.clear();
        if (global_names.capacity() > 256) {
            global_names.shrink_to_fit();
        }
        reset_hash(destructured);
        cfg.clear();
        forward_cfg.clear();
        forward_cfg_in_use = false;
    }
};
struct BorrowTablesSlot {
    static std::vector<std::unique_ptr<BorrowTables>>& pool() {
        thread_local std::vector<std::unique_ptr<BorrowTables>> free_list = [] {
            std::vector<std::unique_ptr<BorrowTables>> v;
            v.reserve(4);
            return v;
        }();
        return free_list;
    }
    std::unique_ptr<BorrowTables> owned;
    BorrowTablesSlot() {
        auto& fl = pool();
        if (!fl.empty()) {
            owned = std::move(fl.back());
            fl.pop_back();
        } else {
            owned = std::make_unique<BorrowTables>();
        }
    }
    BorrowTablesSlot(const BorrowTablesSlot&) = delete;
    BorrowTablesSlot& operator=(const BorrowTablesSlot&) = delete;
    ~BorrowTablesSlot() {
        if (owned) {
            try {
                owned->reset();
                auto& fl = pool();
                if (fl.size() < 4) {
                    fl.push_back(std::move(owned));
                }
            } catch (...) { // NOLINT(bugprone-empty-catch): destructor must never throw; drop
                            // table cleanly on OOM.
            }
        }
    }
    BorrowTables& get() const noexcept {
        return *owned;
    }
};

class BorrowChecker {
    BorrowTablesSlot tables_slot;
    BorrowTables& tables = tables_slot.get();
    Source& source;
    Function& function;
    Program& program;
    const ReceiverViewLookup* receiver_views = nullptr;
    size_t current_unit = SIZE_MAX;
    borrow_results::Body generic_results;
    bool cancellation = false;
    // The body's interned tables (sp2), freed with the checker: pools first, so every set below
    // refers into them.
    borrow_place::IdPool id_table{charge};
    LoanPool loan_table{charge};
    // sp6e2: the sparse engine's loan regions (RefSet handles point into it); empty when dense.
    RefRegions region_table{charge};
    std::vector<Loan>& loans = tables.loans;
    // Per-place loan index: loans counted {all, exclusive} per place node. A place conflicts only
    // with a loan that overlaps it, so access() skips the live-loan scan when no loan that could
    // conflict overlaps the place; without this, a call passing n references costs O(n^2).
    borrow_place::PlaceIndex place_index{charge, returned_origin};
    // `signature`: a reference parameter's own loans (analyse), whose root is not a `&` site.
    void add_loan(Loan loan, bool signature = false) {
        // D188 A guard: the sparse engine's stale-reference mask (D186) is sound only while every
        // loan root is in A, so a root outside it reruns the body dense (check_body); CLOSE_CHECK
        // turns it into E9000. Globals carry no local state; signature loans are not `&` sites.
        const Root root = loan.path.root;
        if (body_engine == Engine::sparse && !signature &&
            (root.is_local() || root.is_parameter()) && liveness &&
            !liveness->addressed(root.symbol())) {
            if (close_check()) {
                source.fail("E9000",
                            "internal error: loan root outside the addressed set (A) in '" +
                                function.name + "'",
                            loan.span);
            }
            throw AddressedMiss{};
        }
        place_index.add_loan(loan.path.root, loan.path.fields, loan.mut);
        if (body_engine == Engine::sparse) { // the C side's index: the dense oracle pays nothing
            loans_by_root[loan.path.root].push_back(static_cast<int>(loans.size()));
        }
        record_loan(source, loan.span, loan.mut); // R3d.5 facts hook (D260)
        loans.push_back(std::move(loan));
    }
    std::map<const Expr*, std::map<std::pair<Path, bool>, int>>& identities = tables.identities;
    // L8 (D649): the places a `&mut` scrutinee designates, per guarded arm. A guard may read them
    // but not write or `&mut`-borrow them: a false guard falls through to later arms that bind
    // payload fields by the variant the scrutinee held when it was dispatched.
    std::unordered_map<const MatchArm*, std::vector<Path>>& guard_frozen = tables.guard_frozen;
    // D410: loans from oracle_loans on were taken by the oracle pass; oracle_indexed marks those
    // the sparse pass has put back in the place index (restored to before the oracle).
    size_t oracle_loans = SIZE_MAX;
    std::vector<bool> oracle_indexed;
    std::map<const Expr*, size_t>& returned_origins = tables.returned_origins;
    std::unordered_map<Root, int, RootHash>& root_scopes = tables.root_scopes;
    std::unordered_set<Root, RootHash>& temporary_resources = tables.temporary_resources;
    std::unordered_set<Root, RootHash>& temporary_roots = tables.temporary_roots;
    std::unordered_map<Root, size_t, RootHash>& parameter_roots = tables.parameter_roots;
    // R4b b7 (D745): per `&R` parameter symbol, the references its referent carries (`at` = the
    // borrowed field path inside R); each loan is a child of the parameter's own loan.
    std::unordered_map<int, std::vector<Reference>>& carried_parameters = tables.carried_parameters;
    // R4-5 (D1025): each by-value parameter loan (made at entry) -> its parameter index.
    std::unordered_map<int, size_t>& value_loan_parameter = tables.value_loan_parameter;
    // DF.3b slice 5 (D767): the second carried level. Per `&R` parameter symbol, for each
    // reference field of R whose referent carries loans (`f: &F`, F a `ref` parameter), the
    // referent's loans at {parameter, [carried_loans, field.., carried_loans, at..]}, each a child
    // of that field's carried loan. `first` = the reference field's path inside R.
    std::unordered_map<int, std::vector<std::pair<Projection, Reference>>>& carried_nested =
        tables.carried_nested;
    // R4b b7: per loan of a `&t` borrow of a ref struct local, the references t carried then.
    std::unordered_map<int, std::vector<Reference>>& borrowed_carried = tables.borrowed_carried;
    // DF.3c slice 3 (K16a): per call-result loan, the input loan it was taken below (-1 when
    // more than one), so a store can tell a split of the moved-out view from a reborrow.
    std::unordered_map<int, int>& returned_input_of = tables.returned_input_of;
    std::set<ReplacementCall>& replacement_edges = tables.replacement_edges;
    const Stmt* registering_defer = nullptr;
    // R8.3 (S2): one hold site per `Scope.start` call (the Deferred join key), made on first use.
    std::unordered_map<const Expr*, S>& spawn_sites = tables.spawn_sites;
    // Holders prune() dropped while the right operand of `&&` / `||` / `??` ran (null otherwise).
    // The a3 graph has no block for the operand, so its join (unite of the left state, which
    // still holds them) gets no edge-death row: the logged ids become prune candidates again.
    std::vector<int>* prune_log = nullptr;
    // R4-5 slice 3 (D1031): per fresh arena place dereferenced by the current place walk, the
    // loans its pointer carried (marker stripped). Cleared around each value read / reborrow.
    std::vector<std::pair<Path, std::vector<Reference>>> deref_carried;
    // test hook counters (forward-work line)
    uint64_t forward_runs = 0, forward_steps = 0, forward_scans = 0, prune_scans = 0;
    uint64_t exit_hits = 0, exit_misses = 0, addressed_misses = 0;
    // sp6d5 exit memo (D185): per (loop h, canonical exit point c, D187) the full_plain(h)
    // symbols dead at c, one interned set. The sparse engine drops a plain holder from the index
    // only (D186), so a loop exit's plain drops are one set minus: a miss walks full_plain(h) once
    // (1 unit per id), a hit costs 1 unit. Belongs to the body's checker (freed with it); one
    // entry per charged miss, so O(source) under the budget.
    std::unordered_map<uint64_t, IdSet>& exit_memo = tables.exit_memo;
    uint64_t exit_memo_ids = 0; // ids held by exit_memo (an empty entry counts 1): `tables`
    // sp6f H side (D414): a region's permit union (every reference's permits), valid while the
    // region's generation is unchanged. 1 unit per entry made (+ the references unioned), 1
    // per hit; one entry per region (<= regions, `tables`), freed with the checker.
    std::unordered_map<RefRegions::Handle, PermitEntry>& permit_memo = tables.permit_memo;
    // sp6g C side (sp6 §6): the reverse indexes the candidate-first query walks. A reference's
    // permits are the borrowed place's permits + its own loan (`borrow`), so `loan_children[p]`
    // (every loan taken through a place permitting p) + p are the loans whose references can
    // permit p. `loans_by_root`: loan ids per root (add_loan). `loan_bases`: loan -> the base
    // regions holding a reference to it, indexed from `made_bases()` as they come
    // (`bases_indexed`). All O(source), freed with the checker. Filled only in a sparse body:
    // `loans_by_root` is guarded in add_loan, and the region table (whose `made_bases()` and
    // `Region::ups` the others read) is installed only for the sparse engine (`Symbolic`).
    std::unordered_map<Root, std::vector<int>, RootHash>& loans_by_root = tables.loans_by_root;
    std::unordered_map<int, std::vector<int>>& loan_children = tables.loan_children;
    std::unordered_set<uint64_t>& child_edges = tables.child_edges;
    std::unordered_map<int, std::vector<RefRegions::Handle>>& loan_bases = tables.loan_bases;
    size_t bases_indexed = 0;
    // Fault::close (sp6g3 review nit): only the body's first escaping store (by span start) skips
    // its E0204, so the fault never hides a later store's own escape. Keyed on span.start alone:
    // a BorrowChecker checks one function, and a fixpoint revisits the same store at the same
    // span, so one start names one store site.
    std::optional<size_t> close_fault_store;
    // sp6f2 (sp6 §6): a region's escape summary for the store / match / defer checks: the
    // deepest root scope its loans borrow from and whether any borrows a temporary resource /
    // root. Valid while the region's generation and `scope_version` (bumped when root_scopes
    // or the temporary sets change) are unchanged; same charges + bound as permit_memo.
    std::unordered_map<RefRegions::Handle, EscapeEntry>& escape_memo = tables.escape_memo;
    uint64_t scope_version = 0;
    // Sparse engine phases (borrow-sparse.md sp6 §4, D161 D162): phase 1 = the worklist with
    // the Check-tagged checks off (access conflicts, close / store / return / match / defer
    // E0204-E0902 per reference); phase 2 = one RPO pass over the fixpoint entries, checks on.
    // Dense keeps them on throughout. phase2_runs = phase-2 block runs, validations = phase-2
    // passes whose outs differed from phase 1 (stale snapshot: phase 1 resumes; eager = 0).
    bool region_checks = true;
    Engine engine; // this run's engine: check_body replays a sparse reject with the dense one
    // The engine the body runs under (the D188 A guard): `engine` reads dense while the
    // oracle-first crosscheck runs its dense pass inside a sparse body (D410).
    Engine body_engine;
    // D410: the dense oracle pass hands its fixpoint block entries out here (eager sets).
    std::vector<std::optional<State>>* oracle_sink = nullptr;
    uint64_t spent; // units on the meter when run() starts (a replay's sparse run)
    uint64_t phase2_runs = 0, validations = 0;
    borrow_cfg::Graph& cfg = tables.cfg;          // outlives `liveness`, which points into it
    std::optional<borrow_ssa::Liveness> liveness; // built by compute_liveness
    // sp6h static-defs hook (CROSSCHECK): the running forward pass's rows, the write log the
    // hook installs per block transfer and the rows' total.
    const StaticDefs* step_defs = nullptr;
    borrow_sparse::WriteLog static_log;
    uint64_t static_def_count = 0;
    uint64_t shared_joins = 0; // sp6i (D422): head joins keyed by an owner head
    uint64_t oracle_runs = 0;  // D410 oracle passes run (forward-work line: tests see it ran)
    size_t end_locals = 0;     // most locals still in a state when the body ends or returns
    int scope = 0;
    // Set by `move` for its projected operand: that place evaluation consumes its obligations.
    bool consume_next = false;
    // DF.2b (D759): while the value of `place = value` with `place` reached through a reference
    // is evaluated, the place and value; `restore_moved` once its one `move place` ran.
    const Expr* restore_place = nullptr;
    const Expr* restore_value = nullptr;
    const std::vector<Access>* restore_targets = nullptr;
    bool restore_moved = false;

    // Every result position of `type` below `prefix`; `one_level` stops after one level and
    // summarizes each child (expanding a summary where a projection needs it).
    void result_paths(const Type& type, Projection prefix, Facts<Projection>& paths,
                      bool one_level = false) const {
        // Unbounded by count: every result path is a distinct Result inside one value, so the
        // paths are bounded by the value's storage (storage_limit), and the recursion depth by
        // the type nesting and aggregate nesting guards.
        if (!generic_results.tracks(type)) {
            return;
        }
        // An opaque parameter has one position for both kinds of duty.
        if (type.form == Type::Parameter) {
            paths.insert(prefix);
            return;
        }
        // DF.4a (spec 9 Linear): a linear root is itself one obligation (E0208), beside the
        // positions its fields hold; only a move of the whole value ends it.
        if (type.form == Type::Named && type.traits->linear_root) {
            paths.insert(prefix);
        }
        if (type.form == Type::Result) {
            paths.insert(prefix);
            auto success = prefix;
            success.insert(success.end(), {0, 0});
            descend(*type.element, std::move(success), paths, one_level);
            prefix.insert(prefix.end(), {1, 0});
            descend(*type.error, std::move(prefix), paths, one_level);
        } else if (type.form == Type::Optional) {
            prefix.push_back(optional_payload);
            descend(*type.element, std::move(prefix), paths, one_level);
        } else if (type.form == Type::Owner) {
            // The obligation follows the owner path (R4a.7): positions behind the handle stay
            // one summary until a place projects into them, so a recursive type (`next: own
            // Node?`) lists finitely many.
            prefix.push_back(owner_deref);
            summarize(*type.element, std::move(prefix), paths);
        } else if (type.form == Type::Named) {
            if (type.traits->enumeration) {
                const auto& variants = program.enumerations->at(type.name)->variants;
                for (size_t v = 0; v < variants.size(); ++v) {
                    for (size_t f = 0; f < variants[v].fields.size(); ++f) {
                        auto field = prefix;
                        field.push_back(v);
                        field.push_back(f);
                        descend(variants[v].fields[f].type, std::move(field), paths, one_level);
                    }
                }
            } else {
                const auto& fields = program.structures->at(type.name)->fields;
                for (size_t f = 0; f < fields.size(); ++f) {
                    auto field = prefix;
                    field.push_back(f);
                    descend(fields[f].type, std::move(field), paths, one_level);
                }
            }
        } else {
            throw std::logic_error(
                "internal error: indirect result storage reached value analysis");
        }
    }
    void descend(const Type& type, Projection prefix, Facts<Projection>& paths,
                 bool one_level) const {
        if (one_level) {
            summarize(type, std::move(prefix), paths);
        } else {
            result_paths(type, std::move(prefix), paths);
        }
    }
    // Types named by summaries, indexed in first-use order (deterministic within a body).
    std::vector<const Type*>& summary_types = tables.summary_types;
    std::unordered_map<const Type*, size_t>& summary_index = tables.summary_index;
    void summarize(const Type& type, Projection prefix, Facts<Projection>& paths) const {
        if (!generic_results.tracks(type)) {
            return;
        }
        auto [found, inserted] = summary_index.emplace(&type, summary_types.size());
        if (inserted) {
            summary_types.push_back(&type);
        }
        prefix.push_back(every_result);
        prefix.push_back(found->second);
        paths.insert(prefix);
    }
    // The type at `path[from..]` below `type`, or null when the path leaves its value.
    const Type* type_at(const Type& type, const Projection& path, size_t from) const {
        const Type* current = &type;
        for (size_t i = from; i < path.size();) {
            if (current->form == Type::Array && current->length != Type::unsized &&
                current->element->contains_borrow()) {
                current = current->element.get(); // PF1.b (D1036): no position of its own
            } else if ((current->form == Type::Optional && path[i] == optional_payload) ||
                       (current->form == Type::Owner && path[i] == owner_deref)) {
                current = current->element.get();
                ++i;
            } else if (current->form == Type::Result && i + 1 < path.size() && path[i] <= 1 &&
                       path[i + 1] == 0) {
                current = path[i] == 0 ? current->element.get() : current->error.get();
                i += 2;
            } else if (current->form == Type::Named && current->traits->enumeration) {
                const auto& variants = program.enumerations->at(current->name)->variants;
                if (i + 1 >= path.size() || path[i] >= variants.size() ||
                    path[i + 1] >= variants[path[i]].fields.size()) {
                    return nullptr;
                }
                current = &variants[path[i]].fields[path[i + 1]].type;
                i += 2;
            } else if (current->form == Type::Named) {
                const auto& fields = program.structures->at(current->name)->fields;
                if (path[i] >= fields.size()) {
                    return nullptr;
                }
                current = &fields[path[i]].type;
                ++i;
            } else {
                return nullptr;
            }
        }
        return current;
    }
    // DF.4a: whether obligation position `path` below `type` is (or, a summary, holds) a result
    // (E0301, pending on every exit) rather than only linear values (E0208, success exits).
    bool result_position(const Type& type, const Projection& path) const {
        if (summary(path)) {
            return summary_types[path.back()]->contains_result();
        }
        const Type* at = type_at(type, path, 0);
        return !at || at->form == Type::Result;
    }
    bool any_result(const Type& type, const Facts<Projection>& paths) const {
        for (const auto& path : paths) {
            if (result_position(type, path)) {
                return true;
            }
        }
        return false;
    }
    // A latent result imposes a condition on its parameter at a loss site.
    // A linear root is its own position. Its fields have separate paths.
    bool abandon_path(const Type& type, const Projection& path) {
        const auto* at = summary(path) ? summary_types[path.back()] : type_at(type, path, 0);
        if (!at) {
            return true;
        }
        if (summary(path) || at->form == Type::Parameter) {
            generic_results.abandon(*at);
        }
        return at->contains_linear();
    }
    bool abandon_paths(const Type& type, const Facts<Projection>& paths) {
        if (function.generics.empty()) {
            return !paths.empty();
        }
        bool linear = false;
        for (const auto& path : paths) {
            linear |= abandon_path(type, path);
        }
        return linear;
    }
    // Is the element represented in the projection tree? A visible field
    // already has precise facts (e.g. a known-empty optional). A raw pointer
    // to an allocation and the contents of Uninit have no such projection.
    bool has_element_projection(const Type& owner, const Type& element) const {
        std::vector<const Type*> work{&owner};
        std::unordered_set<const Type*> seen;
        while (!work.empty()) {
            const auto* type = work.back();
            work.pop_back();
            charge(1);
            if (*type == element) {
                return true;
            }
            if (!type->contains_linear() || (type->traits && type->traits->never_drops) ||
                !seen.insert(type).second) {
                continue;
            }
            Facts<Projection> fields;
            result_paths(*type, {}, fields, true);
            charge(fields.size());
            for (const auto& field : fields) {
                if (summary(field)) {
                    work.push_back(summary_types[field.back()]);
                }
            }
        }
        return false;
    }
    // A path can name a particular linear root or summarize many possible
    // obligations in an unexamined payload. Visit each summarized type once,
    // even when many fields share it. A cleanup flag on some other field does
    // not give this root a rollback destructor.
    void check_rollback(const Type& type, const Facts<Projection>& pending, Span span,
                        std::string_view point) const {
        if (!type.contains_linear() || pending.empty()) {
            return;
        }
        std::vector<const Type*> work;
        std::unordered_set<const Type*> seen;
        const auto enqueue = [&](const Type& sub) {
            if (sub.contains_linear() && seen.insert(&sub).second) {
                work.push_back(&sub);
            }
        };
        const auto check_root = [&](const Type& at) {
            if (at.form != Type::Named || !at.traits || !at.traits->linear_root) {
                return;
            }
            if (!at.traits->destructor) {
                source.fail("E0208",
                            "cancellation " + std::string(point) + " could drop a live linear `" +
                                display_diagnostic_type(program, at) +
                                "` without rollback. Supply a synchronous `drop fn` or consume "
                                "the value before suspension",
                            span);
            }
            // A generic owner can drop its storage while silently abandoning
            // elements held behind a pointer. D869 makes each admitted linear
            // argument part of the owner's duty even without a visible field.
            const auto hidden = [&](const auto& instance) {
                if (!instance.instance_of) {
                    return;
                }
                const auto& params = instance.instance_of->generics;
                charge(instance.instance_args.size());
                for (size_t i = 0; i < instance.instance_args.size() && i < params.size(); ++i) {
                    const auto& arg = instance.instance_args[i];
                    if (params[i].linear && arg.contains_linear() &&
                        !has_element_projection(at, arg)) {
                        enqueue(arg);
                    }
                }
            };
            if (at.traits->enumeration) {
                const auto* item = program.enumerations->at(at.name);
                if (!item->ref_enum) {
                    hidden(*item);
                }
            } else {
                const auto* item = program.structures->at(at.name);
                if (!item->ref_struct) {
                    hidden(*item);
                }
            }
        };
        const auto visit = [&](const Type& base, const Facts<Projection>& paths) {
            charge(1 + paths.size());
            for (const auto& path : paths) {
                if (summary(path)) {
                    enqueue(*summary_types[path.back()]);
                } else if (const auto* at = type_at(base, path, 0)) {
                    check_root(*at);
                }
            }
        };
        visit(type, pending);
        while (!work.empty()) {
            const auto* sub = work.back();
            work.pop_back();
            Facts<Projection> paths;
            result_paths(*sub, {}, paths, true);
            visit(*sub, paths);
        }
    }
    // E0208 at an exit or overwrite that would end the linear value(s) pending in `local`.
    void fail_linear(const Local& local, std::string_view what, Span span) {
        std::string message(what);
        message += linear_consume_hint(program, local.type);
        source.fail("E0208", message, span);
    }
    // Positions below `prefix`, re-rooted there; a summary above it yields the summary of the
    // projected type.
    Facts<Projection> project_results(const Facts<Projection>& paths,
                                      const Projection& prefix) const {
        Facts<Projection> result;
        for (const auto& path : paths) {
            const size_t base = path.size() - 2;
            if (summary(path) && prefix.size() > base &&
                std::equal(path.begin(), path.begin() + static_cast<std::ptrdiff_t>(base),
                           prefix.begin())) {
                if (const auto* type = type_at(*summary_types[path.back()], prefix, base)) {
                    summarize(*type, {}, result);
                }
            } else if (within(path, prefix)) {
                result.insert(Projection(path.begin() + static_cast<std::ptrdiff_t>(prefix.size()),
                                         path.end()));
            }
        }
        return result;
    }
    // Expands, one level at a time, every summary whose base lies above `prefix` (or at it, when
    // `inclusive`), so positions at and below `prefix` are listed apart from their siblings.
    void expand_toward(Facts<Projection>& paths, const Projection& prefix, bool inclusive) const {
        for (;;) {
            std::optional<Projection> found;
            for (const auto& path : paths) {
                const size_t base = path.size() - 2;
                if (summary(path) &&
                    (base < prefix.size() || (inclusive && base == prefix.size())) &&
                    std::equal(path.begin(), path.begin() + static_cast<std::ptrdiff_t>(base),
                               prefix.begin())) {
                    found = path;
                    break;
                }
            }
            if (!found) {
                return;
            }
            paths.erase_if([&](const Projection& path) { return path == *found; });
            const auto& type = *summary_types[found->back()];
            found->resize(found->size() - 2);
            result_paths(type, std::move(*found), paths, true);
        }
    }
    void replace_results(Facts<Projection>& paths, const Projection& prefix,
                         const Facts<Projection>& replacement) const {
        expand_toward(paths, prefix, false);
        replace(paths, prefix, replacement);
    }
    Value unknown(const Type& type) const {
        auto value = basic_value(type);
        summarize(type, {}, value.results);
        // One summary per result-bearing type (D105), not 2^depth positions.
        charge(facts(value) + words(value.results));
        return value;
    }
    // D1031 / D1034: below a place the current walk reached by dereferencing a pointer that
    // carries its referent's loans (a fresh arena place, an `ArenaList.get` element), those
    // loans relative to `fields`; nullopt when no recorded dereference reached it.
    std::optional<std::vector<Reference>> recorded_carried(const Root& root,
                                                           const Projection& fields) const {
        for (const auto& [key, references] : deref_carried) {
            if (key.root != root || !within(fields, key.fields)) {
                continue;
            }
            const Projection below(fields.begin() + static_cast<std::ptrdiff_t>(key.fields.size()),
                                   fields.end());
            std::vector<Reference> result;
            for (const auto& reference : references) {
                if (within(reference.at, below)) {
                    auto inner = reference;
                    inner.at.erase(inner.at.begin(),
                                   inner.at.begin() + static_cast<std::ptrdiff_t>(below.size()));
                    result.push_back(std::move(inner));
                }
            }
            return result;
        }
        return std::nullopt;
    }
    // R4b b7 (D745): the references the ref struct at `path` carries below `extra` (`at`
    // relative to that field): a local's stored value, or a `&R` parameter's carried loans.
    // nullopt = the referent's loans are unknown (a returned origin, a deeper carried level).
    std::optional<std::vector<Reference>> carried_references(const State& state, const Path& path,
                                                             const Projection& extra,
                                                             const Type& type) const {
        Projection fields = path.fields;
        fields.insert(fields.end(), extra.begin(), extra.end());
        const auto special = [](size_t field) {
            return field == carried_loans || field == owner_deref || returned_origin(field);
        };
        std::vector<Reference> result;
        if (auto recorded = recorded_carried(path.root, fields)) {
            return recorded;
        }
        if (!fields.empty() && fields[0] == carried_loans && path.root.is_parameter() &&
            std::none_of(fields.begin() + 1, fields.end(), special)) {
            // DF.3b slice 5 (D767): inside a `&R` parameter's referent, below a reference
            // field (`(*$env).f` of `f: &F`): that field's referent's loans (second level).
            const auto found = carried_nested.find(path.root.symbol());
            if (found == carried_nested.end()) {
                return std::nullopt;
            }
            const Projection rest(fields.begin() + 1, fields.end());
            bool matched = false;
            for (const auto& [first, reference] : found->second) {
                if (!within(rest, first)) {
                    continue;
                }
                matched = true;
                const Projection below(rest.begin() + static_cast<std::ptrdiff_t>(first.size()),
                                       rest.end());
                if (within(reference.at, below)) {
                    auto inner = reference;
                    inner.at.erase(inner.at.begin(),
                                   inner.at.begin() + static_cast<std::ptrdiff_t>(below.size()));
                    result.push_back(std::move(inner));
                }
            }
            if (!matched) {
                return std::nullopt;
            }
            return result;
        }
        if (std::any_of(fields.begin(), fields.end(), special)) {
            return std::nullopt;
        }
        if (std::any_of(fields.begin(), fields.end(), fresh_field)) {
            return std::nullopt; // D1031: no recorded dereference reached it
        }
        if (const auto* local = local_find(state, path)) {
            for (const auto& reference : projection(local->value, fields, type).references.def()) {
                result.push_back(reference);
            }
            return result;
        }
        if (!path.root.is_parameter()) {
            return std::nullopt;
        }
        const auto found = carried_parameters.find(path.root.symbol());
        if (found == carried_parameters.end()) {
            return std::nullopt;
        }
        for (auto reference : found->second) {
            if (within(reference.at, fields)) {
                reference.at.erase(reference.at.begin(),
                                   reference.at.begin() +
                                       static_cast<std::ptrdiff_t>(fields.size()));
                result.push_back(std::move(reference));
            }
        }
        return result;
    }
    // R4b b7: a `from p.field` call's returned input = the loans that field carries: of a
    // by-value ref struct argument, its references at the field; of a `&R` argument, the
    // referent's carried loans there.
    // DF.2 (D128, D745): a borrow stored through a reference to a ref struct
    // (`self.rest = self.rest.slice(1, n)`) may carry only loans the referent already holds at
    // that field position, so the caller's view of the referent's loans never grows. Any other
    // loan (another input's, a local's, a fresh reborrow of the field itself) is E0204.
    void same_loan_store(const Expr& place, const std::vector<Access>& targets, const Value& value,
                         const State& state, Span span) const {
        if (!region_checks || !place.type.contains_borrow()) {
            return;
        }
        // The field path below the innermost reference to borrow-carrying storage.
        Projection extra;
        bool through = false;
        bool indexed = false;
        for (const Expr* at = &place;
             at->kind == Expr::Member || at->kind == Expr::Index || at->kind == Expr::Dereference;
             at = at->args[0].get()) {
            if (at->kind == Expr::Member) {
                extra.insert(extra.begin(), at->field_indices[0]);
            } else if (at->kind == Expr::Index) {
                indexed = true;
            }
            const auto& base = at->args[0]->type;
            if (base.reference() && base.element->contains_borrow()) {
                through = true;
                break;
            }
        }
        if (!through) {
            return;
        }
        constexpr const char* rule =
            "a borrow stored through a reference may carry only the loans that field already "
            "holds (same-loan store: `self.v = self.v.slice(i, j)`; move an exclusive view out "
            "first)";
        if (indexed) {
            source.fail("E0204", rule, span);
        }
        const LoanSet stored = value.references.check();
        for (const auto& target : targets) {
            // The reference the place was reached through: the permit whose loan path the
            // target extends by exactly `extra`.
            if (target.path.fields.size() < extra.size()) {
                source.fail("E0204", rule, span);
            }
            const Projection base(target.path.fields.begin(),
                                  target.path.fields.end() -
                                      static_cast<std::ptrdiff_t>(extra.size()));
            std::optional<std::vector<Reference>> carried;
            for (const int id : target.permits) {
                const auto& loan = loans.at(static_cast<size_t>(id));
                if (loan.path.root != target.path.root || loan.path.fields != base) {
                    continue;
                }
                if (auto found = borrowed_carried.find(id); found != borrowed_carried.end()) {
                    carried.emplace();
                    for (auto inner : found->second) {
                        if (within(inner.at, extra)) {
                            inner.at.erase(inner.at.begin(),
                                           inner.at.begin() +
                                               static_cast<std::ptrdiff_t>(extra.size()));
                            carried->push_back(std::move(inner));
                        }
                    }
                } else if (loan.path.root.is_parameter()) {
                    carried = carried_references(state, loan.path, extra, place.type);
                }
                break;
            }
            // R4-5 (D1025): a container store's own by-value sources may go anywhere in `*self`.
            const auto parameter = direct_parameter(target.path);
            const auto relaxed = [&](const Reference& reference) {
                return parameter && relaxed_store(*parameter, reference.loan);
            };
            if (!carried && std::all_of(stored.begin(), stored.end(), relaxed)) {
                continue;
            }
            if (!carried) {
                source.fail("E0204", rule, span);
            }
            for (const auto& reference : stored) {
                const bool held =
                    relaxed(reference) ||
                    std::any_of(carried->begin(), carried->end(), [&](const Reference& inner) {
                        return inner.at == reference.at &&
                               (inner.loan == reference.loan ||
                                returned_below(reference.loan, inner.loan));
                    });
                if (!held) {
                    source.fail("E0204", rule, span);
                }
            }
        }
    }
    // SA.12 (D-C314, was D775 for `memory::replace` only): a call whose callee may store a `T`
    // into `*dest` (`dest: &mut T`, a signature StorePlan) is the store `*dest = value` at the
    // caller (bodies of the shape move bitwise, unseen by the checker). `*dest` a caller local
    // place: store_into_local. Otherwise the caller keeps its view of what `*dest` carries, so
    // as in same_loan_store (D758) every stored loan must be one `*dest` already holds at the
    // same position (or a split of it, returned_below); a `T from dest` result (the old value)
    // takes those held loans (a carried path, see field_references), so it never outlives what
    // `*dest` borrowed.
    void same_loan_call_store(const Expr& e, const Reference& target, const Type& referent,
                              const LoanSet& stored, Span span, const State& state) const {
        if (!region_checks || stored.empty()) {
            return;
        }
        constexpr const char* rule =
            "a call that may store into `*dest` (a `&mut T` parameter) may store only the loans "
            "`*dest` already holds (same-loan store); pass a local's `&mut` (or assign it "
            "directly) to give it new loans";
        const auto& loan = loans.at(static_cast<size_t>(target.loan));
        std::optional<std::vector<Reference>> carried;
        if (auto found = borrowed_carried.find(target.loan); found != borrowed_carried.end()) {
            carried = found->second;
        } else if (loan.path.root.is_parameter()) {
            carried = carried_references(state, loan.path, {}, referent);
        }
        if (!carried) {
            source.fail("E0204", rule, e.span);
        }
        for (const auto& reference : stored) {
            const bool held =
                std::any_of(carried->begin(), carried->end(), [&](const Reference& inner) {
                    return inner.at == reference.at && (inner.loan == reference.loan ||
                                                        returned_below(reference.loan, inner.loan));
                });
            if (!held) {
                source.fail("E0204", rule, span);
            }
        }
    }
    // SA.12 (D-C314 rule 2): `*dest` is the caller local place `path`: it takes the stored
    // loans beside its own (weak update: the callee may also not store), and its variant facts
    // at and below the place become unknown, as an assignment of an unknown value there would.
    void store_into_local(const Path& path, const LoanSet& stored, State& state) {
        auto* local = local_at(state, path);
        for (auto reference : stored) {
            reference.at.insert(reference.at.begin(), path.fields.begin(), path.fields.end());
            local->value.references.add(reference);
        }
        std::erase_if(local->value.tags,
                      [&](const auto& fact) { return within(fact.first, path.fields); });
        refresh_presence(local->value, local->type);
        if (!local->value.references.empty()) {
            state.add_borrower(path.root.symbol());
            state.touch(path.root.symbol());
            note_holder(local->value.references, path.root.symbol(), NoteSite::field);
        }
    }
    // SA.12 (D-C314 rule 1): the loans source argument `kind` may deliver as a `T`: by value
    // its own; `&T` / `&mut T` its referent's carried loans (E0902 when unknown, as for a
    // `from p.field` result). Other shapes: every loan it carries (refused by the caller).
    LoanSet store_source_loans(const Expr& arg, StoreInto::Kind kind, const Value& argument,
                               const State& state) const {
        if (kind != StoreInto::Referent) {
            return argument.references.check();
        }
        LoanSet result;
        for (const auto& reference : argument.references.def()) {
            const auto& loan = loans.at(static_cast<size_t>(reference.loan));
            std::optional<std::vector<Reference>> carried;
            if (auto found = borrowed_carried.find(reference.loan);
                found != borrowed_carried.end()) {
                carried = found->second;
            } else if (loan.path.root.is_parameter()) {
                carried = carried_references(state, loan.path, {}, *arg.type.element);
            }
            if (!carried) {
                source.fail("E0902",
                            "the loans this argument's referent carries could not be "
                            "identified",
                            arg.span);
            }
            for (const auto& inner : *carried) {
                result.insert(inner);
            }
        }
        return result;
    }
    // R4-5 (D1025): the index of the parameter whose referent `path` names directly (no reference
    // field, owner or call-origin step on the way), if any.
    std::optional<size_t> direct_parameter(const Path& path) const {
        if (!path.root.is_parameter()) {
            return std::nullopt;
        }
        for (const size_t field : path.fields) {
            if (field == carried_loans || field == owner_deref || returned_origin(field) ||
                detached_field(field)) {
                return std::nullopt;
            }
        }
        const auto found = parameter_roots.find(path.root);
        if (found == parameter_roots.end()) {
            return std::nullopt;
        }
        return found->second;
    }
    // R4-5 (D1025, the D-C316 callee relaxation for container stores): this function's own
    // signature makes `dest` a `whole` store target of by-value `T` sources, so its callers
    // account for every loan such a source carries (D1023 placement). Storing one of those
    // anywhere into `*dest` needs no check here. Only the parameter's own entry loans count:
    // a reborrow or split of one leaves the source usable here, an alias of what is stored.
    bool relaxed_store(size_t dest, int loan) const {
        if (!function.store_into) {
            return false;
        }
        for (const auto& entry : *function.store_into) {
            if (!entry.whole || entry.dest != dest) {
                continue;
            }
            for (const auto& from : entry.sources) {
                if (from.kind != StoreInto::Value) {
                    continue;
                }
                for (const auto& [id, index] : value_loan_parameter) {
                    if (index == from.index && id == loan) {
                        return true;
                    }
                }
            }
        }
        return false;
    }
    // R4-5 (D1018, D1023-D1025): a `whole` store plan entry (`ArenaList.push`, a container store).
    // A local dest takes the loans at its root (opaque list) or at each of its referent's
    // borrow positions (any field may hold them). A dest that is this function's own parameter
    // takes the loans its signature covers (relaxed_store) and, for the opaque list, loans the
    // list already holds at any position; other loans follow the same-loan store (E0204).
    void whole_store_call(const Expr& e, const StoreInto& entry, const Type& referent,
                          const LoanSet& loans_in, const LoanSet& targets, State& state) {
        const Span span = e.args[entry.sources[0].index]->span;
        LoanSet placed;
        if (entry.opaque) {
            for (auto reference : loans_in) {
                reference.at.clear();
                placed.insert(reference);
            }
        } else {
            std::vector<std::pair<Projection, Type::Form>> leaves;
            borrow_paths(referent, {}, leaves);
            for (const auto& [at, kind] : leaves) {
                for (auto reference : loans_in) {
                    reference.at = at;
                    placed.insert(reference);
                }
            }
        }
        for (const auto& target : targets) {
            const auto& loan = loans.at(static_cast<size_t>(target.loan));
            if (loan.path.root.is_local() && loan.path.fields.empty() &&
                borrowed_carried.contains(target.loan) && local_find(state, loan.path)) {
                const Path path = loan.path;
                store_into_local(path, placed, state);
                continue;
            }
            if (!region_checks) {
                continue;
            }
            const auto parameter = direct_parameter(loan.path);
            LoanSet rest;
            for (const auto& reference : loans_in) {
                if (!parameter || !relaxed_store(*parameter, reference.loan)) {
                    rest.insert(reference);
                }
            }
            if (rest.empty()) {
                continue;
            }
            if (parameter && !entry.opaque) {
                same_loan_call_store(e, target, referent, rest, span, state);
                continue;
            }
            if (parameter) {
                const auto carried = carried_references(state, loan.path, {}, referent);
                const bool held =
                    carried && std::all_of(rest.begin(), rest.end(), [&](const Reference& r) {
                        return std::any_of(
                            carried->begin(), carried->end(), [&](const Reference& inner) {
                                return inner.loan == r.loan || returned_below(r.loan, inner.loan);
                            });
                    });
                if (held) {
                    continue;
                }
            }
            source.fail("E0204",
                        entry.opaque
                            ? "`ArenaList.push` of a borrowed value needs the list itself as a "
                              "local (`list.push(v)` on a `var list`), or `self` of a function "
                              "whose signature may store a by-value `<ref T>` parameter into it "
                              "(`fn G.pass<ref F>(self: &mut G, f: F)`); a list behind another "
                              "reference or inside another value cannot take new loans"
                            : "this call may store a borrowed value anywhere into a `&mut` "
                              "argument; pass a whole local's `&mut`, or `self` of a function "
                              "whose signature may store the same by-value `<ref T>` parameter",
                        span);
        }
    }
    // SA.12 (D-C314 rules 2-3, D-C315): run a call's store plan once its arguments are
    // evaluated. `stored[i]` / `dests[i]` = argument i's source loans / references. Returns the
    // loans stored into the `T from d` result's dest (what `*d` may hold after the call).
    LoanSet store_call(const Expr& e, const std::vector<LoanSet>& stored,
                       const std::vector<LoanSet>& dests, State& state) {
        LoanSet result_stored;
        for (const auto& entry : *e.store_into) {
            const Type& referent = *e.args[entry.dest]->type.element;
            if (!referent.contains_borrow()) {
                continue;
            }
            LoanSet loans_in;
            for (const auto& source_entry : entry.sources) {
                const auto& from = stored[source_entry.index];
                if (source_entry.kind == StoreInto::Other && !from.empty() && region_checks) {
                    source.fail("E0204",
                                "this call may store a borrow from an argument whose type only "
                                "mentions `T` into a `&mut` parameter; only `T`, `&T` and `&mut "
                                "T` arguments are tracked (pass the value itself)",
                                e.args[source_entry.index]->span);
                }
                loans_in.merge(from);
            }
            if (loans_in.empty()) {
                continue;
            }
            if (entry.whole) {
                whole_store_call(e, entry, referent, loans_in, dests[entry.dest], state);
                continue;
            }
            if (e.store_result && e.borrow_source && entry.exact &&
                entry.dest == *e.borrow_source) {
                result_stored.merge(loans_in);
            }
            for (const auto& target : dests[entry.dest]) {
                const auto& loan = loans.at(static_cast<size_t>(target.loan));
                if (loan.path.root.is_local() && borrowed_carried.contains(target.loan) &&
                    local_find(state, loan.path)) {
                    const Path path = loan.path;
                    store_into_local(path, loans_in, state);
                } else {
                    same_loan_call_store(e, target, referent, loans_in,
                                         e.args[entry.sources[0].index]->span, state);
                }
            }
        }
        return result_stored;
    }
    // DF.3c slice 3 (K16a): `loan` was taken by `from` calls directly on `held` itself (each
    // link a call result whose one input loan is the previous link, ending at `held`, e.g.
    // `split_first_mut(move self.rest).rest` on the moved-out view): a subplace of what the
    // field already holds, so the caller's view of the referent's loans does not grow. Not a
    // fresh-loan origin (an exclusive place of its own), not a call on a reborrow of the field
    // (`split_at_mut(self.rest[0..n], 1)`: its input is the reborrow's loan, not `held`).
    bool returned_below(int loan, int held) const {
        const auto& base = loans.at(static_cast<size_t>(held)).path;
        for (size_t step = 0; step < loans.size(); ++step) {
            const auto found = returned_input_of.find(loan);
            if (found == returned_input_of.end() || found->second < 0) {
                return false;
            }
            const auto& path = loans.at(static_cast<size_t>(loan)).path;
            const auto& prev_loan = loans.at(static_cast<size_t>(found->second));
            const size_t origin_idx = prev_loan.path.fields.size() + (prev_loan.anchor ? 1 : 0);
            if (path.root != base.root || path.fields.size() <= base.fields.size() ||
                path.fields.size() <= origin_idx || !prefix_of(base.fields, path.fields) ||
                !returned_origin(path.fields[origin_idx])) {
                return false;
            }
            loan = found->second;
            if (loan == held) {
                return true;
            }
        }
        return false;
    }
    LoanSet field_references(const Expr& e, const LoanSet& input, const State& state) const {
        const Type* type = &e.args[*e.borrow_source]->type;
        const bool through = type->reference();
        if (through) {
            type = type->element.get();
        }
        for (const size_t field : e.borrow_field) {
            type = &program.structures->at(type->name)->fields[field].type;
        }
        LoanSet result;
        for (const auto& reference : input) {
            if (!through) {
                if (within(reference.at, e.borrow_field)) {
                    result.insert(reference);
                }
                continue;
            }
            const auto& loan = loans.at(static_cast<size_t>(reference.loan));
            std::optional<std::vector<Reference>> carried;
            if (auto found = borrowed_carried.find(reference.loan);
                found != borrowed_carried.end()) {
                carried.emplace();
                for (auto inner : found->second) {
                    if (within(inner.at, e.borrow_field)) {
                        inner.at.erase(inner.at.begin(),
                                       inner.at.begin() +
                                           static_cast<std::ptrdiff_t>(e.borrow_field.size()));
                        carried->push_back(std::move(inner));
                    }
                }
            } else if (loan.path.root.is_parameter()) {
                carried = carried_references(state, loan.path, e.borrow_field, *type);
            }
            if (!carried) {
                source.fail("E0902",
                            "the loans this ref struct field carries could not be "
                            "identified",
                            e.span);
            }
            for (const auto& inner : *carried) {
                result.insert(inner);
            }
        }
        return result;
    }
    Value projection(const Value& value, const Projection& prefix, const Type& type) const {
        auto result = unknown(type);
        result.results = project_results(value.results, prefix);
        result.moves = value.moves;
        for (auto reference : value.references.def()) {
            if (within(reference.at, prefix)) {
                reference.at.erase(reference.at.begin(),
                                   reference.at.begin() +
                                       static_cast<std::ptrdiff_t>(prefix.size()));
                result.references.add(reference);
            }
        }
        for (const auto& [path, tags] : value.tags) {
            if (within(path, prefix)) {
                set_tags(result,
                         Projection(path.begin() + static_cast<std::ptrdiff_t>(prefix.size()),
                                    path.end()),
                         tags);
            }
        }
        refresh_presence(result, type);
        return result;
    }
    void borrow_paths(const Type& type, Projection prefix,
                      std::vector<std::pair<Projection, Type::Form>>& paths) const {
        if (!type.contains_borrow()) {
            return;
        }
        if (type.reference()) {
            paths.emplace_back(std::move(prefix), type.form);
        } else if (type.form == Type::Array) {
            // PF1.b (D1036): the array level is transparent: every element's loans sit at the
            // element's own positions (the container region = the join of its elements').
            borrow_paths(*type.element, std::move(prefix), paths);
        } else if (type.borrow_parameter()) {
            // DF.3a (D122): a `ref T` value's loans are opaque: one loan at its own path,
            // exclusive unless `T: Copy` (only shared borrows copy).
            paths.emplace_back(std::move(prefix), type.traits->mutable_borrows
                                                      ? Type::MutableReference
                                                      : Type::SharedReference);
        } else if (type.form == Type::Optional) {
            prefix.push_back(optional_payload);
            borrow_paths(*type.element, std::move(prefix), paths);
        } else if (type.form == Type::Result) {
            auto success = prefix;
            success.insert(success.end(), {0, 0});
            borrow_paths(*type.element, std::move(success), paths);
            prefix.insert(prefix.end(), {1, 0});
            borrow_paths(*type.error, std::move(prefix), paths);
        } else if (type.ref_struct() && type.traits->enumeration) {
            // R4-13 (D948): a ref enum carries each payload field's loans at {variant, field}.
            const auto& variants = program.enumerations->at(type.name)->variants;
            for (size_t v = 0; v < variants.size(); ++v) {
                for (size_t f = 0; f < variants[v].fields.size(); ++f) {
                    auto field = prefix;
                    field.insert(field.end(), {v, f});
                    borrow_paths(variants[v].fields[f].type, std::move(field), paths);
                }
            }
        } else if (type.ref_struct()) {
            // R4b b6: a ref struct carries each borrowed field's loans at that field's path.
            const auto& fields = program.structures->at(type.name)->fields;
            for (size_t f = 0; f < fields.size(); ++f) {
                auto field = prefix;
                field.push_back(f);
                borrow_paths(fields[f].type, std::move(field), paths);
            }
        } else {
            throw std::logic_error(
                "internal error: unsupported borrowed aggregate reached analysis");
        }
    }
    const Type& reference_type(const Type& type, const Projection& path) const {
        const Type* current = &type;
        for (size_t i = 0; i < path.size();) {
            if (current->form == Type::Array) {
                current = current->element.get(); // PF1.b (D1036): no position of its own
                continue;
            }
            if (current->reference() && path[i] == carried_loans) {
                // D1031: a loan the referent carries; at most the pointer's own capability
                // reaches it (conservative for an exclusive pointer).
                return *current;
            }
            if (current->form == Type::Optional && path[i] == optional_payload) {
                current = current->element.get();
                ++i;
            } else if (current->form == Type::Result && i + 1 < path.size() && path[i + 1] == 0) {
                current = path[i] == 0 ? current->element.get() : current->error.get();
                i += 2;
            } else if (current->ref_struct() && current->traits->enumeration &&
                       i + 1 < path.size()) {
                // R4-13: a ref enum payload field at {variant, field}.
                const auto& variants = program.enumerations->at(current->name)->variants;
                if (path[i] >= variants.size() || path[i + 1] >= variants[path[i]].fields.size()) {
                    throw std::logic_error(
                        "internal error: invalid carried-reference type projection");
                }
                current = &variants[path[i]].fields[path[i + 1]].type;
                i += 2;
            } else if (current->ref_struct() && !current->borrow_parameter() &&
                       !current->traits->enumeration &&
                       path[i] < program.structures->at(current->name)->fields.size()) {
                current = &program.structures->at(current->name)->fields[path[i]].type;
                ++i;
            } else {
                throw std::logic_error("internal error: invalid carried-reference type projection");
            }
        }
        while (current->form == Type::Array) {
            current = current->element.get();
        }
        // DF.3a: a `ref T` value's opaque loan ends at the parameter type (no referent).
        if (!current->reference() && !current->borrow_parameter()) {
            throw std::logic_error(
                "internal error: carried-reference projection is not a reference");
        }
        return *current;
    }
    void embed(Value& into, const Projection& prefix, const Value& payload) const {
        replace_results(into.results, prefix, payload.results);
        for (auto reference : payload.references.def()) {
            reference.at.insert(reference.at.begin(), prefix.begin(), prefix.end());
            into.references.add(reference);
        }
        std::erase_if(into.tags, [&](const auto& fact) { return within(fact.first, prefix); });
        for (const auto& [path, tags] : payload.tags) {
            auto combined = prefix;
            combined.insert(combined.end(), path.begin(), path.end());
            set_tags(into, combined, tags);
        }
    }
    // F4 review: an autoref `&mut p` receiver may be two-phase (D1123) when later arguments
    // follow and the call has none of the shapes the reservation does not model. Autoref only
    // (the checker gives it its operand's span): an explicit `f(&mut x, x)` stays one phase.
    static bool autoref_two_phase(const Expr& call, const Expr& arg, bool capture) {
        const Span& operand = arg.args[0]->span;
        return arg.span.start == operand.start && arg.span.end == operand.end &&
               call.args.size() > 1 && !call.operands_first && !capture && !call.store_into &&
               !call.scoped_spawn && arg.type.element && !arg.type.element->contains_borrow() &&
               !arg.type.element->contains_result();
    }
    // The local a call's returned borrow comes from (`f(&x)`, `x.m()`, `f(x.field)`), when
    // that local carries borrows or is borrowed; null for temporaries, globals, raw pointers.
    static const Expr* borrow_source_local(const Expr& call) {
        if (!call.borrow_source || *call.borrow_source >= call.args.size() ||
            !call.args[*call.borrow_source]) {
            return nullptr;
        }
        const Expr* root = call.args[*call.borrow_source].get();
        bool borrowed = false; // `&x` of a local: a loan, whatever x's type
        while ((root->kind == Expr::Borrow || root->kind == Expr::Member ||
                root->kind == Expr::Index || root->kind == Expr::Subslice ||
                root->kind == Expr::Dereference || root->kind == Expr::Move) &&
               !root->args.empty() && root->args[0]) {
            if (root->kind == Expr::Dereference && root->args[0]->type.pointer()) {
                return nullptr; // `&*p` of a raw pointer: no loan to lose
            }
            borrowed = borrowed || root->kind == Expr::Borrow || root->kind == Expr::Subslice;
            root = root->args[0].get();
        }
        if (root->kind != Expr::Name || !root->link_name.empty() || root->symbol < 0 ||
            !(borrowed || root->type.contains_borrow())) {
            return nullptr;
        }
        return root;
    }
    // `missing` (F4 review): the kinds of reference with no loan (missing_mut / missing_shared),
    // so a caller sees a possible tag dropped for a lost loan (its branch would go unchecked).
    static constexpr unsigned missing_mut = 1, missing_shared = 2;
    bool available(const Type& type, Value& value, Projection prefix = {},
                   unsigned* missing = nullptr) const {
        if (!type.contains_borrow()) {
            return true;
        }
        if (type.form == Type::Array) {
            // PF1.b: transparent
            return available(*type.element, value, std::move(prefix), missing);
        }
        if (type.reference() || type.borrow_parameter()) {
            // DF.3a: a `ref T` value's one opaque loan sits at its own path, like a reference.
            const LoanSet refs = value.references.def();
            const bool found =
                std::any_of(refs.begin(), refs.end(),
                            [&](const Reference& reference) { return reference.at == prefix; });
            if (!found && missing) {
                *missing |= type.form == Type::MutableReference ? missing_mut : missing_shared;
            }
            return found;
        }
        if (type.form == Type::Optional) {
            Facts<size_t> possible;
            if (may_tag(value, prefix, 0)) {
                possible.insert(0);
            }
            auto payload = prefix;
            payload.push_back(optional_payload);
            if (may_tag(value, prefix, 1) &&
                available(*type.element, value, std::move(payload), missing)) {
                possible.insert(1);
            }
            const bool exists = !possible.empty();
            set_tags(value, prefix, std::move(possible));
            return exists;
        }
        if (type.form == Type::Result) {
            Facts<size_t> possible;
            for (size_t variant = 0; variant < 2; ++variant) {
                auto payload = prefix;
                payload.insert(payload.end(), {variant, 0});
                if (may_tag(value, prefix, variant) &&
                    available(variant == 0 ? *type.element : *type.error, value, std::move(payload),
                              missing)) {
                    possible.insert(variant);
                }
            }
            const bool exists = !possible.empty();
            set_tags(value, prefix, std::move(possible));
            return exists;
        }
        if (type.ref_struct() && type.traits->enumeration) {
            // R4-13: a ref enum exists as each variant whose borrowed payload fields all can
            // (the variant facts narrow as for a Result).
            const auto& variants = program.enumerations->at(type.name)->variants;
            Facts<size_t> possible;
            for (size_t v = 0; v < variants.size(); ++v) {
                if (!may_tag(value, prefix, v)) {
                    continue;
                }
                bool exists = true;
                for (size_t f = 0; f < variants[v].fields.size(); ++f) {
                    auto field = prefix;
                    field.insert(field.end(), {v, f});
                    exists =
                        available(variants[v].fields[f].type, value, std::move(field), missing) &&
                        exists;
                }
                if (exists) {
                    possible.insert(v);
                }
            }
            const bool exists = !possible.empty();
            set_tags(value, prefix, std::move(possible));
            return exists;
        }
        if (type.ref_struct()) {
            // R4b b6: a ref struct exists only when every borrowed field can.
            const auto& fields = program.structures->at(type.name)->fields;
            bool exists = true;
            for (size_t f = 0; f < fields.size(); ++f) {
                auto field = prefix;
                field.push_back(f);
                exists = available(fields[f].type, value, std::move(field), missing) && exists;
            }
            return exists;
        }
        throw std::logic_error("internal error: unsupported borrowed-value availability");
    }
    void filter_results(Value& value) const {
        for (const auto& [prefix, tags] : value.tags) {
            (void)tags;
            expand_toward(value.results, prefix, true);
        }
        Facts<Projection> kept;
        for (const auto& path : value.results) {
            bool active = true;
            for (const auto& [prefix, tags] : value.tags) {
                if (within(path, prefix) && path.size() > prefix.size()) {
                    auto tag = path[prefix.size()] == optional_payload ? 1 : path[prefix.size()];
                    if (!tags.contains(tag)) {
                        active = false;
                        break;
                    }
                }
            }
            if (active) {
                kept.insert(path);
            }
        }
        value.results = std::move(kept);
    }
    // R4-14 (D949): a root at one of the further `from a, b` inputs.
    bool more_source_root(const Root& root) const {
        if (!function.borrow_sources_more) {
            return false;
        }
        return std::any_of(
            function.borrow_sources_more->begin(), function.borrow_sources_more->end(),
            [&](size_t i) { return root == Root::parameter(function.parameters[i].symbol); });
    }
    void verify_return(const Value& value, Span span) {
        // R5.6a (D838): a sealed fresh-loan body is audited std code; its result is a new
        // allocation, not a place of its input.
        // R4-5 slice 3c (D1034): so is `ArenaList.get` (an element of the list's arena block).
        if (!region_checks || function.fresh_loan || function.carried_view) {
            return;
        }
        if (!function.borrow_source) {
            // D776: a borrowed result with no borrowed input (`fn help(): StringView`, the
            // checker's static_text_result) may only carry static-text loans.
            for (const auto& reference : value.references.check()) {
                if (!static_text_root(loans.at(static_cast<size_t>(reference.loan)).path.root)) {
                    source.fail("E0204",
                                "a returned borrow with no borrowed input may only hold static "
                                "text; add a borrowed input",
                                span);
                }
            }
            return;
        }
        // sp6f2: sparse -> the escape summary's `foreign` flag decides; a hit replays the scan.
        // R4b b7: a `from p.field` source checks every loan's path (no summary fast path).
        const bool sparse = h_side() && function.borrow_field.empty();
        if (sparse && !escape_of(value.references).foreign) {
            return;
        }
        const auto& parameter = function.parameters[*function.borrow_source];
        const auto origin = Root::parameter(parameter.symbol);
        Projection field;
        std::string name = parameter.name;
        if (!function.borrow_field.empty()) {
            if (parameter.type.reference()) {
                field.push_back(carried_loans);
            }
            field.insert(field.end(), function.borrow_field.begin(), function.borrow_field.end());
            for (const auto& part : function.borrow_from_fields) {
                name += '.' + part;
            }
        }
        // R4-14 (D949): with `from a, b`, a loan rooted at any listed input is fine.
        if (function.borrow_sources_more) {
            for (const size_t i : *function.borrow_sources_more) {
                name += "', '";
                name += function.parameters[i].name;
            }
        }
        for (const auto& reference : value.references.check()) {
            const auto& loan = loans.at(static_cast<size_t>(reference.loan));
            const Root root = loan.path.root;
            if ((root != origin || !within(loan.path.fields, field)) && !static_text_root(root) &&
                !more_source_root(root)) {
                source.fail("E0204", "returned reference must borrow from input '" + name + "'",
                            span);
            }
        }
        if (!function.borrow_field.empty() && parameter.type.reference()) {
            verify_split_return(value, parameter, name, span);
        }
        if (sparse) {
            throw std::logic_error("internal error: the replay of a return check raised nothing");
        }
    }
    // DF.3c slice 4 (K16b / K16d, D124): a `from p.field` result through a reference on an
    // exclusive-kind loan the field carries is a split item at every caller (disjoint per call,
    // see split_origin), so it must be unreachable from `*p` after the return: the carried
    // loan itself (the view moved out) or a call result chained on it (`split_first_mut(move
    // self.rest).first`, returned_below). A borrow of the field (`&mut self.rest[0]`, a shared
    // `&self.rest[0]` from `&ItemsMut`, a split of a reborrow) stays reachable: E0204.
    void verify_split_return(const Value& value, const Parameter& parameter,
                             const std::string& name, Span span) const {
        const auto found = carried_parameters.find(parameter.symbol);
        if (found == carried_parameters.end()) {
            return;
        }
        std::vector<int> exclusive;
        for (const auto& carried : found->second) {
            if (within(carried.at, function.borrow_field) &&
                reference_type(*parameter.type.element, carried.at).form ==
                    Type::MutableReference) {
                exclusive.push_back(carried.loan);
            }
        }
        for (const auto& reference : value.references.check()) {
            const auto& path = loans.at(static_cast<size_t>(reference.loan)).path;
            for (const int held : exclusive) {
                const auto& base = loans.at(static_cast<size_t>(held)).path;
                if (path.root != base.root || !within(path.fields, base.fields) ||
                    reference.loan == held || returned_below(reference.loan, held)) {
                    continue;
                }
                std::string message = "a result returned from '";
                message += name;
                message += "' reaches an exclusive loan the field still holds, so the next call "
                           "could return it again; move the view out and split it "
                           "(`slice::split_first_mut(move self.rest)`), restore the rest, and "
                           "return the split part";
                source.fail("E0204", message, span);
            }
        }
    }
    bool match_arm_possible(const Expr& e, const MatchArm& arm, const Value& value,
                            bool has_struct_pattern) const {
        if (arm.is_struct_pattern || has_struct_pattern) {
            return true;
        }
        auto tags = tags_at(value, {});
        if (!tags) {
            return true;
        }
        if (!arm.wildcard) {
            return tags->contains(arm.variant_index);
        }
        // Linear in arms + tags (enums have no variant cap, so no arms x tags scan).
        std::unordered_set<size_t> named;
        for (const auto& candidate : e.arms) {
            if (!candidate->wildcard && !candidate->guard && candidate->field_tests.empty()) {
                named.insert(candidate->variant_index);
            }
        }
        return std::any_of(tags->begin(), tags->end(),
                           [&](size_t variant) { return !named.contains(variant); });
    }
    // The local a place's root names, for writing: Locals::at copies the shared trie path.
    static Local* local_at(State& state, const Path& path) {
        if (!path.root.is_local()) {
            return nullptr;
        }
        const int id = path.root.symbol();
        return state.has_local(id) ? &state.local_mut(id) : nullptr;
    }
    // Read-only: a lookup, no copy of shared nodes (reads must not unshare the CoW state).
    static const Local* local_find(const State& state, const Path& path) {
        if (!path.root.is_local()) {
            return nullptr;
        }
        return state.local(path.root.symbol());
    }
    // DF.3c slice 3 (K16a): the moved fields a place is checked against. A local's own fields;
    // a `&mut` parameter's referent (root parameter) keeps its holes, the fields moved out
    // through it, in the parameter local's list (a reference has no fields of its own, so the
    // reference local itself is never checked against them).
    static const Local* moved_owner(const State& state, const Path& path) {
        if (!path.root.is_local() && !path.root.is_parameter()) {
            return nullptr;
        }
        const auto* local = state.local(path.root.symbol());
        if (!local || path.root.is_local() == local->type.reference()) {
            return nullptr;
        }
        return local;
    }
    // A copy or move out of `e` takes the obligations below it along. Only locals hold
    // obligations: a referent reached through a reference parameter is the caller's (D148).
    void consume(const std::vector<Access>& accessed, State& state) {
        for (const auto& place : accessed) {
            if (local_find(state, place.path)) {
                replace_results(local_at(state, place.path)->pending_results, place.path.fields,
                                {});
            }
        }
    }
    // The part of a loan path that names storage of the local: a returned-borrow origin
    // stands for some subplace of what precedes it, so obligations widen to that prefix.
    static Projection obligation_prefix(const Projection& fields) {
        auto origin = std::find_if(fields.begin(), fields.end(), returned_origin);
        return Projection(fields.begin(), origin);
    }
    // `match` through a reference handles the result it designates (D148): the position at the
    // referent leaves the owner's pending set; results nested in its payloads stay there.
    void discharge(const Value& scrutinee, State& state, Span span) {
        const LoanSet scrutinee_refs = scrutinee.references.def();
        for (const auto& reference : scrutinee_refs) {
            const auto& path = loans.at(static_cast<size_t>(reference.loan)).path;
            if (!local_find(state, path)) {
                continue; // a reference parameter's referent: the caller keeps its obligation
            }
            if (scrutinee_refs.size() != 1 || obligation_prefix(path.fields) != path.fields) {
                source.fail("E0902", unidentified_referent, span);
            }
            auto& pending = local_at(state, path)->pending_results;
            expand_toward(pending, path.fields, true);
            pending.erase_if([&](const Projection& at) { return at == path.fields; });
        }
    }
    // The one local place a borrowed scrutinee designates, when its owner holds obligations.
    std::optional<Path> borrowed_referent(const Expr& e, const Value& scrutinee,
                                          const State& state) const {
        if (!e.args[0]->type.reference() || scrutinee.references.def().size() != 1) {
            return {};
        }
        const auto& path =
            loans.at(static_cast<size_t>(scrutinee.references.def().begin()->loan)).path;
        const auto* local = local_find(state, path);
        if (!local || local->pending_results.empty() ||
            obligation_prefix(path.fields) != path.fields) {
            return {};
        }
        return path;
    }
    // In an arm of a borrowed match the referent holds the arm's variant: obligations under the
    // other variants' payloads do not exist there (D148). A later write re-adds what it stores.
    void narrow(const Expr& e, const MatchArm& arm, const Path& path, State& state) const {
        if (arm.is_struct_pattern || std::any_of(e.arms.begin(), e.arms.end(), [](const auto& a) {
                return a->is_struct_pattern;
            })) {
            return;
        }
        std::unordered_set<size_t> named; // the catch-all holds none of these
        for (const auto& candidate : e.arms) {
            if (arm.wildcard && !candidate->wildcard && !candidate->guard &&
                candidate->field_tests.empty()) {
                named.insert(candidate->variant_index);
            }
        }
        const size_t depth = path.fields.size();
        auto& pending = local_at(state, path)->pending_results;
        expand_toward(pending, path.fields, true);
        pending.erase_if([&](const Projection& at) {
            if (at.size() <= depth || !within(at, path.fields)) {
                return false;
            }
            return arm.wildcard ? named.contains(at[depth]) : at[depth] != arm.variant_index;
        });
    }
    // See docs/architecture/local-task-results.md. A constructor proves only
    // that the private output starts empty. Never erase obligations in the op
    // or in any other field, even if a future Task layout adds more storage.
    bool fresh_task(const Type& type, const Expr& init) const {
        if (!receiver_views || receiver_views->task_effect(init) != TaskEffect::Create ||
            !generic_results.may_store_result(type) || type.contains_linear() ||
            !program.is_lang_item(LangItem::Task, type)) {
            return false;
        }
        for (const auto& field : program.structures->at(type.name)->fields) {
            if (generic_results.may_store_result(field.type) &&
                (field.name != "output" || field.type.form != Type::Optional)) {
                return false;
            }
        }
        return true;
    }
    // Only the exact place `&mut local` (including method autoref) is tracked.
    static int borrowed_local(const Expr& arg) {
        if (arg.kind == Expr::Borrow && arg.type.form == Type::MutableReference &&
            arg.args.size() == 1 && arg.args[0]->kind == Expr::Name &&
            arg.args[0]->link_name.empty()) {
            return arg.args[0]->symbol;
        }
        return -1;
    }
    // run() ends all registrations on this executor. The pending result itself
    // stays live until take() transfers it to the caller.
    static void update_registrations(State& state, int executor, int next) {
        charge(1 + state.pending().size());
        for (const int id : state.pending()) {
            if (const auto* local = state.local(id); local && local->task_executor == executor) {
                state.local_mut(id).task_executor = next;
            }
        }
    }
    // A callee given `&mut` to result-bearing storage may store a new result there (D149): the
    // referent's obligations are pending again and its variant facts are unknown.
    void reinstate(const Path& path, const Type& referent, State& state) {
        // CX-688 anchors a raw reborrow to its pointer for loan conflicts.
        // Its pointee is separate storage. A callee can change that storage
        // without putting a result in the pointer or its enclosing local.
        if (!local_find(state, path) || std::ranges::any_of(path.fields, pointee_field)) {
            return;
        }
        auto* local = local_at(state, path);
        local->task_executor = Local::unknown_executor;
        auto prefix = obligation_prefix(path.fields);
        const Type* type = &referent;
        if (prefix.size() != path.fields.size()) {
            type = type_at(local->type, prefix, 0);
            if (!type) {
                prefix.clear();
                type = &local->type;
            }
        }
        auto fresh = unknown(*type);
        embed(local->value, prefix, fresh);
        refresh_presence(local->value, local->type);
        note_holder(local->value.references, path.root.symbol(),
                    NoteSite::reinstate); // a narrower region
        replace_results(local->pending_results, prefix, fresh.results);
        if (!local->pending_results.empty()) {
            state.add_pending(path.root.symbol());
        }
    }

    static Root local_root(int id) {
        return Root::local(id);
    }
    // A global's root: its link name interned to an index (one per name and body).
    std::unordered_map<std::string, int>& global_roots = tables.global_roots;
    std::vector<const std::string*>& global_names =
        tables.global_names; // index -> link name (keys of global_roots)
    Root global_root(const std::string& name) {
        charge(1);
        const auto [found, fresh] =
            global_roots.try_emplace(name, static_cast<int>(global_roots.size()));
        if (fresh) {
            global_names.push_back(&found->first);
        }
        return Root::global(found->second);
    }
    // D427: the static-text root (literal views' bytes) outlives the body, so a returned view
    // may borrow from it whatever the `from` input.
    bool static_text_root(Root root) const {
        if (root.is_local() || root.is_parameter()) {
            return false;
        }
        const auto index = static_cast<size_t>(root.symbol());
        return index < global_names.size() && *global_names[index] == static_text_name;
    }
    // Internal-error text: a global root keeps its link name (the pre-interning "global:name").
    std::string root_name(Root root) const {
        if (!root.is_local() && !root.is_parameter()) {
            const auto index = static_cast<size_t>(root.symbol());
            return "global:" + (index < global_names.size() ? *global_names[index]
                                                            : "#" + std::to_string(index));
        }
        return (root.is_local() ? "local:" : "parameter:") + std::to_string(root.symbol());
    }
    std::optional<size_t> whole_parameter(const Path& path, const Type& type) const {
        auto found = parameter_roots.find(path.root);
        if (found != parameter_roots.end() &&
            (path.fields.empty() || returned_origin(path.fields.front()))) {
            const Type* input = &function.parameters[found->second].type;
            while (input->form == Type::Optional) {
                input = input->element.get();
            }
            if (input->reference()) {
                return *input->element == type ? std::optional<size_t>{found->second}
                                               : std::optional<size_t>{};
            }
            std::vector<std::pair<Projection, Type::Form>> paths;
            borrow_paths(*input, {}, paths);
            for (const auto& [at, kind] : paths) {
                // A `ref T` path (DF.3a) has no referent type: it never names `type`.
                const auto& carried = reference_type(*input, at);
                if (kind == Type::MutableReference && carried.element && *carried.element == type) {
                    return found->second;
                }
            }
        }
        return {};
    }
    // Loan ids are `int` (a representation bound: one function cannot hold 2^31 borrow sites).
    // L1 slice 2: spans of `for` loop view / iterator bindings, for the E0202 note.
    std::vector<Span> for_heads;
    // HX1.2 (D1000): set while close() checks a destructor's use of the loans a value carries,
    // for the E0202 note.
    bool drop_use_note = false;
    int next_loan(Span span) const {
        if (loans.size() >= static_cast<size_t>(INT32_MAX)) {
            source.fail("E0002", "a function exceeds 2^31 - 1 loans (32-bit loan ids)", span);
        }
        return static_cast<int>(loans.size());
    }
    // E0201 / E0203 on a moved whole local, with a "moved here" note at its move (R3d.5).
    [[noreturn]] void fail_local_moved(const Local& local, const std::string& message,
                                       Span span) const {
        Diagnostic diagnostic{local.status == Local::Moved ? "E0201" : "E0203", message, span,
                              source.locate(span)};
        if (local.move_site.span.end > 0) {
            diagnostic.related.push_back({source.locate(local.move_site.span), "moved here"});
        }
        source.fail(std::move(diagnostic));
    }
    void require_ready(const Local& local, Span span) {
        if (local.status != Local::Ready) {
            fail_local_moved(local, "noncopyable value was moved on an incoming control-flow path",
                             span);
        }
        const Type* type = &local.type;
        while (type->form == Type::Optional) {
            type = type->element.get();
        }
        if (type->reference() && local.value.terminal && local.value.references.empty()) {
            source.fail("E0902", "reference liveness could not be established", span);
        }
    }
    // One unit per reference kept (sp3: a value can carry a reference per loan in a chain).
    // D165 (sp6e4): the sparse engine keeps one Held per value carrying its RefSet handle, 1
    // unit (a chain's retains linear); the references are read where the live loans are.
    void retain(State& state, const Value& value) {
        SiteScope site_scope(Site::version);
        if (engine == Engine::sparse) {
            if (value.references.empty()) {
                return;
            }
            charge(1);
            Value kept;
            kept.references = value.references;
            kept.absences = value.absences;
            kept.tags = value.tags;
            kept.terminal = value.terminal;
            note_holder(kept.references, RefRegions::kHeld, NoteSite::retain);
            state.hold({Reference{}, true, std::move(kept)});
            return;
        }
        const LoanSet value_refs = value.references.def();
        charge(value_refs.size());
        for (const auto& reference : value_refs) {
            state.hold({reference, certain_reference(value, reference)});
        }
    }
    // The live loans: every permit of a reference held by a local (not `ignore_local`, not
    // moved), a deferred call's argument or the first `held_limit` statement temporaries; `certain`
    // = those held on every path. Holders come from the holder index (state.borrowers()), not a
    // walk of every local; each holder and reference visited is one unit, the unions are the
    // pool's.
    struct Live {
        IdSet all, certain;
    };
    Live active(const State& state, int ignore_local = -1,
                std::optional<size_t> held_limit = {}) const {
        Live result;
        auto add = [&](const Reference& reference, bool certain) {
            charge(1);
            result.all.merge(reference.permits);
            if (certain) {
                result.certain.merge(reference.permits);
            }
        };
        charge(1 + state.borrowers().size() + state.deferred().size());
        for (const int id : state.borrowers()) {
            const auto* local = state.local(id);
            if (!local || id == ignore_local || local->status == Local::Moved) {
                continue;
            }
            for (const auto& reference : local->value.references.check()) {
                add(reference,
                    local->status == Local::Ready && certain_reference(local->value, reference));
            }
        }
        if (close_check()) {
            // Test hook: the holder index must cover every local that holds a reference, but
            // for the sparse engine's stale references (not indexed, outside A; sp6d4 D186).
            state.for_each_local([&](int id, const Local& local) {
                if (!local.value.references.empty() && !state.borrowers().contains(id) &&
                    (engine != Engine::sparse || liveness->addressed(id))) {
                    throw std::logic_error(
                        "internal error: a reference holder is missing from the holder index");
                }
            });
        }
        for (const auto& action : state.deferred()) {
            for (const auto& value : action.arguments) {
                for (const auto& reference : value.references.check()) {
                    add(reference, action.certain && certain_reference(value, reference));
                }
            }
        }
        for (size_t i = 0;
             i < std::min(state.held().size(), held_limit.value_or(state.held().size())); ++i) {
            const auto& held = state.held()[i];
            if (!held.value) {
                add(held.reference, held.certain);
                continue;
            }
            // D165: certain only for a lone reference (certain_reference checks there is one)
            for (const auto& reference : held.value->references.check()) {
                add(reference, held.certain && certain_reference(*held.value, reference));
            }
        }
        return result;
    }
    // `site`: the borrow expression this access belongs to (null for a plain access). A loan
    // taken at that same site and still live is the previous loop iteration's: one id covers
    // every iteration's loan there, so a conflict with it has lost alias identity (E0902).
    // sp6f H side (D414): the sparse engine's phase-2 query. Region handles are memoized to their
    // permit union, so a holder costs 1 unit while its region is unchanged (not 1 per
    // reference). No `certain` set: wording is a message, computed by the replay (D165).
    bool h_side() const {
        return engine == Engine::sparse && ref_regions() != nullptr;
    }
    IdSet permits_of(const RefSet& refs) {
        SiteScope site_scope(Site::region);
        const RefRegions::Handle region = refs.region();
        if (!region) {
            return {};
        }
        IdSet result;
        auto found = permit_memo.find(region);
        if (found != permit_memo.end() && found->second.generation == region->generation) {
            charge(1);
            result = found->second.permits;
        } else {
            result = permit_fold(region);
            if (sparse_fault() == Fault::permit_fold) {
                result.insert(INT32_MAX); // no body reaches that loan id
            }
        }
        // CROSSCHECK (off the meter, like escape_of): hit or fold == the per-reference permit
        // scan of the materialized set (E9000 on a difference).
        if (sparse_crosscheck()) {
            MeterPause pause;
            IdSet scan;
            for (const auto& reference : refs.check()) {
                scan.merge(reference.permits);
            }
            if (scan != result) {
                throw std::logic_error(
                    "internal error: the permit fold differs from the per-reference scan");
            }
        }
        return result;
    }
    // D432: a miss folds the region DAG (one entry per region visited, each a charged
    // unit), so a region built on memoized ones costs its own edges, not its references.
    IdSet permit_fold(RefRegions::Handle region) {
        charge(1);
        return region_table.fold<IdSet>(
            region,
            [this](RefRegions::Handle at) -> const IdSet* {
                const auto memo = permit_memo.find(at);
                return memo != permit_memo.end() && memo->second.generation == at->generation
                           ? &memo->second.permits
                           : nullptr;
            },
            [this](RefRegions::Handle at, const IdSet& permits) {
                borrow_undo::note_fill(permit_memo, at);
                permit_memo[at] = {at->generation, permits};
            },
            [](const LoanSet& base) {
                IdSet permits;
                for (const auto& reference : base) {
                    charge(1);
                    permits.merge(reference.permits);
                }
                return permits;
            },
            [](IdSet& into, const IdSet& from) { into.merge(from); });
    }
    // D432: the escape summary join (OR / OR / OR / max): a region's = its parts'.
    static void join_escape(EscapeSummary& into, const EscapeSummary& from) {
        into.max_scope = std::max(into.max_scope, from.max_scope);
        into.temp_resource = into.temp_resource || from.temp_resource;
        into.temp_root = into.temp_root || from.temp_root;
        into.foreign = into.foreign || from.foreign;
    }
    // The escape summary of explicit references (one unit each): the per-reference scan.
    EscapeSummary escape_explicit(const LoanSet& refs) {
        SiteScope site_scope(Site::region);
        EscapeSummary summary;
        const std::optional<Root> origin =
            function.borrow_source ? std::optional<Root>(Root::parameter(
                                         function.parameters[*function.borrow_source].symbol))
                                   : std::nullopt;
        for (const auto& reference : refs) {
            charge(1);
            const auto& root = loans.at(static_cast<size_t>(reference.loan)).path.root;
            summary.foreign =
                summary.foreign ||
                (origin && root != *origin && !static_text_root(root) && !more_source_root(root));
            summary.temp_resource = summary.temp_resource || temporary_resources.contains(root);
            summary.temp_root = summary.temp_root || temporary_roots.contains(root);
            if (auto found = root_scopes.find(root); found != root_scopes.end()) {
                summary.max_scope = std::max(summary.max_scope, found->second);
            }
        }
        return summary;
    }
    // sp6f2: the frozen region summary (memoized per handle). CROSSCHECK: == the per-reference
    // scan of the materialized set (E9000 on a difference).
    EscapeSummary escape_of(const RefSet& refs) {
        SiteScope site_scope(Site::region);
        const RefRegions::Handle region = refs.region();
        if (!region) {
            return {};
        }
        EscapeSummary summary;
        auto found = escape_memo.find(region);
        if (found != escape_memo.end() && found->second.generation == region->generation &&
            found->second.scopes == scope_version) {
            charge(1);
            summary = found->second.summary;
        } else {
            // D432: fold the region DAG; every region visited gets its (generation,
            // scope_version) entry, so the next region built on it misses only its own edges.
            charge(1);
            summary = region_table.fold<EscapeSummary>(
                region,
                [this](RefRegions::Handle at) -> const EscapeSummary* {
                    const auto memo = escape_memo.find(at);
                    return memo != escape_memo.end() && memo->second.generation == at->generation &&
                                   memo->second.scopes == scope_version
                               ? &memo->second.summary
                               : nullptr;
                },
                [this](RefRegions::Handle at, const EscapeSummary& value) {
                    borrow_undo::note_fill(escape_memo, at);
                    escape_memo[at] = {at->generation, scope_version, value};
                },
                [this](const LoanSet& base) { return escape_explicit(base); }, join_escape);
        }
        if (sparse_crosscheck()) {
            MeterPause pause;
            if (summary != escape_explicit(refs.check())) {
                throw std::logic_error(
                    "internal error: the escape summary differs from the per-reference scan");
            }
        }
        return summary;
    }
    IdSet active_h(const State& state, int ignore_local = -1,
                   std::optional<size_t> held_limit = {}) {
        IdSet all;
        charge(1 + state.borrowers().size() + state.deferred().size());
        for (const int id : state.borrowers()) {
            const auto* local = state.local(id);
            if (!local || id == ignore_local || local->status == Local::Moved) {
                continue;
            }
            all.merge(permits_of(local->value.references));
        }
        if (close_check()) {
            state.for_each_local([&](int id, const Local& local) {
                if (!local.value.references.empty() && !state.borrowers().contains(id) &&
                    liveness->addressed(id)) {
                    throw std::logic_error(
                        "internal error: a reference holder is missing from the holder index");
                }
            });
        }
        for (const auto& action : state.deferred()) {
            for (const auto& value : action.arguments) {
                all.merge(permits_of(value.references));
            }
        }
        for (size_t i = 0;
             i < std::min(state.held().size(), held_limit.value_or(state.held().size())); ++i) {
            const auto& held = state.held()[i];
            if (!held.value) {
                charge(1);
                all.merge(held.reference.permits);
                continue;
            }
            all.merge(permits_of(held.value->references));
        }
        if (sparse_crosscheck() && [&] {
                MeterPause pause;
                return all != active(state, ignore_local, held_limit).all;
            }()) {
            throw std::logic_error(
                "internal error: the H query differs from the explicit live loans");
        }
        return all;
    }
    // sp6g C side (sp6 §6): which candidate loans are live, candidate-first. A reference's
    // permits are its own loan + the permits of the references it was taken through (`borrow`,
    // `Access::parents`), so the references that can permit loan L hold L or a descendant of L
    // in the direct-parent child graph (`loan_children`, BFS closure). From the base regions
    // holding those loans the walk goes up the `ups` edges to a holder's region (live borrowers
    // but ignore_local / moved, deferred arguments, held values under the limit) and checks it
    // exactly (a reference permitting L). A value-less held entry is checked directly.
    // sp6g2: charged (1 per candidate, loan of the closure, region visited; materialize its own).
    // sp6g2b: a region's holders come from the region -> holders index (`Region::holders`,
    // `note_holder` at each write giving a holder a region), checked against the state, so a
    // query no longer scans every borrower / deferred argument / held value.
    struct CHolders {
        int ignore_local = -1;
        size_t held_count = 0;
    };
    CHolders c_holders(const State& state, int ignore_local, std::optional<size_t> held_limit) {
        SiteScope site_scope(Site::region);
        CHolders holders{ignore_local,
                         std::min(state.held().size(), held_limit.value_or(state.held().size()))};
        if (sparse_crosscheck()) {
            MeterPause pause;
            check_holder_index(state, holders);
        }
        return holders;
    }
    // Whether a live holder holds `at` now: a listed local still indexed (borrowers), not
    // ignored / moved, with this handle; else a deferred argument or a held value under the
    // limit with it (that list scanned only for a region listed under its key, and only after
    // the locals: a retained value is listed before the local it is stored into). 1 unit per
    // listed holder, + the list scanned.
    bool held_now(RefRegions::Handle at, const State& state, const CHolders& holders) {
        SiteScope site_scope(Site::region);
        bool deferred = false, held = false;
        for (const int key : at->holders) {
            charge(1);
            if (key == RefRegions::kDeferred) {
                deferred = true;
            } else if (key == RefRegions::kHeld) {
                held = true;
            } else if (const auto* local = state.local(key);
                       local && key != holders.ignore_local && local->status != Local::Moved &&
                       local->value.references.region() == at && state.borrowers().contains(key)) {
                return true;
            }
        }
        if (deferred) {
            charge(state.deferred().size());
            for (const auto& action : state.deferred()) {
                for (const auto& value : action.arguments) {
                    if (value.references.region() == at) {
                        return true;
                    }
                }
            }
        }
        if (held) {
            charge(holders.held_count);
            for (size_t i = 0; i < holders.held_count; ++i) {
                const auto& entry = state.held()[i];
                if (entry.value && entry.value->references.region() == at) {
                    return true;
                }
            }
        }
        return false;
    }
    // CROSSCHECK (off the meter): the index lists every live holder under its current region.
    void check_holder_index(const State& state, const CHolders& holders) const {
        const RefRegions* table = ref_regions();
        auto listed = [&](RefRegions::Handle region, int key) {
            if (region && !table->lists_holder(region, key)) {
                throw std::logic_error(
                    "internal error: a live holder is missing from the region holders index");
            }
        };
        for (const int id : state.borrowers()) {
            const auto* local = state.local(id);
            if (local && id != holders.ignore_local && local->status != Local::Moved) {
                listed(local->value.references.region(), id);
            }
        }
        for (const auto& action : state.deferred()) {
            for (const auto& value : action.arguments) {
                listed(value.references.region(), RefRegions::kDeferred);
            }
        }
        for (size_t i = 0; i < holders.held_count; ++i) {
            const auto& entry = state.held()[i];
            if (entry.value) {
                listed(entry.value->references.region(), RefRegions::kHeld);
            }
        }
    }
    void index_bases(const RefRegions& table) {
        SiteScope site_scope(Site::interval);
        const auto& made = table.made_bases();
        if (bases_indexed < made.size()) {
            borrow_undo::note_value(bases_indexed);
        }
        for (; bases_indexed < made.size(); ++bases_indexed) {
            charge(1);
            for (const auto& reference : *made[bases_indexed]->base) {
                borrow_undo::note_append(loan_bases, reference.loan);
                auto& bases = loan_bases[reference.loan];
                if (bases.empty() || bases.back() != made[bases_indexed]) {
                    bases.push_back(made[bases_indexed]);
                }
            }
        }
    }
    // The candidates of one query that are live, in one joint walk (each loan of the candidates'
    // closure and each region visited once per query, not once per candidate): a candidate is
    // live iff a holder's reference permits it, and that reference's loan is in the candidate's
    // closure, its region reachable up from the loan's base region.
    IdSet live_c(const std::vector<int>& candidates, const State& state, const CHolders& holders,
                 const RefRegions& table) {
        SiteScope site_scope(Site::region);
        IdSet live;
        const std::unordered_set<int> wanted(candidates.begin(), candidates.end());
        charge(1 + candidates.size());
        auto take = [&](const IdSet& permits) {
            if (permits.size() < wanted.size()) {
                charge(permits.size());
                for (const int id : permits) {
                    if (wanted.contains(id)) {
                        live.insert(id);
                    }
                }
            } else {
                charge(wanted.size());
                for (const int id : candidates) {
                    if (permits.contains(id)) {
                        live.insert(id);
                    }
                }
            }
        };
        for (size_t i = 0; i < holders.held_count; ++i) {
            const auto& entry = state.held()[i];
            if (!entry.value) {
                take(entry.reference.permits);
            }
        }
        std::vector<RefRegions::Handle> stack;
        std::unordered_set<int> closure(candidates.begin(), candidates.end());
        std::vector<int> loans_to_visit(candidates.begin(), candidates.end());
        while (!loans_to_visit.empty()) {
            const int loan = loans_to_visit.back();
            loans_to_visit.pop_back();
            charge(1);
            if (auto found = loan_bases.find(loan); found != loan_bases.end()) {
                stack.insert(stack.end(), found->second.begin(), found->second.end());
            }
            if (auto children = loan_children.find(loan); children != loan_children.end()) {
                for (const int child : children->second) {
                    if (closure.insert(child).second) {
                        loans_to_visit.push_back(child);
                    }
                }
            }
        }
        std::unordered_set<RefRegions::Handle> seen;
        while (!stack.empty() && live.size() < wanted.size()) {
            const RefRegions::Handle at = stack.back();
            stack.pop_back();
            if (!seen.insert(at).second) {
                continue;
            }
            charge(1);
            if (!at->holders.empty() && held_now(at, state, holders)) {
                for (const auto& reference : table.materialize(at)) {
                    take(reference.permits);
                }
            }
            stack.insert(stack.end(), at->ups.begin(), at->ups.end());
        }
        return live;
    }
    // The live loans that conflict with `place`: candidates = loans on the place's root that
    // conflict and are not permitted.
    IdSet active_c(const Access& place, bool write, const State& state) {
        SiteScope site_scope(Site::interval);
        const RefRegions* table = ref_regions();
        const auto root = loans_by_root.find(place.path.root);
        if (!table || root == loans_by_root.end()) {
            return {};
        }
        std::vector<int> candidates;
        for (const int id : root->second) {
            charge(1);
            if (!place.permits.contains(id) && conflicting(place, write, id)) {
                candidates.push_back(id);
            }
        }
        if (candidates.empty()) {
            return {};
        }
        index_bases(*table);
        const CHolders holders = c_holders(state, place.ignore_local, place.held_limit);
        return live_c(candidates, state, holders, *table);
    }
    // sp6g2 close C (`outliving_loan`): candidates = the loans on the closing roots (`close`'s
    // scope list, roots whose storage is declared at `level` or deeper); the lowest live one.
    const Loan* outliving_c(const State& state, int level, const std::vector<Root>& roots) {
        SiteScope site_scope(Site::interval);
        const RefRegions* table = ref_regions();
        if (!table) {
            return nullptr;
        }
        std::vector<int> candidates;
        for (const Root& closing : roots) {
            const auto root = loans_by_root.find(closing);
            const auto declared = root_scopes.find(closing);
            if (root == loans_by_root.end() || declared == root_scopes.end() ||
                declared->second < level) {
                continue;
            }
            charge(root->second.size());
            candidates.insert(candidates.end(), root->second.begin(), root->second.end());
        }
        if (candidates.empty()) {
            return nullptr;
        }
        index_bases(*table);
        const CHolders holders = c_holders(state, -1, std::nullopt);
        const IdSet live = live_c(candidates, state, holders, *table);
        return live.empty() ? nullptr : &loans.at(static_cast<size_t>(*live.begin()));
    }
    // sp6g2: a direct parent of the loans taken through `place`; sparse bodies only (the set is
    // interned and charged, so the dense oracle pays nothing).
    void add_parent(Access& place, int loan) {
        if (body_engine == Engine::sparse) {
            place.parents.insert(loan);
        }
    }
    // Whether loan `id` conflicts with an access to `place` (the overlap and handle-read rules).
    bool conflicting(const Access& place, bool write, int id) const {
        SiteScope site_scope(Site::interval);
        const auto& loan = loans.at(static_cast<size_t>(id));
        if (!overlaps(place.path, loan.path) || (!write && !loan.mut)) {
            return false;
        }
        if (loan.handle_read && place.path.fields.size() > loan.path.fields.size() &&
            place.path.fields[loan.path.fields.size()] == owner_deref) {
            return false;
        }
        if (place.handle_read && loan.path.fields.size() > place.path.fields.size() &&
            std::equal(place.path.fields.begin(), place.path.fields.end(),
                       loan.path.fields.begin()) &&
            loan.path.fields[place.path.fields.size()] == owner_deref) {
            return false;
        }
        return true;
    }
    void access(const Access& place, bool write, const State& state, Span span,
                const Expr* site = nullptr) {
        if (!state.reachable() || !region_checks) {
            return;
        }
        if (place_index.overlapping(place.path.root, place.path.fields, !write) == 0) {
            return;
        }
        if (h_side()) {
            // H finds whether any live loan conflicts; a hit replays the step's query with the
            // explicit sets on the same state, which raises the exact dense diagnostic (lowest
            // loan id, certain / may wording, E0902). A replay that raises nothing = E9000.
            auto h_query = [&] {
                for (const int id :
                     active_h(state, place.ignore_local, place.held_limit).minus(place.permits)) {
                    charge(1);
                    if (conflicting(place, write, id)) {
                        return true;
                    }
                }
                return false;
            };
            // sp6g3b: H and C dovetailed, the first done decides.
            const bool hit =
                dovetail(h_query, [&] { return !active_c(place, write, state).empty(); });
            if (sparse_crosscheck()) {
                MeterPause pause;
                const IdSet c_side = active_c(place, write, state);
                if (h_query() != hit) {
                    throw std::logic_error(
                        "internal error: the dovetail answer differs from the H query (access)");
                }
                IdSet expected;
                for (const int id :
                     active(state, place.ignore_local, place.held_limit).all.minus(place.permits)) {
                    if (conflicting(place, write, id)) {
                        expected.insert(id);
                    }
                }
                if (c_side != expected || c_side.empty() == hit) {
                    throw std::logic_error(
                        "internal error: the C query differs from the explicit conflicting loans");
                }
            }
            if (!hit) {
                return;
            }
            access_explicit(place, write, state, span, site);
            throw std::logic_error(
                "internal error: the replay of an access conflict raised nothing");
        }
        access_explicit(place, write, state, span, site);
    }
    // HX1.2 (D1000): a use of a borrow-carrying value that may reach through the loans it carries
    // accesses each loan's place (below carried_use_origin): `write` for an exclusive loan when
    // the use may write through it. The value's own loans (several at one place: a shared and an
    // exclusive result loan of one call) and their ancestors are permitted.
    template <class References>
    void carried_access(const References& carried, bool write, const State& state, Span span) {
        const bool certain = carried.size() == 1;
        IdSet own;
        for (const auto& reference : carried) {
            own.merge(reference.permits);
        }
        for (const auto& reference : carried) {
            const auto& loan = loans.at(static_cast<size_t>(reference.loan));
            Access place{referent_path(loan, reference.loan), own, referent_mut(loan), certain};
            place.path.fields.push_back(carried_use_origin);
            add_parent(place, reference.loan);
            access(place, write && referent_mut(loan), state, span);
        }
    }
    // HX1.2 (D1000): the destructor gets the value by `&mut`, so dropping it is an exclusive use
    // of the loans it carries: a reborrow through a field that is still live (`p = &mut *t.f`
    // used after the drop) conflicts. The drop happens where a scope ends (close) and where a
    // whole local holding the value is overwritten (`g = G{..}`). `span` is the access site;
    // none = the first carried loan's span (a scope end has no statement span).
    void drop_access(const Local& local, const State& state, std::optional<Span> span) {
        if (local.status == Local::Moved || !local.type.drop_reads_loans()) {
            return;
        }
        drop_carried(local.value.references.def(), state, span);
    }
    void drop_carried(const LoanSet& carried, const State& state, std::optional<Span> span) {
        if (carried.empty()) {
            return;
        }
        struct Note {
            bool& on;
            ~Note() {
                on = false;
            }
        } note{drop_use_note = true};
        const Span at = span ? *span : loans.at(static_cast<size_t>((*carried.begin()).loan)).span;
        carried_access(carried, true, state, at);
    }
    void access_explicit(const Access& place, bool write, const State& state, Span span,
                         const Expr* site) {
        // Ascending loan ids, as the ordered map this replaced: the first conflict reported is
        // the same loan.
        const auto live = active(state, place.ignore_local, place.held_limit);
        for (const int id : live.all.minus(place.permits)) {
            charge(1);
            const bool certain = live.certain.contains(id);
            const auto& loan = loans.at(static_cast<size_t>(id));
            if (!conflicting(place, write, id)) {
                continue;
            }
            const auto own = site ? identities.find(site) : identities.end();
            if (own != identities.end() &&
                std::any_of(own->second.begin(), own->second.end(),
                            [&](const auto& entry) { return entry.second == id; })) {
                source.fail("E0902",
                            "loop-carried reborrow identity requires a more precise analysis",
                            span);
            }
            conflict(loan, certain && place.certain, span);
        }
    }
    // D109: every may-conflict is E0202 (a borrow error, not "unsupported"); the message says
    // whether the loan is live on every path to the access (certain) or on some path only (a
    // loan merged at a join, or a place reached through a reference with several targets). The
    // note points at the loan. E0902 stays for lost alias identity: a conflict with the site's
    // own loop-carried loan (access `site`) and the provenance sites.
    [[noreturn]] void conflict(const Loan& loan, bool certain, Span span) {
        const auto [line, column] = source.position(loan.span.start);
        const std::string kind = loan.mut ? "exclusive" : "shared";
        const std::string at = std::to_string(line) + ":" + std::to_string(column);
        Diagnostic diagnostic{"E0202",
                              certain ? "access conflicts with " + kind + " loan at " + at
                                      : "access may conflict: " + kind +
                                            " loan live on a path through " + at,
                              span, source.locate(span)};
        diagnostic.related.push_back({source.locate(loan.span), kind + " loan taken here"});
        if (drop_use_note) {
            diagnostic.related.push_back(
                {source.locate(span),
                 "the value holding this loan runs a destructor where its scope ends or it is "
                 "overwritten, which may "
                 "use the loan; end the other borrow first, or move the value out before"});
        }
        for (const auto& head : for_heads) {
            if (loan.span.start >= head.start && loan.span.start < head.end) {
                // L1 slice 2: name the live borrow the loop holds and the way out.
                diagnostic.related.push_back(
                    {source.locate(head),
                     "the `for` loop borrows this until the loop ends; change the sequence "
                     "after the loop, or loop over indices (`for (i in 0..xs.len())`)"});
                break;
            }
        }
        if (auto note = iterator_note(loan.span)) {
            diagnostic.related.push_back({source.locate(loan.span), std::move(*note)});
        }
        source.fail(std::move(diagnostic));
    }
    // R5c.1 slice 3 (X2): a loan taken by `xs.iter()` / `xs.iter_mut()` (the receiver's span, or
    // the call's) names the live iterator and the way out.
    [[nodiscard]] std::optional<std::string> iterator_note(Span span) const {
        const std::string_view text = source.text;
        if (span.end > text.size() || span.start >= span.end) {
            return std::nullopt;
        }
        const std::string_view loaned = text.substr(span.start, span.end - span.start);
        const std::string_view after = text.substr(span.end);
        std::string_view receiver;
        std::string_view method;
        for (const std::string_view m : {"iter_mut", "iter"}) {
            const std::string call = '.' + std::string(m) + "()";
            if (after.starts_with(call.substr(0, call.size() - 1))) {
                receiver = loaned;
                method = m;
                break;
            }
            if (loaned.ends_with(call)) {
                receiver = loaned.substr(0, loaned.size() - call.size());
                method = m;
                break;
            }
        }
        if (method.empty() || receiver.empty() ||
            receiver.find_first_of("\n;{}") != std::string_view::npos) {
            return std::nullopt;
        }
        std::string note = "the iterator from `";
        note += receiver;
        note += '.';
        note += method;
        note += "()` borrows `";
        note += receiver;
        note += "` until its last use; finish iterating before changing `";
        note += receiver;
        note += "`, or collect the changes first and apply them after (`retain` / indices)";
        return note;
    }
    // `check` = false takes the loan without the conflict query: a guard's freeze loan (D649)
    // is made after the arm's payload bindings, whose loans it must not conflict with.
    Reference borrow(const Expr& point, const Access& place, bool mut, State& state,
                     bool check = true) {
        if (mut && !place.mut) {
            source.fail("E0202", "exclusive access cannot be obtained from a shared loan",
                        point.span);
        }
        auto& by_path = identities[&point];
        auto key = std::pair{place.path, mut};
        auto found = by_path.find(key);
        int id = found == by_path.end() ? next_loan(point.span) : found->second;
        if (place.permits.contains(id)) {
            source.fail("E0902", "loop-carried reborrow identity requires a more precise analysis",
                        point.span);
        }
        if (check) {
            access(place, mut, state, point.span, &point);
        }
        if (found == by_path.end()) {
            by_path[std::move(key)] = id;
            add_loan({place.path, mut, point.span, place.handle_read});
            if (oracle_loans != SIZE_MAX) {
                oracle_indexed.resize(loans.size() - oracle_loans, true);
            }
        } else if (const auto at = static_cast<size_t>(id) - oracle_loans;
                   static_cast<size_t>(id) >= oracle_loans && !oracle_indexed[at]) {
            // D410: an oracle-pass loan enters the place index when the sparse pass first takes
            // it, as without the oracle (the index is an access() skip filter: units).
            oracle_indexed[at] = true;
            place_index.add_loan(place.path.root, place.path.fields, mut);
        }
        // sp6g2 child-loan edges (C side): direct parents only (the loans of the references
        // dereferenced), so a chain's edges are n; the query closes them by BFS. Recorded in
        // every sparse-body pass (the oracle-first dense pass too: extra edges only widen C's
        // candidates, which the exact permits check filters), one unit per parent.
        for (const int parent : body_engine == Engine::sparse ? place.parents : IdSet()) {
            charge(1);
            if (parent != id && sparse_fault() != Fault::edges &&
                child_edges
                    .insert((static_cast<uint64_t>(static_cast<uint32_t>(parent)) << 32) |
                            static_cast<uint32_t>(id))
                    .second) {
                loan_children[parent].push_back(id);
            }
        }
        Reference result{id, place.permits};
        result.permits.insert(id);
        if (body_engine == Engine::sparse && sparse_crosscheck()) {
            check_permits_closure(result);
        }
        return result;
    }
    // sp6g3b CROSSCHECK hook I7 (off the meter): a new reference's permits are its own loan +
    // its parents' permits, so each permitted loan is the reference's loan or an ancestor of it
    // in the child-loan graph: the form C relies on (a reference permitting L holds L or a BFS
    // descendant of L). A permit with no path down to the new loan = E9000.
    void check_permits_closure(const Reference& reference) {
        MeterPause pause;
        for (const int permit : reference.permits) {
            if (permit == reference.loan) {
                continue;
            }
            std::vector<int> stack{permit};
            std::unordered_set<int> seen{permit};
            bool found = false;
            while (!stack.empty() && !found) {
                const int loan = stack.back();
                stack.pop_back();
                auto children = loan_children.find(loan);
                if (children == loan_children.end()) {
                    continue;
                }
                for (const int child : children->second) {
                    found = found || child == reference.loan;
                    if (seen.insert(child).second) {
                        stack.push_back(child);
                    }
                }
            }
            if (!found) {
                throw std::logic_error("internal error: a reference permits a loan that is not "
                                       "its own or an ancestor of it (I7 permits)");
            }
        }
    }
    // Clears the references of every holder not live at record `point` and drops it from the
    // set (borrow-sparse.md sp3, D155). A holder dies at its last read, on a branch edge, or is
    // never live after it got references: the candidates are the point's death list (edges)
    // and state.touched() (reads and stores since the last prune), one unit each, so the live
    // holders are not scanned again. A node with no record point (none) keeps the old rule:
    // every holder is dead there.
    // sp6d5 (D185): the sparse engine's plain drops for loop h's exit at `point` (canonical c).
    // A plain holder (not in A) dead there is dropped from the index only, its references stay
    // stale (D186, sp6d4) and a stale one is skipped (D404), so the drop is index minus D(h, c)
    // whatever the state: the same as visiting full_plain(h) one by one. D joins `dropped`
    // (ids not indexed leave nothing in the minus).
    void exit_drop(const State& state, uint32_t h, uint32_t c, uint32_t point, uint64_t& walked,
                   IdSet& dropped) {
        const auto plain = liveness->full_plain(h);
        if (plain.begin() == plain.end()) {
            return; // nothing live through h outside A: no walk, no entry (as before the memo)
        }
        const uint64_t key = (uint64_t{h} << 32) | c;
        auto found = exit_memo.find(key);
        if (found == exit_memo.end()) {
            IdSet dead;
            uint64_t ids = 0;
            uint64_t held = 0;
            for (const int id : plain) {
                ++ids;
                if (!liveness->live(id, c)) {
                    dead.insert(id);
                    ++held;
                }
            }
            walked += std::max<uint64_t>(ids, 1);
            ++exit_misses;
            borrow_undo::note_value(exit_memo_ids);
            borrow_undo::note_fill(exit_memo, key);
            exit_memo_ids += std::max<uint64_t>(held, 1);
            found = exit_memo.emplace(key, dead).first;
        } else {
            ++walked;
            ++exit_hits;
        }
        const IdSet& dead = found->second;
        if (close_check()) { // D == the explicit filter at the point (D187 exactness)
            IdSet explicit_dead;
            for (const int id : plain) {
                if (!liveness->live(id, point)) {
                    explicit_dead.insert(id);
                }
            }
            if (!(explicit_dead == dead)) {
                throw std::logic_error("internal error: exit memo differs from the explicit drops");
            }
        }
        if (dead.empty()) {
            return;
        }
        if (borrow_sparse::writes()) { // static-defs write log: one death per dropped holder
            for (const int id : dead) {
                const auto* local = state.local(id);
                if (local && !local->value.references.empty() && state.borrowers().contains(id)) {
                    borrow_sparse::died(id);
                }
            }
        }
        dropped.merge(dead); // prune's one index minus (a unite with an empty set is free)
    }
    void prune(State& state, uint32_t point) {
        SiteScope site_scope(Site::version);
        if (state.borrowers().empty()) {
            state.clear_touched();
            return;
        }
        IdSet dropped;
        uint64_t walked = 0;
        auto visit = [&](int id) {
            ++walked;
            if (liveness->live(id, point)) {
                return;
            }
            const auto* local = state.local(id);
            // D404: a stale holder (sparse, outside A, already dropped from the index) is what
            // the old clear left behind: nothing to drop. Re-dropping it per later death / touch
            // cost IdSet inserts + index minus (chain +5% units).
            if (local && !local->value.references.empty() &&
                (engine != Engine::sparse || liveness->addressed(id) ||
                 state.borrowers().contains(id))) {
                // sp6d4 (D186): the sparse engine drops a holder outside A from the index only;
                // its references stay as stale storage the view masks (unite, local_mut, ==),
                // so the trie is not unshared per death. A loan root (A) keeps the clear: loan
                // paths read its references without the index.
                if (engine != Engine::sparse || liveness->addressed(id)) {
                    state.local_mut(id).value.references.clear();
                }
                borrow_sparse::died(id);
                dropped.insert(id);
            } else if (state.borrowers().contains(id)) {
                dropped.insert(id);
            }
        };
        if (point == borrow_ssa::none) {
            for (const int id : state.borrowers()) {
                visit(id);
            }
        } else {
            liveness->for_each_edge_death(point, visit);
            liveness->for_each_exit(point, [&](uint32_t h, uint32_t c) {
                // Dense clears each dead holder; an operand prune logs its drops (prune_log): both
                // walk the plain list per id. Sparse elsewhere: the memo (sp6d5).
                if (engine != Engine::sparse || prune_log) {
                    for (const int id : liveness->full_plain(h)) {
                        visit(id);
                    }
                } else {
                    exit_drop(state, h, c, point, walked, dropped);
                }
                for (const int id : liveness->full_addressed(h)) {
                    visit(id);
                }
            });
            for (const int id : state.touched()) {
                visit(id);
            }
        }
        state.clear_touched();
        charge(walked);
        prune_scans += walked;
        if (!dropped.empty()) {
            state.drop_borrowers(dropped);
            if (prune_log) {
                prune_log->insert(prune_log->end(), dropped.begin(), dropped.end());
            }
        }
        if (close_check()) {
            for (const int id : state.borrowers()) {
                const auto* local = state.local(id);
                if (local && !local->value.references.empty() && !liveness->live(id, point)) {
                    throw std::logic_error("internal error: prune kept a dead holder: " +
                                           root_name(local_root(id)));
                }
            }
        }
    }
    // Scope `level` ends. `symbols` = the locals declared in it (a3 CFG `scopes`, which also
    // lists the call temporaries the statements create): inner scopes closed theirs already, so
    // only these can sit at `level` (O(declared), not O(locals)).
    void close(State& state, int level, const int* symbols, size_t count) {
        SiteScope site_scope(Site::version);
        if (!state.reachable()) {
            return;
        }
        state.drop_deferred_if([&](const Deferred& action) { return action.scope >= level; });
        bool loaned = false;
        IdSet holders, results;    // erased locals in the holder / pending index
        std::vector<Root> closing; // sp6g2: the close C candidates' roots
        for (size_t i = 0; i < count; ++i) {
            const int id = symbols[i];
            const auto* local = state.local(id);
            if (!local || local->scope < level) {
                continue;
            }
            if (!local->pending_results.empty()) {
                if (any_result(local->type, local->pending_results)) {
                    source.fail(
                        "E0301",
                        "a result leaves its scope without being handled or explicitly discarded",
                        function.span);
                }
                if (abandon_paths(local->type, local->pending_results)) {
                    fail_linear(*local, "a linear value leaves its scope without being consumed",
                                function.span);
                }
            }
            drop_access(*local, state, std::nullopt);
            loaned = loaned || place_index.loaned(local_root(id));
            if (h_side()) {
                closing.push_back(local_root(id));
            }
            state.erase_local(id);
            if (state.borrowers().contains(id)) {
                holders.insert(id);
            }
            if (state.pending().contains(id)) {
                results.insert(id);
            }
        }
        if (!holders.empty()) { // one difference, not one erase per closing local
            state.drop_borrowers(holders);
        }
        if (!results.empty()) {
            state.drop_pending(results);
        }
        state.clear_held();
        if (!region_checks) {
            return; // phase 1 (sparse): the E0204 scan and its hook run in phase 2
        }
        if (!loaned) {
            // No loan into a closing local, so none can outlive it. This relies on the scope
            // lists: every root still in the state at `level` is one of `symbols` (inner scopes
            // closed theirs; temporaries and arm payloads are listed too, Notes a4). The test
            // hook re-runs the full scan and turns a skipped E0204 into an internal error.
            if (close_check()) {
                close_check_scan(state, level, symbols, count);
            }
            if (h_side() && sparse_crosscheck()) {
                // sp6g3 review nit: the hook no longer runs outliving_loan, so the H == C
                // compare it ran there is kept here: the shortcut's answer (none) == close C.
                MeterPause pause;
                if (outliving_c(state, level, closing) != nullptr) {
                    throw std::logic_error("internal error: the close C query differs from the "
                                           "no-loan shortcut (outliving loan)");
                }
            }
            return;
        }
        if (const auto* outliving = outliving_loan(state, level, closing)) {
            source.fail("E0204", "a reference would outlive its source storage", outliving->span);
        }
    }
    // CLOSE_CHECK hook for close()'s no-loan shortcut: the full scan by depth. sp6g3: a loan
    // whose root local closed earlier (a sibling scope at the same depth, so not in `symbols`
    // and gone from the state) is an escape already in the state: its store raises E0204 in
    // the same pass (sparse phase 2 visits the then-branch with the fixpoint's back-edge state
    // before the else-branch store that made it), so it is no skipped close (model_s1463 /
    // model_s10685 false alarms).
    void close_check_scan(const State& state, int level, const int* symbols, size_t count) {
        for (const int id : h_side() ? active_h(state) : active(state).all) {
            const auto& loan = loans.at(static_cast<size_t>(id));
            auto root = root_scopes.find(loan.path.root);
            if (root == root_scopes.end() || root->second < level) {
                continue;
            }
            if (loan.path.root.is_local()) {
                const int symbol = loan.path.root.symbol();
                if (!state.local(symbol) &&
                    std::find(symbols, symbols + count, symbol) == symbols + count) {
                    continue; // closed earlier: dead storage, its escape store raises E0204
                }
            }
            throw std::logic_error(
                "internal error: scope close skipped a loan that outlives its storage (root '" +
                root_name(loan.path.root) + "')");
        }
    }
    // The first active loan whose root storage is declared at `level` or deeper (closing now).
    // sp6f: the H query under the sparse engine (the scan needs no wording, so no replay).
    // sp6g2: C (`outliving_c`, the closing roots' loans); sp6g3b: dovetailed with H, the first
    // done decides; CROSSCHECK: H == C == the answer (E9000 on a difference).
    const Loan* outliving_loan(const State& state, int level, const std::vector<Root>& closing) {
        auto h_query = [&]() -> const Loan* {
            for (const int id : h_side() ? active_h(state) : active(state).all) {
                charge(1);
                const auto& loan = loans.at(static_cast<size_t>(id));
                auto root = root_scopes.find(loan.path.root);
                if (root != root_scopes.end() && root->second >= level) {
                    return &loan;
                }
            }
            return nullptr;
        };
        if (!h_side()) {
            return h_query();
        }
        // sp6g3b: H and C dovetailed, the first done decides.
        const Loan* found = dovetail(h_query, [&] { return outliving_c(state, level, closing); });
        if (sparse_crosscheck()) {
            MeterPause pause;
            if (h_query() != found || outliving_c(state, level, closing) != found) {
                throw std::logic_error(
                    "internal error: the close C query differs from the H query (outliving loan)");
            }
        }
        return found;
    }
    void store(State& state, int id, Type type, Value value, int level, Span span) {
        SiteScope site_scope(Site::version);
        if (!state.reachable()) {
            return;
        }
        if (h_side()) {
            // sp6f2: the region's escape summary decides; a hit replays the per-reference scan,
            // which raises the exact diagnostic (first reference, first rule). Raising nothing
            // = E9000.
            if (region_checks) {
                const auto summary = escape_of(value.references);
                const bool escape_only = !summary.temp_resource && !summary.temp_root;
                const bool hit =
                    summary.temp_resource || summary.temp_root || summary.max_scope > level;
                if (hit && escape_only && sparse_fault() == Fault::close && !close_fault_store) {
                    close_fault_store = span.start;
                }
                if (hit && !(escape_only && sparse_fault() == Fault::close &&
                             close_fault_store == span.start)) {
                    store_scan(value.references.check(), level, span);
                    throw std::logic_error(
                        "internal error: the replay of a store check raised nothing");
                }
            }
        } else {
            store_scan(region_checks ? value.references.check() : no_loans(), level, span);
        }
        store_value(state, id, std::move(type), std::move(value), level);
    }
    void store_scan(const LoanSet& checked, int level, Span span) {
        charge(checked.size()); // one unit per reference checked
        for (const auto& reference : checked) {
            const auto& path = loans.at(static_cast<size_t>(reference.loan)).path;
            if (temporary_resources.contains(path.root)) {
                source.fail("E0902", "bind the owning temporary before retaining a loan into it",
                            span);
            }
            if (temporary_roots.contains(path.root)) {
                source.fail("E0204", "a retained reference cannot borrow a temporary receiver",
                            span);
            }
            auto root = root_scopes.find(path.root);
            if (root != root_scopes.end() && root->second > level) {
                source.fail("E0204", "a reference cannot escape the lifetime of its source storage",
                            span);
            }
        }
    }
    // R8.3 (S1, concurrency.md section 2): a scoped thread's closure may borrow only the scope
    // body's inputs (what the body closure captured, which outlives the scope's join, or a
    // global); a body local or temporary dies before the join, and any other function's inputs
    // may end before it (only the closure literal `thread::scope` runs is a scope body).
    void scoped_spawn_scan(const LoanSet& checked, Span span) {
        for (const auto& reference : checked) {
            const auto& path = loans.at(static_cast<size_t>(reference.loan)).path;
            if (temporary_resources.contains(path.root) || temporary_roots.contains(path.root)) {
                source.fail("E0204", "a scoped thread cannot borrow a temporary (S1)", span);
            }
            if (path.root.is_local()) {
                source.fail("E0204",
                            "a scoped thread may borrow only what lives outside the scope body "
                            "(S1): this closure borrows a local of the body, which dies before "
                            "the scope joins; move it in with `fn [move x](..)`",
                            span);
            }
            if (path.root.is_parameter() && !function.scope_body) {
                source.fail("E0204",
                            "a scoped thread may borrow only in the closure given to "
                            "`thread::scope` (S1): here the borrowed input may end before the "
                            "scope joins; start it there or move the values in",
                            span);
            }
        }
    }
    // A deferred call's captured references must not borrow a temporary (resource / root).
    void defer_scan(const LoanSet& checked, Span span) {
        for (const auto& reference : checked) {
            const auto& path = loans.at(static_cast<size_t>(reference.loan)).path;
            if (temporary_resources.contains(path.root)) {
                source.fail("E0902",
                            "bind the owning receiver/temporary before deferring a loan into it",
                            span);
            }
            if (temporary_roots.contains(path.root)) {
                source.fail("E0204", "a deferred reference cannot borrow a temporary receiver",
                            span);
            }
        }
    }
    void store_value(State& state, int id, Type type, Value value, int level) {
        SiteScope site_scope(Site::version);
        value.moves.clear();
        // Mutable callees can change scalar optional storage. Do not retain stale tag facts.
        if (!type.contains_borrow() && !generic_results.tracks(type)) {
            value = unknown(type);
        }
        auto pending = value.results;
        if (!value.references.empty()) {
            state.add_borrower(id);
            state.touch(id);
            note_holder(value.references, id, NoteSite::store);
        }
        if (!pending.empty()) {
            state.add_pending(id);
        }
        state.set_local(id, {Local::Ready,
                             std::move(type),
                             std::move(value),
                             level,
                             Local::unknown_executor,
                             std::move(pending),
                             {}});
        if (auto [at, added] = root_scopes.try_emplace(local_root(id), level);
            added || at->second != level) {
            at->second = level;
            ++scope_version;
        }
    }
    // A place's paths after one top-level use of it, checked against its root's moved fields.
    // `&*p` / `&(*p).f` / `&(*p)[i]` with `p` a raw pointer place: the pointer `p`, else null.
    static const Expr* raw_deref_pointer(const Expr& operand) {
        const Expr* root = &operand;
        while (root->kind == Expr::Member || root->kind == Expr::Index) {
            root = root->args[0].get();
        }
        return root->kind == Expr::Dereference && root->args[0]->type.pointer() &&
                       root->args[0]->is_place
                   ? root->args[0].get()
                   : nullptr;
    }
    std::vector<Access> places(const Expr& e, State& state, bool overwrite = false) {
        auto result = place_paths(e, state, overwrite);
        if (state.reachable()) {
            for (const auto& place : result) {
                check_moved(place.path, state, overwrite, e.span);
            }
        }
        // D769: a place through rr (`*rr.a = v`) also reads r; after the operand prunes above.
        touch_referents(state, borrow_cfg::chain_root(e));
        return result;
    }
    // D110: a moved field, or anything under it, is gone: E0201 (moved on every incoming path)
    // or E0203 (on some). A use of an aggregate above a moved field names that field (E0206).
    // `overwrite` (`place = value`) reinitialises exactly a moved field or an aggregate above
    // one; writing into a moved field stays E0201 / E0203.
    void check_moved(const Path& path, const State& state, bool overwrite, Span span) const {
        const auto* local = moved_owner(state, path);
        if (!local || local->moved_fields.empty()) {
            return;
        }
        // Lookups, not a scan (R4a.8 security review: n moved fields x n accesses was quadratic
        // and off the meter): the moved prefixes of `path` are exact entries, one probe per prefix
        // length (shortest first, the order a sorted scan met them); the moved paths below `path`
        // start at its lower bound.
        const auto& moved_fields = local->moved_fields;
        Projection prefix;
        prefix.reserve(path.fields.size());
        for (size_t length = 0; length <= path.fields.size(); ++length) {
            if (length > 0) {
                prefix.push_back(path.fields[length - 1]);
            }
            const auto moved = moved_at(moved_fields, prefix);
            if (moved == moved_fields.end() || moved->path != prefix ||
                (overwrite && length == path.fields.size())) {
                continue;
            }
            fail_moved(moved->certain ? "E0201" : "E0203",
                       "field '" + field_name(local->type, moved->path) + "'" +
                           (moved->certain ? " was moved" : " may have been moved") +
                           (overwrite ? "; reinitialise the field as a whole" : ""),
                       span, moved->span);
        }
        if (overwrite) {
            return;
        }
        const auto below = moved_at(moved_fields, path.fields);
        if (below != moved_fields.end() && prefix_of(path.fields, below->path)) {
            fail_moved("E0206",
                       std::string(below->certain ? "value is partially moved: field '"
                                                  : "value may be partially moved: field '") +
                           field_name(local->type, below->path) + "'" +
                           (below->certain ? " was moved" : " may have been moved") +
                           "; reinitialise it before using the whole value",
                       span, below->span);
        }
    }
    [[noreturn]] void fail_moved(const std::string& code, const std::string& message, Span span,
                                 Span moved) const {
        Diagnostic diagnostic{code, message, span, source.locate(span)};
        diagnostic.related.push_back({source.locate(moved), "field moved here"});
        source.fail(std::move(diagnostic));
    }
    // `a.b` for a field path below a value of `type` (struct fields only).
    std::string field_name(const Type& type, const Projection& path) const {
        std::string out;
        const Type* current = type.reference() ? &*type.element : &type; // a referent's holes
        for (size_t index : path) {
            auto found = program.structures->find(current->name);
            if (found == program.structures->end() || index >= found->second->fields.size()) {
                return out.empty() ? "?" : out;
            }
            const auto& field = found->second->fields[index];
            out += (out.empty() ? "" : ".") + field.name;
            current = &field.type;
        }
        return out;
    }
    std::vector<Access> place_paths(const Expr& e, State& state, bool overwrite = false) {
        switch (e.kind) {
        case Expr::Name:
            if (!e.link_name.empty()) {
                return {{{global_root(e.link_name), {}}, {}, false, true}};
            }
            if (e.symbol < 0) {
                return {};
            }
            if (const auto* local = state.local(e.symbol)) {
                if (!overwrite && local->status != Local::Ready) {
                    fail_local_moved(*local, "place was moved", e.span);
                }
            }
            state.touch(e.symbol); // a read can be the holder's last (prune)
            touch_referents(state, e.symbol);
            return {{{local_root(e.symbol), {}}, {}, e.mutable_place, true}};
        case Expr::Member: {
            auto result = place_paths(*e.args[0], state);
            if (e.union_member) {
                return result; // H3.1b3: c union members overlap -> the place is the union
            }
            for (auto& path : result) {
                path.path.fields.push_back(e.field_indices[0]);
            }
            return result;
        }
        case Expr::Dereference: {
            if (e.args[0]->type.form == Type::Owner) {
                auto result = place_paths(*e.args[0], state);
                for (auto& path : result) {
                    path.handle_read = true;
                    access(path, false, state, e.span);
                    path.handle_read = false;
                    path.path.fields.push_back(owner_deref);
                    path.mut = e.mutable_place;
                }
                return result;
            }
            auto value = expression(*e.args[0], state, true);
            std::vector<Access> result;
            // D1031: `*r` names only the pointer's own loans, not those its referent carries.
            LoanSet value_refs;
            for (const auto& reference : value.references.def()) {
                if (reference.at.empty() || reference.at[0] != carried_loans) {
                    value_refs.insert(reference);
                }
            }
            for (const auto& reference : value_refs) {
                const auto& loan = loans.at(static_cast<size_t>(reference.loan));
                result.push_back(
                    {referent_path(loan, reference.loan), reference.permits,
                     e.args[0]->type.form == Type::MutableReference && referent_mut(loan),
                     value_refs.size() == 1});
                add_parent(result.back(), reference.loan);
            }
            if (!state.reachable()) {
                return {};
            }
            if (e.args[0]->type.pointer()) {
                // `*p` on a raw pointer (unsafe, H2.1c): an untracked place, no loan path (spec
                // 15 rule 4: validity is the unsafe block's contract; A6 / D585).
                return {};
            }
            if (result.empty()) {
                source.fail("E0902", "dereference provenance could not be established", e.span);
            }
            // D1031: the loans a fresh referent carries, for the value read / reborrow of
            // this place (fresh_carried_at).
            std::vector<Reference> carried;
            for (const auto& reference : value.references.def()) {
                if (!reference.at.empty() && reference.at[0] == carried_loans) {
                    auto inner = reference;
                    inner.at.erase(inner.at.begin());
                    carried.push_back(std::move(inner));
                }
            }
            for (const auto& place : result) {
                if (!carried.empty() ||
                    (!place.path.fields.empty() && fresh_field(place.path.fields.back()))) {
                    deref_carried.emplace_back(place.path, carried);
                }
            }
            return result;
        }
        case Expr::Index: {
            // Element writes and reads conservatively access the whole array or slice referent.
            // The base address is computed before the index, so the base must stay unchanged
            // while the index runs: hold a shared reservation on every base path meanwhile.
            auto result = place_paths(*e.args[0], state);
            // Pop exactly what was pushed: an outer expression may hold an equal entry.
            const size_t before = state.held().size();
            for (const auto& path : result) {
                state.hold({borrow(e, path, false, state), path.certain});
            }
            expression(*e.args[1], state);
            if (state.reachable()) {
                state.truncate_held(before);
                // PF1.b: the index's prune cleared the root's touch, but a borrowed element read
                // visits the base after the index (borrow_cfg index_last), so this read can be
                // the base's last use: touch it again for the prune at the Index point.
                const int root = borrow_cfg::chain_root(*e.args[0]);
                if (root >= 0) {
                    state.touch(root);
                    touch_referents(state, root);
                }
            }
            for (auto& path : result) {
                path.mut = path.mut && e.mutable_place;
            }
            return result;
        }
        case Expr::Temporary: {
            auto value = expression(*e.args[0], state);
            if (temporary_roots.insert(local_root(e.symbol)).second) {
                ++scope_version;
            }
            if (e.type.needs_cleanup() && temporary_resources.insert(local_root(e.symbol)).second) {
                ++scope_version;
            }
            store(state, e.symbol, e.type, std::move(value), scope, e.span);
            return {{{local_root(e.symbol), {}}, {}, true, true}};
        }
        default:
            source.fail("E0902", "place provenance could not be established", e.span);
        }
    }
    // `base.slice(start, end)`: the base is computed before start and end, so it must stay
    // unchanged while they run (shared reservation, as for Index). The result loan is taken
    // after the bounds, so `m.slice(1, m.len())` passes.
    Value subslice(const Expr& e, State& state) {
        const Expr& base = *e.args[0];
        const Expr* view = base.kind == Expr::Dereference && base.args[0]->type.reference()
                               ? base.args[0].get()
                               : nullptr;
        // A shared view is freely copyable and a consumed view (`(move m)`, a call result) has
        // no other user: the subview carries the operand's loans instead of a new reborrow.
        const bool inherit = view && (view->type.form == Type::SharedReference || !view->is_place);
        Value operand;
        std::vector<Access> paths;
        std::vector<Held> reservations;
        if (inherit) {
            operand = expression(*view, state, true);
            const LoanSet operand_refs = operand.references.def();
            for (const auto& reference : operand_refs) {
                reservations.push_back({reference, operand_refs.size() == 1});
            }
        } else {
            paths = places(base, state);
            for (const auto& path : paths) {
                reservations.push_back({borrow(e, path, false, state), path.certain});
            }
        }
        if (!state.reachable()) {
            return unknown(e.type);
        }
        // Pop exactly what was pushed: an outer argument or index may hold an equal entry.
        const size_t before = state.held().size();
        state.append_held(reservations.begin(), reservations.end());
        expression(*e.args[1], state);
        if (state.reachable() && e.args.size() > 2) {
            expression(*e.args[2], state);
        }
        if (!state.reachable()) {
            return unknown(e.type);
        }
        state.truncate_held(before);
        if (inherit) {
            Value result;
            result.references = operand.references;
            return result;
        }
        Value result;
        for (const auto& path : paths) {
            result.references.add(borrow(e, path, e.type.form == Type::MutableReference, state));
        }
        return result;
    }
    Value match_scrutinee(const Expr& e, State& state) {
        generic_results.match(e);
        return scrutinee_value(*e.args[0], state);
    }
    // A `match` / `if let` scrutinee. A `&mut` variable is reborrowed, not moved, so the
    // payload loans derive from the reborrow and the variable stays usable after the match.
    Value scrutinee_value(const Expr& arg, State& state) {
        if (arg.kind != Expr::Name || arg.type.form != Type::MutableReference) {
            return expression(arg, state);
        }
        const size_t held = state.held().size();
        auto parent = expression(arg, state, true);
        auto result = unknown(arg.type);
        const LoanSet parent_refs = parent.references.def();
        for (const auto& reference : parent_refs) {
            const auto loan = loans.at(static_cast<size_t>(reference.loan));
            Access place{referent_path(loan, reference.loan), reference.permits, referent_mut(loan),
                         parent_refs.size() == 1};
            add_parent(place, reference.loan);
            place.ignore_local = arg.symbol;
            place.held_limit = held;
            result.references.add(borrow(arg, place, true, state));
        }
        retain(state, result);
        return result;
    }
    // Records the scrutinee places of each guarded arm of a `&mut` match (see guard_frozen).
    void freeze_guards(const Expr& e, const Value& scrutinee) {
        if (e.args[0]->type.form != Type::MutableReference) {
            return;
        }
        for (const auto& arm : e.arms) {
            if (!arm->guard) {
                continue;
            }
            auto& paths = guard_frozen[arm.get()];
            for (const auto& reference : scrutinee.references.def()) {
                const auto& path = loans.at(static_cast<size_t>(reference.loan)).path;
                if (std::find(paths.begin(), paths.end(), path) == paths.end()) {
                    paths.push_back(path);
                }
            }
        }
    }
    // An arm's guard runs with a shared loan on the scrutinee places held: reads pass, any
    // mutable use or assignment of them is E0202. The loan ends with the guard.
    void guard_expression(const MatchArm& arm, State& state) {
        const size_t held = state.held().size();
        if (const auto found = guard_frozen.find(&arm); found != guard_frozen.end()) {
            Value frozen;
            for (const auto& path : found->second) {
                frozen.references.add(
                    borrow(*arm.guard, Access{path, {}, false, true}, false, state, false));
            }
            retain(state, frozen);
        }
        expression(*arm.guard, state);
        if (state.held().size() > held) {
            state.truncate_held(held);
        }
    }
    Value match_payload(const Expr& e, const MatchArm& arm, size_t index, const Value& scrutinee,
                        State& state) {
        Projection proj;
        if (!arm.is_struct_pattern) {
            proj.push_back(arm.variant_index);
        }
        if (index < arm.field_paths.size()) {
            // A nested variant step is the variant's projection (an enum payload is [v, i]).
            for (const size_t step : arm.field_paths[index]) {
                proj.push_back(step & ~MatchArm::match_variant_step);
            }
        } else {
            proj.push_back(arm.field_indices[index]);
        }
        if (!e.args[0]->type.reference()) {
            return projection(scrutinee, proj, arm.types[index]);
        }
        return borrowed_payload(*e.args[0], scrutinee, proj, arm.types[index], state);
    }
    // A payload binding of a borrowed scrutinee: a loan on `suffix` below each referent (a
    // variant loan: replacing or mutating the scrutinee conflicts while the binding lives).
    Value borrowed_payload(const Expr& arg, const Value& scrutinee, const Projection& suffix,
                           const Type& type, State& state) {
        auto result = unknown(type);
        const LoanSet scrutinee_refs = scrutinee.references.def();
        for (const auto& reference : scrutinee_refs) {
            const auto loan = loans.at(static_cast<size_t>(reference.loan));
            Access place{referent_path(loan, reference.loan), reference.permits, referent_mut(loan),
                         scrutinee_refs.size() == 1};
            add_parent(place, reference.loan);
            place.path.fields.insert(place.path.fields.end(), suffix.begin(), suffix.end());
            result.references.add(borrow(arg, place, type.form == Type::MutableReference, state));
        }
        return result;
    }
    // D110: `move x.f..` out of a local aggregate. Every aggregate on the path must be a struct
    // without a custom destructor (spec l.340). Through a reference or an owned allocation the
    // move stays unsupported (E0901), except the DF.2b move-restore (D759): through `&mut`
    // references only, as the one `move` of the place stored by the same statement.
    // R4-4: hidden bindings of destructuring `let`s (their destructor never runs).
    std::unordered_set<int>& destructured = tables.destructured;
    void move_field(const Expr& e, const Value& moved_value, State& state) {
        SiteScope site_scope(Site::version);
        Projection path;
        const Expr* at = e.args[0].get();
        bool through = false;
        size_t hops = 0;
        for (; at->kind == Expr::Member || at->kind == Expr::Dereference; at = at->args[0].get()) {
            const auto& base = at->args[0]->type;
            if (at->kind == Expr::Dereference || base.reference()) {
                if (!base.reference()) {
                    break;
                }
                if (base.form != Type::MutableReference) {
                    source.fail("E0206",
                                "cannot move a field out through a shared reference (only a "
                                "`&mut` place restored before every exit may move)",
                                e.span);
                }
                through = true;
                ++hops;
                if (at->kind == Expr::Dereference) {
                    continue;
                }
            }
            const Type& owner = base.reference() ? *base.element : base;
            auto found = owner.form == Type::Owner ? program.structures->end()
                                                   : program.structures->find(owner.name);
            if (found == program.structures->end()) {
                source.fail("E0901",
                            "partial moves through references or owned allocations are not "
                            "implemented",
                            e.span);
            }
            const bool destructuring =
                at->args[0]->kind == Expr::Name && destructured.contains(at->args[0]->symbol);
            if (found->second->has_destructor() && !destructuring) {
                source.fail("E0206",
                            "cannot move a field out of '" + found->second->name +
                                "': it has a custom destructor (move the whole value instead)",
                            e.span);
            }
            path.push_back(at->field_indices[0]);
        }
        if (at->kind == Expr::Name && !at->link_name.empty()) {
            source.fail("E0205", "a static is never moved out; borrow it with `&`", e.span);
        }
        if (at->kind != Expr::Name) {
            source.fail("E0901", "partial moves of noncopyable places are not implemented", e.span);
        }
        std::reverse(path.begin(), path.end());
        if (through && restore_place != nullptr && same_place(*e.args[0], *restore_place)) {
            move_restore(e, *at, moved_value, state);
            return;
        }
        if (through) {
            // K16a: the hole is recorded below, in the `&mut` parameter local's moved fields.
            move_out(e, *at, hops, path, moved_value, state);
        } else {
            for (const auto& place : places(*e.args[0], state)) {
                access(place, true, state, e.span);
            }
        }
        if (!state.reachable() || !state.has_local(at->symbol)) {
            return;
        }
        auto& moved = state.local_mut(at->symbol).moved_fields;
        auto slot = moved_at(moved, path);
        // The insert shifts every later entry: charged, so moves in reverse field order stay
        // within the work budget (R4a.8 security review). A path already moved is replaced in
        // place (nothing shifts): 1 unit.
        const bool replaces = slot != moved.end() && slot->path == path;
        charge(1 + (replaces ? 0 : static_cast<uint64_t>(moved.end() - slot)));
        record_move(source, e.span, e.args[0]->span); // R3d.5 facts hook (D260)
        if (replaces) {
            *slot = {std::move(path), true, e.span};
        } else {
            moved.insert(slot, {std::move(path), true, e.span});
        }
    }
    // DF.2b (D759): `place = .. (move place) ..` with `place` reached through `&mut`. Sound
    // because nothing can observe the moved place before the store restores it: the root
    // occurs in the value only inside this one `move` (no other read, borrow or call sees it),
    // an older loan into the place conflicts with the move's write access, no `match` / `try`
    // leaves the statement early, and a panic aborts without unwinding (spec §7). The field
    // carries no destructor, so the store drops nothing and no cleanup sees the hole.
    void move_restore(const Expr& e, const Expr& root, const Value& moved, State& state) {
        if (restore_place == nullptr || restore_moved || !same_place(*e.args[0], *restore_place)) {
            source.fail("E0902",
                        "a field moves out through a reference only when the same statement "
                        "stores it back (`self.f = (move self.f).slice(1, n)`)",
                        e.span);
        }
        if (borrow_cfg::may_need_cleanup(e.type)) {
            source.fail("E0206",
                        "cannot move a field that needs cleanup out through a reference (take "
                        "it with `memory::replace`)",
                        e.span);
        }
        size_t uses = 0;
        if (!restorable_value(*restore_value, root.symbol, uses) || uses != 1) {
            source.fail("E0201",
                        "the moved place is unreadable until the store restores it: the value "
                        "may name its root only inside the `move`, without `match` or `try` "
                        "(read what you need before the statement)",
                        e.span);
        }
        // The store's places (evaluated before the value; the root may be dead by now): every
        // loan into the place still live at the move conflicts, also one last used before the
        // store (`let s = &self.f; self.f = (move self.f).g(s.len())`).
        for (const auto& place : *restore_targets) {
            access(place, true, state, e.span);
        }
        // The moved value takes over what the field's references reach: a live reborrow
        // through them (`let s = self.f.slice(0, 1)`, rooted at the carried loan, not below
        // the field) conflicts like a use of `*self.f` (the Dereference place rule).
        const LoanSet moved_refs = moved.references.def();
        for (const auto& reference : moved_refs) {
            const auto& loan = loans.at(static_cast<size_t>(reference.loan));
            Access place{referent_path(loan, reference.loan), reference.permits, referent_mut(loan),
                         moved_refs.size() == 1};
            add_parent(place, reference.loan);
            access(place, referent_mut(loan), state, e.span);
        }
        restore_moved = true;
    }
    // DF.3c slice 3 (K16a, D110 through `&mut`): `let s = (move self.rest).split()` leaves a hole
    // in the caller's referent, kept in the parameter local's moved fields (see moved_owner).
    // Sound because `self` is the only path to the referent while the call runs: every use of
    // the hole or of an aggregate above it is E0201 / E0203 / E0206 (check_moved), a store of
    // the whole field restores it, and every exit (return, `try`, the end) with a hole left is
    // E0206 (check_holes). A panic aborts without unwinding (spec §7), so no caller sees it.
    // Only one `&mut` hop from a parameter, and only a field without cleanup (the store into
    // the hole drops nothing).
    void move_out(const Expr& e, const Expr& root, size_t hops, const Projection& path,
                  const Value& moved, State& state) {
        const bool parameter = root.kind == Expr::Name && root.link_name.empty() &&
                               root.type.form == Type::MutableReference &&
                               std::any_of(function.parameters.begin(), function.parameters.end(),
                                           [&](const auto& p) { return p.symbol == root.symbol; });
        if (!parameter || hops != 1 || path.empty()) {
            source.fail("E0902",
                        "a field moves out through a reference only from a `&mut` parameter's "
                        "referent (one reference deep), or when the same statement stores it "
                        "back (`self.f = (move self.f).slice(1, n)`)",
                        e.span);
        }
        if (borrow_cfg::may_need_cleanup(e.type)) {
            source.fail("E0206",
                        "cannot move a field that needs cleanup out through a reference (take "
                        "it with `memory::replace`)",
                        e.span);
        }
        // DF.3c slice 4: liveness prunes a dead local's references, so a present (`terminal`)
        // `&mut` parameter with an empty RefSet is not used after this move: its loans are
        // already dead and the hole can never be restored before the exit (E0206 ahead of the
        // "reference liveness" E0902 that re-reading `self` for the moved place would raise).
        if (const auto* local = state.local(root.symbol);
            local && local->value.terminal && local->value.references.empty()) {
            std::string message = "field of '*";
            message += root.text;
            message += "' moves out here but '";
            message += root.text;
            message += "' is not used again, so the field is never restored before the exit "
                       "(store it back first)";
            source.fail("E0206", message, e.span);
        }
        const auto accessed = places(*e.args[0], state);
        for (const auto& place : accessed) {
            if (place.path.root != Root::parameter(root.symbol) || place.path.fields != path) {
                // The place no longer designates the caller's referent (a reassigned `var a:
                // &mut It`, or any other provenance), whose holes alone check_holes tracks.
                std::string message = "cannot move a field out through '";
                message += root.text;
                message += "': it may not designate the incoming referent (e.g. after a "
                           "reassignment); move out only through the incoming reference, or "
                           "take it with `memory::replace`";
                source.fail("E0206", message, e.span);
            }
            access(place, true, state, e.span);
        }
        // As move_restore: a live reborrow through the field's references conflicts.
        const LoanSet moved_refs = moved.references.def();
        for (const auto& reference : moved_refs) {
            const auto& loan = loans.at(static_cast<size_t>(reference.loan));
            Access place{referent_path(loan, reference.loan), reference.permits, referent_mut(loan),
                         moved_refs.size() == 1};
            add_parent(place, reference.loan);
            access(place, referent_mut(loan), state, e.span);
        }
    }
    // K16a: a store of a hole (or an aggregate above it) through the parameter fills it.
    // DF.4a: `target` is exactly a field this body certainly moved out of a `&mut` parameter.
    // HX1.3: the place holds no value to drop: a local's field or a `&mut` parameter's hole
    // that is certainly moved out (a maybe-moved place may still hold one: it counts as full).
    static bool moved_out(const State& state, const Path& target) {
        const Local* owner = local_find(state, target);
        if (!owner && target.root.is_parameter()) {
            owner = moved_owner(state, target);
            if (owner) {
                owner = state.local(target.root.symbol());
            }
        }
        if (!owner) {
            return false;
        }
        const auto found = moved_at(owner->moved_fields, target.fields);
        return found != owner->moved_fields.end() && found->path == target.fields && found->certain;
    }
    bool refills_hole(const State& state, const Path& target) const {
        if (!target.root.is_parameter() || !moved_owner(state, target)) {
            return false;
        }
        const auto& holes = state.local_at(target.root.symbol()).moved_fields;
        const auto found = moved_at(holes, target.fields);
        return found != holes.end() && found->path == target.fields && found->certain;
    }
    void restore_hole(State& state, const Path& target) {
        if (!target.root.is_parameter() || !moved_owner(state, target)) {
            return;
        }
        auto& holes = state.local_mut(target.root.symbol()).moved_fields;
        const auto first = moved_at(holes, target.fields);
        auto last = first;
        while (last != holes.end() && prefix_of(target.fields, last->path)) {
            ++last;
        }
        if (first != last) {
            charge(static_cast<uint64_t>(holes.end() - first));
            holes.erase(first, last);
        }
    }
    // RF2.d.2 (D1068): a value match's leaving block arm. The checker admits straight-line
    // statements ending in `return` or a `never` call only, so this walks them in place (like
    // `?`'s early exit) and runs the `return` checks of the Return step; the branch then ends.
    void leaving_arm(const Stmt& body, State& branch) {
        const auto outer = branch.held_results();
        for (const auto& st : body.statements) {
            if (!st || !branch.reachable()) {
                continue;
            }
            if (st->kind != Stmt::Return) {
                simple(*st, branch, outer);
                if (st->kind == Stmt::Expression && st->expr && st->expr->kind == Expr::Call &&
                    st->expr->terminates) {
                    branch.set_reachable(false);
                }
                continue;
            }
            if (st->expr) {
                auto value = expression(*st->expr, branch);
                if (!branch.reachable()) {
                    continue;
                }
                check_holes(branch, st->span);
                verify_return(value, st->span);
            }
            // Return transfers only its own value. Earlier arguments of
            // the enclosing expression have no callee on this exit.
            branch.set_held_results(outer);
            check_results(branch, st->span,
                          st->expr && st->expr->result_constructor && st->expr->text == ".err");
            branch.set_reachable(false);
        }
        branch.set_reachable(false);
    }
    // K16a: an exit with a field still moved out of a `&mut` parameter's referent.
    void check_holes(const State& state, Span span) {
        for (const auto& parameter : function.parameters) {
            if (parameter.type.form != Type::MutableReference) {
                continue;
            }
            const auto* local = state.local(parameter.symbol);
            if (!local || local->moved_fields.empty()) {
                continue;
            }
            const auto& hole = local->moved_fields.front();
            std::string message = "field '";
            message += field_name(local->type, hole.path);
            message += "' of '*";
            message += parameter.name;
            message += hole.certain ? "' was" : "' may have been";
            message += " moved out and is not restored before this exit (store it back first)";
            fail_moved("E0206", message, span, hole.span);
        }
    }
    static bool same_place(const Expr& a, const Expr& b) {
        if (a.kind != b.kind) {
            return false;
        }
        switch (a.kind) {
        case Expr::Name:
            return a.symbol >= 0 && a.symbol == b.symbol && a.link_name.empty() &&
                   b.link_name.empty();
        case Expr::Member:
            return a.field_indices == b.field_indices && same_place(*a.args[0], *b.args[0]);
        case Expr::Dereference:
            return same_place(*a.args[0], *b.args[0]);
        default:
            return false;
        }
    }
    // Counts the uses of `symbol` in `e`; false when `e` may leave the statement early.
    static bool restorable_value(const Expr& e, int symbol, size_t& uses) {
        if (e.kind == Expr::Match || e.kind == Expr::Try || !e.arms.empty()) {
            return false;
        }
        if (e.kind == Expr::Name && e.symbol == symbol) {
            ++uses;
        }
        return std::all_of(e.args.begin(), e.args.end(), [&](const auto& arg) {
            return !arg || restorable_value(*arg, symbol, uses);
        });
    }
    Value expression(const Expr& e, State& state, bool inspect = false) {
        if (!state.reachable()) {
            return unknown(e.type);
        }
        if (e.instance_call) {
            generic_results.call(e);
        }
        if (e.type.form == Type::Array) {
            generic_results.storage(e.type);
        }
        size_t held = state.held().size();
        auto held_results = state.held_results();
        auto value = evaluate(e, state, inspect);
        if (!state.reachable()) {
            state.clear_held();
            state.set_held_results({});
            return value;
        }
        if (state.held().size() < held) {
            throw std::logic_error("internal error: borrowing temporary stack imbalance");
        }
        state.truncate_held(held);
        if (!inspect && !value.results.empty()) {
            if (any_result(e.type, value.results)) {
                held_results.definite = true;
            } else if (!function.generics.empty()) {
                for (const auto& path : value.results) {
                    const auto* at =
                        summary(path) ? summary_types[path.back()] : type_at(e.type, path, 0);
                    if (at && (summary(path) || at->form == Type::Parameter)) {
                        generic_results.hold(*at, held_results.slots);
                    }
                }
            }
        }
        state.set_held_results(held_results);
        if (e.type.contains_borrow()) {
            retain(state, value);
        }
        touch_referents(state, borrow_cfg::chain_root(e));
        prune(state, liveness->after(&e));
        return value;
    }
    // D769: a read through rr (`let rr = &r`) also reads r (borrow_cfg referents, used at each
    // level of a chain rooted at rr): r is a prune candidate wherever rr's chain is.
    void touch_referents(State& state, int root) const {
        if (root < 0) {
            return;
        }
        for (const int symbol : cfg.symbol_referents(static_cast<size_t>(root))) {
            state.touch(symbol);
        }
    }
    Value evaluate(const Expr& e, State& state, bool inspect) {
        charge(1);
        const bool lang_text =
            (e.literal == Expr::Literal::Text || e.literal == Expr::Literal::CText ||
             e.literal == Expr::Literal::WText) &&
            e.type.ref_struct();
        if (e.kind == Expr::Integer && (e.literal == Expr::Literal::Bytes ||
                                        e.literal == Expr::Literal::DirEntries || lang_text)) {
            // L4: `@build::embed` bytes: a shared loan on the static-text root (program
            // lifetime, never written); a text literal's StringView alike (D427, D776), the
            // loan at its one field (`data`, D781: an ordinary ref struct value). SA.5: a
            // `c"..."` / `w"..."` literal's CStr / WStr the same way (D785).
            Value result;
            const Access text{{global_root(static_text_name), {}}, {}, false, true};
            auto reference = borrow(e, text, false, state);
            if (lang_text) {
                reference.at = {0};
            }
            result.references.add(reference);
            return result;
        }
        switch (e.kind) {
        case Expr::Await: {
            // R9 step 3: an operation temporary is consumed; a named one is polled in place
            // (D1058, read here; step 5 makes it the loan holder across the suspension).
            auto value = expression(*e.args[0], state, e.args[0]->is_place);
            if (cancellation && state.reachable()) {
                // The operand has been evaluated. A yielded value leaves the
                // frame, but a child polled by value stays there until ready.
                if (!e.yield_value && !e.args[0]->is_place) {
                    check_rollback(e.args[0]->type, value.results, e.span, "at `await`");
                }
                charge(1 + state.pending().size());
                for (const int id : state.pending()) {
                    if (const auto* local = state.local(id)) {
                        check_rollback(local->type, local->pending_results, e.span,
                                       e.yield_value ? "at `yield`" : "at `await`");
                    }
                }
            }
            Value result = unknown(e.type);
            if (!e.args[0]->is_place) {
                result.moves = std::move(value.moves);
            }
            return result;
        }
        case Expr::Try: {
            const auto outer = state.held_results();
            auto value = expression(*e.args[0], state);
            if (!state.reachable()) {
                return unknown(e.type);
            }
            if (!value.results.empty()) {
                state.set_held_results(outer);
                if (may_tag(value, {}, 1)) {
                    auto error = projection(value, {1, 0}, *e.args[0]->type.error);
                    verify_return(error, e.span);
                    check_results(state, e.span, true);
                }
            }
            if (!may_tag(value, {}, 0)) {
                state.set_reachable(false);
                return unknown(e.type);
            }
            auto payload = projection(value, {0, 0}, e.type);
            payload.moves = std::move(value.moves);
            return payload;
        }
        case Expr::Match: {
            const size_t outer_held = state.held().size();
            const auto held_results = state.held_results();
            auto scrutinee = match_scrutinee(e, state);
            if (!state.reachable()) {
                return unknown(e.type);
            }
            state.set_held_results(held_results);
            if (const auto& type = e.args[0]->type;
                type.reference() && type.element->form == Type::Result) {
                discharge(scrutinee, state, e.args[0]->span);
            }
            const auto referent = borrowed_referent(e, scrutinee, state);
            freeze_guards(e, scrutinee);
            state.truncate_held(outer_held);
            auto held = state.held();
            std::optional<State> joined;
            std::optional<Value> value;
            const bool has_struct_pattern = std::any_of(
                e.arms.begin(), e.arms.end(), [](const auto& a) { return a->is_struct_pattern; });
            for (const auto& arm : e.arms) {
                if (!match_arm_possible(e, *arm, scrutinee, has_struct_pattern)) {
                    continue;
                }
                auto branch = state;
                if (referent) {
                    narrow(e, *arm, *referent, branch);
                }
                ++scope;
                for (size_t i = 0; i < arm->symbols.size(); ++i) {
                    if (arm->symbols[i] >= 0) {
                        auto payload = match_payload(e, *arm, i, scrutinee, branch);
                        store(branch, arm->symbols[i], arm->types[i], std::move(payload), scope,
                              arm->span);
                    }
                }
                prune(branch, liveness->arm(arm.get()));
                if (arm->guard) { // D649: reads / borrows only (E0313 refuses moves)
                    guard_expression(*arm, branch);
                }
                if (arm->body && !arm->expr) { // RF2.d.2 (D1068): a leaving block arm
                    leaving_arm(*arm->body, branch);
                    close(branch, scope, arm->symbols.data(), arm->symbols.size());
                    --scope;
                    branch.set_held(held);
                    branch.set_held_results(held_results);
                    joined = joined ? unite(std::move(*joined), branch) : std::move(branch);
                    continue;
                }
                // D1107: an `if` arm's straight-line statements run before its value, their
                // bindings in the arm scope (closed with the payload bindings below).
                std::vector<int> arm_locals = arm->symbols;
                if (arm->body) {
                    for (const auto& st : arm->body->statements) {
                        if (!st || !branch.reachable()) {
                            continue;
                        }
                        simple(*st, branch, held_results);
                        if (st->kind == Stmt::Binding && st->symbol >= 0) {
                            arm_locals.push_back(st->symbol);
                        }
                    }
                }
                auto result = expression(*arm->expr, branch);
                if (arm->terminates) { // D1107: a `never` call value leaves
                    branch.set_reachable(false);
                }
                // sp6f2: under the sparse engine the escape summary decides; a hit replays the
                // per-reference scan below (raising nothing = E9000).
                const bool scan = region_checks && branch.reachable() &&
                                  (!h_side() || escape_of(result.references).max_scope >= scope);
                for (const auto& reference : scan ? result.references.check() : no_loans()) {
                    auto origin =
                        root_scopes.find(loans.at(static_cast<size_t>(reference.loan)).path.root);
                    if (origin != root_scopes.end() && origin->second >= scope) {
                        source.fail("E0204",
                                    e.text.starts_with("if")
                                        ? "an `if` expression value cannot borrow a local of its "
                                          "arm"
                                        : "a match result cannot borrow an arm-local payload",
                                    arm->span);
                    }
                }
                if (scan && h_side()) {
                    throw std::logic_error(
                        "internal error: the replay of a match result check raised nothing");
                }
                close(branch, scope, arm_locals.data(), arm_locals.size());
                --scope;
                branch.set_held(held);
                branch.set_held_results(held_results);
                if (branch.reachable()) {
                    value = value ? unite(std::move(*value), result) : std::move(result);
                }
                joined = joined ? unite(std::move(*joined), branch) : std::move(branch);
            }
            if (!joined) {
                state.set_reachable(false);
                return unknown(e.type);
            }
            state = std::move(*joined);
            if (!value) {
                return unknown(e.type);
            }
            value->moves.insert(scrutinee.moves.begin(), scrutinee.moves.end());
            return std::move(*value);
        }
        case Expr::Name: {
            for (const auto& place : places(e, state)) {
                access(place, false, state, e.span);
            }
            if (!e.link_name.empty()) {
                // HX1.4 (H4.3): a module-level value is never copied out unless Copy (a
                // `let p = STATIC;` duplicated a noncopyable static and dropped the copy).
                if (!inspect && !e.type.copyable()) {
                    source.fail("E0205",
                                "a noncopyable static cannot be copied or moved out; borrow it "
                                "with `&`",
                                e.span);
                }
                return unknown(e.type);
            }
            if (e.symbol < 0 && e.type.integer()) {
                return unknown(e.type);
            }
            const auto* found = state.local(e.symbol);
            if (!found) {
                throw std::logic_error("internal error: missing local in borrow checking");
            }
            require_ready(*found, e.span);
            // R3d.6 facts hook (D282): a holder read keeps its loans live.
            if (borrow_facts_sink()) {
                for (const auto& reference : found->value.references.check()) {
                    for (const int id : reference.permits) {
                        const auto& loan = loans.at(static_cast<size_t>(id));
                        record_loan_use(source, loan.span, loan.mut, e.span);
                    }
                }
            }
            if (!inspect && !e.type.copyable()) {
                source.fail("E0205", "an existing noncopyable value requires explicit move",
                            e.span);
            }
            if (!inspect && generic_results.tracks(e.type) && !found->pending_results.empty()) {
                state.local_mut(e.symbol).pending_results.clear();
                found = state.local(e.symbol);
            }
            return found->value;
        }
        case Expr::Borrow: {
            Value value;
            const bool mut = e.type.form == Type::MutableReference;
            if (const Expr* pointer = raw_deref_pointer(*e.args[0])) {
                // H2.2c (D662): `&*p` / `&(*p).f` (unsafe) has no loan path of its own: the
                // reference borrows the pointer's place instead (scoped like `&p`, D660), so
                // it never outlives the pointer and the pointer is not reassigned meanwhile.
                // RF1.j (F-017): the pointer place is read once, so `&(*self.ptr).f` (the
                // receiver of `(*self.ptr).f.m()`) does not read `self` after its last use.
                const auto pointer_places = places(*pointer, state);
                for (const Expr* at = e.args[0].get(); at->kind != Expr::Dereference;
                     at = at->args[0].get()) {
                    if (at->kind == Expr::Index) {
                        expression(*at->args[1], state);
                    }
                }
                if (state.reachable()) {
                    // A shared loan on the pointer, even for `&mut *p`: the pointee's
                    // exclusivity is the unsafe block's contract, not the pointer binding's.
                    // CX-688: the loan anchors the pointee place a deref through the
                    // reference reaches (referent_path), exclusive for `&mut *p`.
                    for (const auto& place : pointer_places) {
                        const auto reference = borrow(e, place, false, state);
                        auto& loan = loans.at(static_cast<size_t>(reference.loan));
                        loan.anchor = true;
                        loan.anchor_mut = mut;
                        value.references.add(reference);
                    }
                }
                return value;
            }
            deref_carried.clear();
            auto paths = places(*e.args[0], state);
            for (auto place : paths) {
                std::optional<std::vector<Reference>> carried;
                if (e.args[0]->type.contains_borrow()) {
                    // R4b b7 (D745): `&t` of a ref struct also depends on the loans t carries
                    // (its permits + parents), so they stay live while the reference is.
                    carried = carried_references(state, place.path, {}, e.args[0]->type);
                    if (!carried) {
                        source.fail("E0902",
                                    "the loans this ref struct carries could not be "
                                    "identified",
                                    e.span);
                    }
                    for (const auto& reference : *carried) {
                        place.permits.merge(reference.permits);
                        add_parent(place, reference.loan);
                    }
                    // HX1.2 (D1000): the reference reaches through those loans (reads, and
                    // writes for `&mut t`), so a reborrow through a field (`&mut *t.f`) that is
                    // still live conflicts.
                    carried_access(*carried, mut, state, e.span);
                }
                auto reference = borrow(e, place, mut, state);
                if (carried) {
                    // t may die right after (its references pruned): the loan remembers them
                    // for a `from p.field` result (the union over every pass through here).
                    auto& slot = borrowed_carried[reference.loan];
                    for (const auto& inner : *carried) {
                        if (std::find(slot.begin(), slot.end(), inner) == slot.end()) {
                            slot.push_back(inner);
                        }
                    }
                    // D1031: a reborrow of a fresh arena place (`&mut *r`) carries the
                    // referent's loans itself, as `r` did: they stay live while it is.
                    if (recorded_carried(place.path.root, place.path.fields) ||
                        std::any_of(place.path.fields.begin(), place.path.fields.end(),
                                    fresh_field)) {
                        for (auto inner : *carried) {
                            inner.at.insert(inner.at.begin(), carried_loans);
                            value.references.add(inner);
                        }
                    }
                }
                value.references.add(reference);
            }
            deref_carried.clear();
            return value;
        }
        case Expr::RawAddress:
            // Spec 15 Raw memory rule 2 / D579: the place's move state is checked (moved or
            // partly moved -> E0201 / E0203 / E0206), but no loan is made and no live loan is
            // consulted, so `&raw` works under a live `&mut`. The pointer carries no reference.
            places(*e.args[0], state);
            return {};
        case Expr::Move: {
            const auto& operand = *e.args[0];
            const bool projected =
                generic_results.tracks(e.type) && operand.is_place &&
                (operand.kind == Expr::Dereference || operand.kind == Expr::Member);
            consume_next = projected;
            auto value = expression(operand, state, true);
            consume_next = false;
            if (generic_results.tracks(e.type) && !projected) {
                consume(places(operand, state), state);
            }
            if (!e.type.copyable()) {
                if (e.args[0]->kind == Expr::Member) {
                    move_field(e, value, state);
                    return value;
                }
                if (e.args[0]->kind == Expr::Index) {
                    // DF.1a (D-DF8): an element is borrowed or replaced, never moved out.
                    source.fail("E0206",
                                "cannot move out of an array or view element; borrow it "
                                "(`&a[i]`) or take it with `memory::replace(&mut a[i], v)` "
                                "(`slice::swap(view, i, j)` exchanges two elements)",
                                e.span);
                }
                if (e.args[0]->kind == Expr::Name && !e.args[0]->link_name.empty()) {
                    source.fail("E0205", "a static is never moved out; borrow it with `&`", e.span);
                }
                if (e.args[0]->kind != Expr::Name) {
                    source.fail("E0901", "partial moves of noncopyable places are not implemented",
                                e.span);
                }
                int id = e.args[0]->symbol;
                // DF.3b slice 6: a move conflicts with every live loan on the place, whatever
                // its type. Gating on `needs_cleanup()` let a generic body move a borrowed `T`
                // (T may be a drop type) and a ref struct carry `&mut` loans past the move.
                for (const auto& place : places(*e.args[0], state)) {
                    access(place, true, state, e.span);
                }
                state.local_mut(id).status = Local::Moved;
                state.local_mut(id).move_site = {e.span};
                record_move(source, e.span, e.args[0]->span); // R3d.5 facts hook (D260)
                state.local_mut(id).value.references.clear();
                value.moves.insert(id);
            }
            return value;
        }
        case Expr::Index:
            if (!inspect && !e.type.copyable()) {
                source.fail("E0205",
                            "a noncopyable array or view element cannot be copied out; borrow "
                            "it (`&a[i]`) or take it with `memory::replace(&mut a[i], v)`",
                            e.span);
            }
            if (!e.type.contains_borrow()) {
                for (const auto& place : places(e, state)) {
                    access(place, false, state, e.span);
                }
                return unknown(e.type);
            }
            if (!e.is_place) {
                // PF1.b (D1036): an element of an array value holds all of the array's loans.
                auto base = expression(*e.args[0], state);
                if (state.reachable()) {
                    expression(*e.args[1], state);
                }
                return projection(base, {}, e.type);
            }
            // PF1.b: an element place reads like a field: the array's loans (transparent).
            [[fallthrough]];
        case Expr::Dereference:
        case Expr::Member:
            if (!inspect && !e.type.copyable()) {
                source.fail(e.is_place ? "E0205" : "E0902",
                            "noncopyable field requires explicit `move` (`move x.field`), borrow "
                            "(`&x.field`), or struct destructuring",
                            e.span);
            }
            if (e.is_place) {
                // Consumed (a copy, or the operand of `move`): its obligations go with the value.
                // Evaluated once: a second walk would see a pruned reference (R4a.7).
                const bool take = std::exchange(consume_next, false) || !inspect;
                deref_carried.clear();
                const auto accessed = places(e, state);
                if (take && e.type.contains_obligation() && accessed.size() > 1) {
                    // Which referent the copy came from is unknown, so no obligation can be
                    // cleared: the same rule as `discharge` (D148).
                    for (const auto& place : accessed) {
                        const auto* local = local_find(state, place.path);
                        if (local &&
                            !project_results(local->pending_results, place.path.fields).empty()) {
                            source.fail("E0902", unidentified_referent, e.span);
                        }
                    }
                }
                std::optional<Value> result;
                for (const auto& place : accessed) {
                    access(place, false, state, e.span);
                    if (generic_results.tracks(e.type) || e.type.contains_borrow()) {
                        // A copy out of a reference parameter's referent starts fresh
                        // obligations; the referent's stay with the caller (D148).
                        // R4b b6: a borrowed field of a ref struct local copies its loans.
                        // D1031: a fresh arena place is no local's storage.
                        const bool fresh = recorded_carried(place.path.root, place.path.fields) ||
                                           std::any_of(place.path.fields.begin(),
                                                       place.path.fields.end(), fresh_field);
                        const auto* local = fresh ? nullptr : local_find(state, place.path);
                        // R4b b7: through a `&R` parameter, the field's carried loans (D745).
                        std::optional<std::vector<Reference>> carried;
                        if (e.type.contains_borrow() && !local) {
                            if (static_text_root(place.path.root)) {
                                std::vector<std::pair<Projection, Type::Form>> paths;
                                borrow_paths(e.type, {}, paths);
                                const Access text{
                                    {global_root(static_text_name), {}}, {}, false, true};
                                std::vector<Reference> static_refs;
                                for (const auto& [at, kind] : paths) {
                                    if (kind == Type::MutableReference) {
                                        continue;
                                    }
                                    auto r = borrow(e, text, false, state);
                                    r.at = at;
                                    static_refs.push_back(std::move(r));
                                }
                                carried = std::move(static_refs);
                            } else {
                                carried = carried_references(state, place.path, {}, e.type);
                            }
                        }
                        if (e.type.contains_borrow() && !carried &&
                            (!local || obligation_prefix(place.path.fields) != place.path.fields)) {
                            source.fail("E0902",
                                        "a borrowed field read through a reference is not "
                                        "supported yet",
                                        e.span);
                        }
                        auto projected =
                            local && obligation_prefix(place.path.fields) == place.path.fields
                                ? projection(local->value, place.path.fields, e.type)
                                : unknown(e.type);
                        if (carried) {
                            for (const auto& reference : *carried) {
                                projected.references.add(reference);
                            }
                        }
                        result =
                            result ? unite(std::move(*result), projected) : std::move(projected);
                    }
                }
                if (result) {
                    if (take && generic_results.tracks(e.type)) {
                        consume(accessed, state);
                    }
                    return std::move(*result);
                }
            } else {
                auto base = expression(*e.args[0], state);
                if (e.kind != Expr::Member) {
                    return unknown(e.type);
                }
                const Projection prefix{e.field_indices[0]};
                expand_toward(base.results, prefix, false);
                for (const auto& path : base.results) {
                    if (!within(path, prefix) && result_position(e.args[0]->type, path)) {
                        source.fail(
                            "E0301",
                            "field selection would discard an unhandled result in another field",
                            e.span);
                    }
                }
                for (const auto& path : base.results) {
                    if (!within(path, prefix) && abandon_path(e.args[0]->type, path)) {
                        std::string what = "field selection would drop a linear value in another "
                                           "field or the value itself";
                        what += linear_consume_hint(program, e.args[0]->type);
                        source.fail("E0208", what, e.span);
                    }
                }
                return projection(base, prefix, e.type);
            }
            return unknown(e.type);
        case Expr::Length:
            for (const auto& place : places(*e.args[0], state)) {
                access(place, false, state, e.span);
            }
            return unknown(e.type);
        case Expr::ArrayLiteral: {
            // PF1.b (D1036): an array of borrowed elements holds the join of their loans.
            Value joined = unknown(e.type);
            bool first = true;
            for (const auto& element : e.args) {
                auto item = expression(*element, state);
                if (!state.reachable()) {
                    break;
                }
                if (e.type.contains_borrow()) {
                    joined = first ? std::move(item) : unite(std::move(joined), item);
                    first = false;
                }
            }
            return joined;
        }
        case Expr::Subslice:
            return subslice(e, state);
        case Expr::ArrayRepeat:
            // The element is evaluated once (even for count 0) and copied; the count is constant.
            // PF1.b: every copy holds the element's loans.
            if (auto item = expression(*e.args[0], state); e.type.contains_borrow()) {
                return item;
            }
            return unknown(e.type);
        case Expr::Null: {
            Value value;
            value.terminal = false;
            value.absences.insert(0);
            set_tags(value, {}, {0});
            return value;
        }
        case Expr::Present: {
            auto payload = expression(*e.args[0], state);
            auto result = unknown(e.type);
            result.results.clear();
            embed(result, {optional_payload}, payload);
            result.moves = std::move(payload.moves);
            set_tags(result, {}, {1});
            refresh_presence(result, e.type);
            return result;
        }
        case Expr::OptionalTest:
            expression(*e.args[0], state, true);
            return unknown(e.type);
        case Expr::Call: {
            Value result = unknown(e.type);
            bool capture = registering_defer && registering_defer->expr.get() == &e;
            const auto effect =
                receiver_views && !capture ? receiver_views->task_effect(e) : TaskEffect::None;
            const int receiver = effect == TaskEffect::None ? -1 : borrowed_local(*e.args[0]);
            int spawned_task = -1;
            const ReceiverView* arg0_view = nullptr;
            if (receiver_views && e.dyn_slot == -1 && !e.args.empty() && e.args[0] &&
                e.args[0]->type.reference() && e.args[0]->type.element &&
                !e.args[0]->type.element->contains_borrow() &&
                !e.args[0]->type.element->contains_result()) {
                const Function* callee = nullptr;
                size_t callee_unit = SIZE_MAX;
                if (e.instance_call && e.instance_call->generic) {
                    callee = e.instance_call->generic;
                    if (const auto u = receiver_views->unit_of.find(callee);
                        u != receiver_views->unit_of.end()) {
                        callee_unit = u->second;
                    }
                } else if (!e.link_name.empty()) {
                    if (const auto found = receiver_views->by_link.find(e.link_name);
                        found != receiver_views->by_link.end()) {
                        callee_unit = found->second.first;
                        callee = found->second.second;
                    }
                }
                if (callee && callee_unit != SIZE_MAX) {
                    const ReceiverView& candidate = (callee_unit == current_unit)
                                                        ? callee->inferred_receiver_view
                                                        : callee->exported_receiver_view;
                    // F4: a borrowed result `from self` holds the view's loans; a view with no
                    // field (the result reached through a global, say) would leave it none.
                    if (candidate.active && !(e.borrow_source == 0 && e.type.contains_borrow() &&
                                              candidate.entries.empty())) {
                        arg0_view = &candidate;
                    }
                }
            }
            // F4: a `&mut` result `from self` may lie behind any field the view reads, not only
            // its exclusive ones: `&mut *self.ptr.add(i)` reads `ptr` shared. Its view loans are
            // all exclusive, or the result would hold no `&mut` loan at all.
            const bool view_all_exclusive =
                arg0_view && e.borrow_source == 0 && e.type.contains_mutable_borrow();
            std::vector<Value> arguments;
            std::optional<Value> spawned; // R8.3: a `Scope.start` closure argument
            Value returned_input;
            LoanSet more_input_refs;
            LoanSet fresh_carried;
            bool more_absences = false;
            // `&mut` arguments into result-bearing storage, reinstated once the call runs (D149).
            std::vector<std::pair<Path, const Type*>> replaced;
            // SA.12 (D-C314): a `T from d` store-plan result of a borrow-carrying T (the old
            // value of `*d`, as D775's `replace`); per argument its stored / dest loans.
            const bool store_borrows = e.store_result && e.type.contains_borrow();
            std::vector<LoanSet> store_sources, store_dests;
            if (e.store_into) {
                store_sources.resize(e.args.size());
                store_dests.resize(e.args.size());
            }
            // D1123 (two-phase reborrow): a `&mut` local or field reborrow argument is reserved
            // while the later arguments run (a shared loan on its places: reads pass, writes and
            // `&mut` borrows of them are E0202) and activated before the call (its exclusive loan
            // checked against everything live then, the later arguments' loans included). Held
            // entries: [start, own) the argument's own temporaries, [own, end) the reservation.
            struct Reserved {
                size_t start, own, end;
                Value reborrow;
                std::vector<Access> places;
                Span span;
                const Expr* site;
            };
            std::vector<Reserved> reserved;
            for (size_t step = 0; step < e.args.size(); ++step) {
                // c7 slice 4: `operands_first` evaluates the arguments after the first, then the
                // first.
                const size_t argument_index =
                    e.operands_first && e.args.size() > 1 ? (step + 1) % e.args.size() : step;
                const auto& arg = e.args[argument_index];
                size_t argument_start = state.held().size();
                int source_local = -1;
                Value argument;
                // R4b b6 fix: a `&mut` field of a local ref struct (`g(c.p)`) is reborrowed like a
                // `&mut` local, not moved out (a partial move).
                const Expr* reborrow_root = nullptr;
                bool through_deref = false;
                if (arg->type.form == Type::MutableReference) {
                    if (arg->kind == Expr::Name) {
                        reborrow_root = arg.get();
                    } else if (arg->kind == Expr::Dereference && arg->is_place &&
                               arg->type.interface_reference() &&
                               arg->args[0]->kind == Expr::Name) {
                        // R9: `*r` of `r: &mut &mut I` (a receiver through an `if let` binding
                        // of an optional interface reference) reborrows like `r` itself.
                        if (arg->args[0]->link_name.empty()) {
                            reborrow_root = arg->args[0].get();
                        }
                    } else if (arg->kind == Expr::Member && arg->is_place) {
                        const Expr* base = arg.get();
                        while ((base->kind == Expr::Member && base->is_place) ||
                               (base->kind == Expr::Dereference && base->is_place &&
                                base->mutable_place &&
                                (base->args[0]->type.form == Type::MutableReference ||
                                 base->args[0]->type.form == Type::Owner))) {
                            if (base->kind == Expr::Dereference) {
                                through_deref = true;
                            }
                            base = base->args[0].get();
                        }
                        if (base->kind == Expr::Name && base->link_name.empty()) {
                            reborrow_root = base;
                        }
                    }
                }
                if (reborrow_root) {
                    auto value = expression(*arg, state, true);
                    const bool two_phase = argument_index + 1 < e.args.size() &&
                                           !e.operands_first && !capture && !e.store_into &&
                                           !e.scoped_spawn && arg->kind != Expr::Dereference &&
                                           !through_deref;
                    const size_t own_end = state.held().size();
                    // Review 1 (D1123): the reborrowed reference's own path (`f`, `c.p`) is
                    // accessed exclusively too: a loan of the reference or of the ref struct
                    // holding it (`&c`, `getn(&c)`) reads through it, so it conflicts with the
                    // `&mut` both before the reborrow and, for a reservation, at activation.
                    std::optional<Access> holder;
                    if (arg->kind != Expr::Dereference) {
                        if (through_deref) {
                            for (auto hp : this->places(*arg, state)) {
                                hp.mut = true;
                                hp.held_limit = argument_start;
                                access(hp, true, state, arg->span, arg.get());
                            }
                        } else {
                            std::vector<const Expr*> chain;
                            for (const Expr* at = arg.get(); at->kind == Expr::Member;
                                 at = at->args[0].get()) {
                                chain.push_back(at);
                            }
                            Path path{local_root(reborrow_root->symbol), {}};
                            for (auto at = chain.rbegin();
                                 at != chain.rend() && !(*at)->union_member; ++at) {
                                path.fields.push_back((*at)->field_indices[0]);
                            }
                            holder = Access{std::move(path), {}, true, true};
                            holder->held_limit = argument_start;
                            access(*holder, true, state, arg->span, arg.get());
                        }
                    }
                    std::vector<Access> places;
                    Value reservation;
                    Value reborrow;
                    const LoanSet value_refs = value.references.def();
                    for (const auto& reference : value_refs) {
                        if (!reference.at.empty() && reference.at[0] == carried_loans) {
                            // D1031: the referent's loans ride on the reborrow unchanged.
                            reborrow.references.add(reference);
                            continue;
                        }
                        const auto& loan = loans.at(static_cast<size_t>(reference.loan));
                        if (argument_index == 0 && arg0_view) {
                            const Path base_path = referent_path(loan, reference.loan);
                            const bool base_mut = referent_mut(loan);
                            for (const auto& entry : arg0_view->entries) {
                                const bool exclusive = entry.exclusive || view_all_exclusive;
                                Access place{base_path, reference.permits, exclusive && base_mut,
                                             value_refs.size() == 1};
                                place.path.fields.insert(place.path.fields.end(),
                                                         entry.field_indices.begin(),
                                                         entry.field_indices.end());
                                add_parent(place, reference.loan);
                                place.ignore_local = reborrow_root->symbol;
                                place.held_limit = argument_start;
                                const auto taken = borrow(*arg, place, exclusive, state);
                                reborrow.references.add(taken);
                                if (two_phase && exclusive) {
                                    reservation.references.add(
                                        borrow(*arg, place, false, state, false));
                                    places.push_back(std::move(place));
                                } else if (two_phase) {
                                    // F4 verifier: a field the callee only reads stays shared
                                    // borrowed while the later arguments run (no `&mut` / move).
                                    reservation.references.add(taken);
                                }
                            }
                            continue;
                        }
                        // CX-688: `let s = &mut *p; f(s)` reborrows the anchor's pointee.
                        Access place{referent_path(loan, reference.loan), reference.permits,
                                     referent_mut(loan), value_refs.size() == 1};
                        add_parent(place, reference.loan);
                        place.ignore_local = reborrow_root->symbol;
                        place.held_limit = argument_start;
                        reborrow.references.add(borrow(*arg, place, true, state));
                        if (two_phase) {
                            reservation.references.add(borrow(*arg, place, false, state, false));
                            places.push_back(std::move(place));
                        }
                    }
                    if (two_phase && !places.empty()) {
                        retain(state, reservation);
                        if (holder) {
                            places.push_back(std::move(*holder));
                        }
                        reserved.push_back({argument_start, own_end, state.held().size(), reborrow,
                                            std::move(places), arg->span, arg.get()});
                    } else {
                        retain(state, reborrow);
                    }
                    argument = std::move(reborrow);
                    source_local = reborrow_root->symbol;
                } else if (argument_index == 0 && arg->kind == Expr::Borrow && !arg->args.empty() &&
                           arg->args[0] && !raw_deref_pointer(*arg->args[0]) &&
                           (arg0_view || (arg->type.form == Type::MutableReference &&
                                          autoref_two_phase(e, *arg, capture)))) {
                    // F4 review: an autoref `&mut p` receiver (`p.at(p.count - 1)`,
                    // `p.bump(p.count)`) is reserved while the later arguments run and activated
                    // at the call, as a `&mut` local reborrow is (D1123).
                    const bool two_phase = arg->type.form == Type::MutableReference &&
                                           autoref_two_phase(e, *arg, capture);
                    static const std::vector<ReceiverViewEntry> whole_view{
                        ReceiverViewEntry{{}, {}, true, {}}};
                    const auto& entries = arg0_view ? arg0_view->entries : whole_view;
                    deref_carried.clear();
                    const auto base_paths = places(*arg->args[0], state);
                    const size_t own_end = state.held().size();
                    std::vector<Access> reserve_places;
                    Value reservation;
                    for (const auto& base_place : base_paths) {
                        for (const auto& entry : entries) {
                            Access fp = base_place;
                            fp.path.fields.insert(fp.path.fields.end(), entry.field_indices.begin(),
                                                  entry.field_indices.end());
                            fp.mut = entry.exclusive || view_all_exclusive || !arg0_view;
                            const auto taken = borrow(*arg, fp, fp.mut, state);
                            argument.references.add(taken);
                            if (two_phase && fp.mut) {
                                reservation.references.add(borrow(*arg, fp, false, state, false));
                                fp.held_limit = argument_start;
                                reserve_places.push_back(std::move(fp));
                            } else if (two_phase) {
                                // F4 verifier: a field the callee only reads stays shared
                                // borrowed while the later arguments run (no `&mut` / move).
                                reservation.references.add(taken);
                            }
                        }
                    }
                    deref_carried.clear();
                    if (!reserve_places.empty()) {
                        retain(state, reservation);
                        reserved.push_back({argument_start, own_end, state.held().size(), argument,
                                            std::move(reserve_places), arg->span, arg.get()});
                    } else {
                        retain(state, argument);
                    }
                } else if (argument_index == 0 && arg0_view &&
                           arg->type.form == Type::SharedReference) {
                    auto value = expression(*arg, state, true);
                    Value narrowed = unknown(arg->type);
                    const LoanSet value_refs = value.references.def();
                    const int ignore_sym =
                        (arg->kind == Expr::Name && arg->link_name.empty()) ? arg->symbol : -1;
                    for (const auto& reference : value_refs) {
                        if (!reference.at.empty() && reference.at[0] == carried_loans) {
                            narrowed.references.add(reference);
                            continue;
                        }
                        const auto& loan = loans.at(static_cast<size_t>(reference.loan));
                        const Path base_path = referent_path(loan, reference.loan);
                        for (const auto& entry : arg0_view->entries) {
                            Access place{base_path, reference.permits, false,
                                         value_refs.size() == 1};
                            place.path.fields.insert(place.path.fields.end(),
                                                     entry.field_indices.begin(),
                                                     entry.field_indices.end());
                            add_parent(place, reference.loan);
                            place.ignore_local = ignore_sym;
                            place.held_limit = argument_start;
                            narrowed.references.add(borrow(*arg, place, false, state));
                        }
                    }
                    retain(state, narrowed);
                    argument = std::move(narrowed);
                    source_local = ignore_sym;
                } else {
                    argument = expression(*arg, state);
                }
                if (!state.reachable()) {
                    return result;
                }
                // Callees may exercise the entire declared capability. A moved parent
                // reference cannot bypass a still-live reborrow in the caller.
                for (const auto& reference : argument.references.def()) {
                    const auto& loan = loans.at(static_cast<size_t>(reference.loan));
                    const auto& argument_type = reference_type(arg->type, reference.at);
                    if (argument_type.form == Type::MutableReference) {
                        if (auto parameter = whole_parameter(loan.path, *argument_type.element)) {
                            ReplacementCall edge{e.link_name, argument_index, *parameter,
                                                 arg->span};
                            if (!cancellation && replacement_edges.insert(edge).second) {
                                function.replacement_calls.push_back(std::move(edge));
                            }
                        }
                    }
                    Access place{referent_path(loan, reference.loan), reference.permits,
                                 referent_mut(loan), certain_reference(argument, reference)};
                    add_parent(place, reference.loan);
                    // Alternatives of this one argument are mutually exclusive, not
                    // simultaneous loans. Earlier arguments and all other holders remain active.
                    place.ignore_local = source_local;
                    place.held_limit = argument_start;
                    access(place, referent_mut(loan), state, arg->span);
                    if (argument_type.form == Type::MutableReference && !state.pending().empty() &&
                        effect != TaskEffect::Spawn && effect != TaskEffect::Run &&
                        place.path.root.is_local() &&
                        program.is_lang_item(LangItem::LocalExecutor, *argument_type.element)) {
                        update_registrations(state, place.path.root.symbol(),
                                             Local::unknown_executor);
                    }
                    if (argument_type.form == Type::MutableReference &&
                        generic_results.may_store_result(*argument_type.element)) {
                        // The callee may overwrite the referent: a result still pending under it
                        // would be lost, as with a direct store through the reference (D149).
                        const auto* owner = local_find(state, place.path);
                        if (owner && owner->task_executor == Local::idle && place.certain &&
                            place.path.fields.empty() && reference.at.empty() &&
                            borrowed_local(*arg) == place.path.root.symbol()) {
                            if (effect == TaskEffect::Take && argument_index == 0) {
                                // The sealed method returns the old output, leaving null.
                                // The call result carries its own ordinary obligation.
                                auto& slot = state.local_mut(place.path.root.symbol());
                                slot.pending_results.clear();
                                slot.value.results.clear();
                                continue;
                            }
                            if (effect == TaskEffect::Spawn && argument_index == 1 &&
                                receiver >= 0) {
                                spawned_task = place.path.root.symbol();
                            }
                        }
                        if (owner) {
                            const auto pending = project_results(
                                owner->pending_results, obligation_prefix(place.path.fields));
                            if (any_result(*argument_type.element, pending)) {
                                source.fail(
                                    "E0301",
                                    "a result may be overwritten by the callee before it is "
                                    "handled or discarded",
                                    arg->span);
                            }
                            abandon_paths(*argument_type.element, pending);
                        }
                        if (capture && !argument_type.element->contains_result()) {
                            generic_results.abandon(*argument_type.element);
                            continue;
                        }
                        replaced.emplace_back(place.path, argument_type.element.get());
                    }
                }
                result.moves.insert(argument.moves.begin(), argument.moves.end());
                if (e.borrow_source == argument_index) {
                    returned_input = argument;
                }
                if (e.store_into) {
                    for (const auto& entry : *e.store_into) {
                        if (entry.dest == argument_index) {
                            store_dests[argument_index] = argument.references.def();
                        }
                        for (const auto& from : entry.sources) {
                            if (from.index == argument_index &&
                                e.args[entry.dest]->type.element->contains_borrow()) {
                                store_sources[argument_index].merge(
                                    store_source_loans(*arg, from.kind, argument, state));
                            }
                        }
                    }
                }
                // R4-14 (D949): the result also carries every further listed input's loans.
                if (e.borrow_sources_more &&
                    std::find(e.borrow_sources_more->begin(), e.borrow_sources_more->end(),
                              argument_index) != e.borrow_sources_more->end()) {
                    more_input_refs.merge(argument.references.def());
                    more_absences = more_absences || !argument.absences.empty();
                }
                // R8.3: S1 + the S2 hold also cover a deferred `Scope.start` (it runs at the end
                // of its block, and the closure still borrows only what outlives the join).
                // R4-5 slice 3 (D1032): the moved value's loans ride on the fresh result.
                if (e.fresh_loan && argument_index == 1) {
                    fresh_carried = argument.references.def();
                }
                // D1034: `list.get(i)` carries every loan the list holds (root placement).
                if (e.carried_view && argument_index == 0) {
                    for (const auto& reference : argument.references.def()) {
                        const auto loan_path = loans.at(static_cast<size_t>(reference.loan)).path;
                        // The receiver's borrow remembers what the list held when it was
                        // taken (D745); the list local itself may be pruned right after.
                        std::optional<std::vector<Reference>> held;
                        if (auto found = borrowed_carried.find(reference.loan);
                            found != borrowed_carried.end()) {
                            held = found->second;
                        } else {
                            held = carried_references(state, loan_path, {}, *arg->type.element);
                        }
                        if (!held) {
                            source.fail("E0902",
                                        "the loans this list holds could not be identified; "
                                        "call `get` on a list local",
                                        arg->span);
                        }
                        for (const auto& inner : *held) {
                            fresh_carried.insert(inner);
                        }
                    }
                }
                if (e.scoped_spawn && argument_index == 1) {
                    scoped_spawn_scan(argument.references.check(), arg->span);
                    spawned = argument;
                    spawned->moves.clear();
                }
                if (capture) {
                    // sp6f2: sparse -> the escape summary's temporary flags decide; a hit replays
                    // the per-reference scan (raising nothing = E9000).
                    const bool scan = region_checks && (!h_side() || [&] {
                                          const auto summary = escape_of(argument.references);
                                          return summary.temp_resource || summary.temp_root;
                                      }());
                    if (scan && h_side()) {
                        defer_scan(argument.references.check(), arg->span);
                        throw std::logic_error(
                            "internal error: the replay of a defer check raised nothing");
                    }
                    defer_scan(scan ? argument.references.check() : no_loans(), arg->span);
                    argument.moves.clear();
                    arguments.push_back(std::move(argument));
                }
            }
            // D1123: activate the reserved reborrows, the last first (each held range stays put).
            for (auto at = reserved.rbegin(); at != reserved.rend(); ++at) {
                const auto& held = state.held();
                std::vector<Held> own(held.begin() + static_cast<ptrdiff_t>(at->start),
                                      held.begin() + static_cast<ptrdiff_t>(at->own));
                std::vector<Held> tail(held.begin() + static_cast<ptrdiff_t>(at->end), held.end());
                state.truncate_held(at->start);
                state.append_held(tail.begin(), tail.end());
                for (auto& place : at->places) { // the referents, then the holder path
                    place.held_limit.reset();
                    access(place, true, state, at->span, at->site);
                }
                state.truncate_held(at->start);
                state.append_held(std::make_move_iterator(own.begin()),
                                  std::make_move_iterator(own.end()));
                retain(state, at->reborrow);
                state.append_held(std::make_move_iterator(tail.begin()),
                                  std::make_move_iterator(tail.end()));
            }
            // R8.3 (S2): the closure's loans stay live until the scope body ends (the scope
            // joins after it), held like a deferred call's arguments at the body's outermost
            // scope; a later conflicting use of the place in the body is a borrow error.
            if (spawned && !spawned->references.empty()) {
                auto& site = spawn_sites[&e];
                if (!site) {
                    site = make_stmt();
                }
                Value held = std::move(*spawned);
                // One hold per call site (a loop re-runs it): unite with the earlier one.
                for (const auto& action : state.deferred()) {
                    if (action.site == site.get() && !action.arguments.empty()) {
                        held = unite(std::move(held), action.arguments[0]);
                    }
                }
                state.drop_deferred_if(
                    [&](const Deferred& action) { return action.site == site.get(); });
                note_holder(held.references, RefRegions::kDeferred, NoteSite::defer);
                std::vector<Value> holding;
                holding.push_back(std::move(held));
                state.defer({site.get(), 0, std::move(holding)});
            }
            if (capture) {
                if (!replaced.empty()) {
                    // It would store a result at scope exit, where nothing can handle it.
                    source.fail("E0902",
                                "a deferred call cannot take '&mut' to result-bearing storage",
                                e.span);
                }
                for (const auto& argument : arguments) {
                    note_holder(argument.references, RefRegions::kDeferred, NoteSite::defer);
                }
                state.defer({registering_defer, scope, std::move(arguments)});
            } else {
                for (const auto& [path, referent] : replaced) {
                    reinstate(path, *referent, state);
                }
                if (spawned_task >= 0) {
                    // A failed spawn on an idle slot leaves it idle. Either way
                    // no other executor can subsequently publish an output.
                    state.local_mut(spawned_task).task_executor = receiver;
                } else if (effect == TaskEffect::Run && receiver >= 0) {
                    update_registrations(state, receiver, Local::idle);
                }
            }
            // Position-independent: a deferred replace is checked at registration too, since
            // the scope-exit run checks nothing (a loan on a scope local would dangle).
            LoanSet result_stored;
            if (e.store_into) {
                result_stored = store_call(e, store_sources, store_dests, state);
            }
            // A generic `from` contract (including a carried Self.Item) may instantiate to a
            // plain value. Only a result with borrow paths needs loans from the argument.
            if (e.borrow_source && !capture && e.type.contains_borrow()) {
                if (!returned_origins.contains(&e) &&
                    returned_origins.size() >= split_origin_span - 1) { // carried_use_origin
                    source.fail("E0002", "a function exceeds 2^61 returned-borrow origins", e.span);
                }
                auto [origin, inserted] = returned_origins.try_emplace(&e, returned_origins.size());
                (void)inserted;
                const size_t projection = returned_projection - origin->second;
                // DF.3c slice 4 (K16c): a `from p.field` result through a reference on an
                // exclusive loan of the field takes a split origin (disjoint per call).
                const bool split_call =
                    (!e.borrow_field.empty() || e.borrow_carried || store_borrows) &&
                    !e.fresh_loan && e.args[*e.borrow_source]->type.reference();
                std::vector<std::pair<Projection, Type::Form>> paths;
                borrow_paths(e.type, {}, paths);
                LoanSet returned_input_refs = returned_input.references.def();
                // D770: a carried `Self.X` result is a `from self.field` with an empty field path.
                const bool from_field =
                    !e.borrow_field.empty() || e.borrow_carried || store_borrows;
                if (from_field) {
                    returned_input_refs = field_references(e, returned_input_refs, state);
                }
                // The callee may return the value it just stored (`return *d`, safe code), so a
                // `T from d` result also holds the loans stored into `*d`, not only the old ones.
                if (store_borrows) {
                    returned_input_refs.merge(result_stored);
                }
                returned_input_refs.merge(more_input_refs);
                for (const auto& reference : returned_input_refs) {
                    // Copy the loan before borrow() can grow and reallocate the loan table.
                    const auto loan = loans.at(static_cast<size_t>(reference.loan));
                    Access place{referent_path(loan, reference.loan), reference.permits,
                                 referent_mut(loan),
                                 returned_input_refs.size() == 1 &&
                                     returned_input.absences.empty() && !more_absences};
                    add_parent(place, reference.loan);
                    const size_t at_origin = split_call && referent_mut(loan)
                                                 ? split_projection - origin->second
                                                 : projection;
                    if (std::find(place.path.fields.begin(), place.path.fields.end(), at_origin) !=
                        place.path.fields.end()) {
                        source.fail(
                            "E0902",
                            "loop-carried returned-borrow origin requires a more precise analysis",
                            e.span);
                    }
                    const size_t tail_origin =
                        e.fresh_loan ? fresh_origin + origin->second : at_origin;
                    if (e.fresh_loan) {
                        place.mut = true;
                    }
                    // R4b b7: a `from p.field` result borrows what the field carries, not the
                    // argument's own loan, so the output's conflict check ignores that loan (a
                    // `&R` parameter's reborrow `self` overlaps its carried loans' paths); the
                    // result's permits stay without it, so it does not keep the argument live.
                    Access checked = place;
                    if (from_field) {
                        for (const auto& input : returned_input.references.def()) {
                            checked.permits.merge(input.permits);
                        }
                    }
                    const size_t base_fields = place.path.fields.size();
                    const size_t checked_base = checked.path.fields.size();
                    for (const auto& [at, kind] : paths) {
                        if (kind == Type::MutableReference && !referent_mut(loan) &&
                            !e.fresh_loan) {
                            continue;
                        }
                        place.path.fields.resize(base_fields);
                        checked.path.fields.resize(checked_base);
                        place.path.fields.push_back(tail_origin);
                        checked.path.fields.push_back(tail_origin);
                        if (!e.fresh_loan && !at.empty()) {
                            place.path.fields.insert(place.path.fields.end(), at.begin(), at.end());
                            checked.path.fields.insert(checked.path.fields.end(), at.begin(),
                                                       at.end());
                        }
                        if (from_field) {
                            if (split_call && !store_borrows && kind == Type::MutableReference &&
                                referent_mut(loan)) {
                                if (const auto site_it = identities.find(&e);
                                    site_it != identities.end()) {
                                    if (const auto own = site_it->second.find({place.path, true});
                                        own != site_it->second.end()) {
                                        checked.permits.insert(own->second);
                                    }
                                }
                            }
                            access(checked, kind == Type::MutableReference, state, e.span, &e);
                        }
                        auto output =
                            borrow(e, place, kind == Type::MutableReference, state, !from_field);
                        output.at = at;
                        if (!e.fresh_loan) {
                            auto [slot, added] =
                                returned_input_of.try_emplace(output.loan, reference.loan);
                            if (!added && slot->second != reference.loan) {
                                slot->second = -1;
                            }
                        }
                        result.references.add(output);
                    }
                }
                // R4-5 slice 3 (D1031 / D1032): a sealed create's fresh referent is no tracked
                // place, so the loans the moved value carries sit on the result at the carried
                // position {result position, carried_loans, value position..}: they stay live
                // (and escape-checked) as long as the result, and `*r` reads them back.
                if (e.fresh_loan) {
                    for (const auto& [at, kind] : paths) {
                        if (kind != Type::MutableReference) {
                            continue;
                        }
                        for (auto carried : fresh_carried) {
                            Projection position = at;
                            position.push_back(carried_loans);
                            position.insert(position.end(), carried.at.begin(), carried.at.end());
                            carried.at = std::move(position);
                            result.references.add(carried);
                        }
                    }
                }
                // D1034: a `get` result's referent (a list element) carries the list's loans,
                // each at every borrow position of the element (the list is opaque: which
                // element holds which loan is unknown).
                if (e.carried_view) {
                    for (const auto& [at, kind] : paths) {
                        const Type& element = *reference_type(e.type, at).element;
                        std::vector<std::pair<Projection, Type::Form>> inside;
                        borrow_paths(element, {}, inside);
                        for (const auto& [below, inner_kind] : inside) {
                            (void)inner_kind;
                            for (auto carried : fresh_carried) {
                                Projection position = at;
                                position.push_back(carried_loans);
                                position.insert(position.end(), below.begin(), below.end());
                                carried.at = std::move(position);
                                result.references.add(carried);
                            }
                        }
                    }
                }
                if (sparse_fault() == Fault::lost) {
                    result.references = {}; // test hook: the result's loans are lost
                }
                const bool was_reachable = state.reachable();
                unsigned missing = 0;
                const bool exists = available(e.type, result, {}, &missing);
                // F3: a borrowed result with no loan is an impossible value, so the path ends.
                // Reached from a live local (a borrow-carrying one, or `&x`), that means its
                // loans were lost (a missed referent, a wrong prune, a receiver view too narrow
                // for the result, F4): ending the path here would silently stop checking the
                // rest of the body, so it is an internal error instead. F4 review: a variant
                // whose borrowed payload lost its loans (`Optional<&T>`'s some, a ref enum's)
                // is pruned the same way, leaving its branch unchecked. An input with no loan
                // at all (`pass(o)` of a null `o`), or a `&mut` payload with no `&mut` input
                // (`Context.from_waker(&w)`'s `hook`), is the precise case, not a loss.
                const auto input_mut = [&] {
                    const auto mut_loan = [&](const Reference& reference) {
                        return referent_mut(loans.at(static_cast<size_t>(reference.loan)));
                    };
                    const LoanSet input_refs = returned_input.references.def();
                    return std::any_of(input_refs.begin(), input_refs.end(), mut_loan) ||
                           std::any_of(more_input_refs.begin(), more_input_refs.end(), mut_loan);
                };
                const bool lost_variant = (missing & missing_shared) != 0 ||
                                          ((missing & missing_mut) != 0 && input_mut());
                if ((!exists || lost_variant) && was_reachable &&
                    (!returned_input.references.empty() || !more_input_refs.empty())) {
                    if (const Expr* root = borrow_source_local(e)) {
                        source.fail("E9000",
                                    "internal error: borrowed result of a call through '" +
                                        root->text + "' has no loan" +
                                        (exists ? " in one of its variants" : "") + " in '" +
                                        function.name +
                                        "' (the rest of the body would go unchecked)",
                                    e.span);
                    }
                }
                state.set_reachable(exists);
                refresh_presence(result, e.type);
                filter_results(result);
            } else if (!e.borrow_source && !capture && !e.store_result &&
                       e.type.contains_borrow() && state.reachable()) {
                // RF1.c (D1029): a borrowed result with no borrowed input holds only static
                // data (the callee's verify_return, D776): a shared static-text loan, so a
                // bound `Slice<u8>` result is a live reference.
                std::vector<std::pair<Projection, Type::Form>> paths;
                borrow_paths(e.type, {}, paths);
                const Access text{{global_root(static_text_name), {}}, {}, false, true};
                for (const auto& [at, kind] : paths) {
                    if (kind == Type::MutableReference) {
                        continue;
                    }
                    auto output = borrow(e, text, false, state);
                    output.at = at;
                    result.references.add(output);
                }
            }
            return result;
        }
        case Expr::Initializer:
        case Expr::Variant: {
            auto result = unknown(e.type);
            result.results.clear();
            for (size_t i = 0; i < e.args.size(); ++i) {
                auto value = expression(*e.args[i], state);
                result.moves.insert(value.moves.begin(), value.moves.end());
                Projection prefix;
                if (e.kind == Expr::Variant) {
                    prefix.push_back(static_cast<size_t>(e.symbol));
                }
                prefix.push_back(e.field_indices[i]);
                embed(result, prefix, value);
            }
            if (e.kind == Expr::Variant) {
                set_tags(result, {}, {static_cast<size_t>(e.symbol)});
            }
            // DF.4a: a literal of a linear root type opens its own obligation (spec 9 Linear).
            if (e.type.form == Type::Result ||
                (e.type.form == Type::Named && e.type.traits && e.type.traits->linear_root)) {
                result.results.insert(Projection{});
            }
            return result;
        }
        case Expr::Binary:
            if (e.text == "??" || e.text == "&&" || e.text == "||") {
                size_t held = state.held().size();
                auto held_results = state.held_results();
                auto left = expression(*e.args[0], state);
                if (!state.reachable()) {
                    return unknown(e.type);
                }
                if (e.text == "??" && !left.absences.contains(0)) {
                    return projection(left, {optional_payload}, e.type);
                }
                if (e.text != "??" && e.args[0]->constant &&
                    ((e.text == "&&" && !*e.args[0]->constant) ||
                     (e.text == "||" && *e.args[0]->constant))) {
                    auto result = unknown(e.type);
                    result.moves = std::move(left.moves);
                    return result;
                }
                State right_state = state;
                right_state.truncate_held(held);
                if (e.text == "??") {
                    // This branch proves absence, so the left operand holds no result payload.
                    right_state.set_held_results(held_results);
                }
                std::vector<int> right_pruned;
                auto outer_log = std::exchange(prune_log, &right_pruned);
                auto right = [&] {
                    struct Restore {
                        std::vector<int>*& slot;
                        std::vector<int>* saved;
                        ~Restore() {
                            slot = saved;
                        }
                    } restore{prune_log, outer_log};
                    return expression(*e.args[1], right_state);
                }();
                if (outer_log) { // a nested operand's drops are drops of the enclosing one too
                    outer_log->insert(outer_log->end(), right_pruned.begin(), right_pruned.end());
                }
                right.moves.insert(left.moves.begin(), left.moves.end());
                if (e.text == "??") {
                    auto payload = projection(left, {optional_payload}, e.type);
                    if (!left.present()) {
                        state = std::move(right_state);
                        return right;
                    }
                    if (!left.absences.contains(0)) {
                        return payload;
                    }
                    if (!right_state.reachable()) {
                        return payload;
                    }
                    right_state.touch_all(right_pruned.begin(), right_pruned.end());
                    state = unite(std::move(state), right_state);
                    return unite(std::move(payload), right);
                }
                if (!right_state.reachable()) {
                    if (e.args[0]->constant) {
                        state = std::move(right_state);
                    }
                    auto result = unknown(e.type);
                    result.moves = std::move(left.moves);
                    return result;
                }
                right_state.touch_all(right_pruned.begin(), right_pruned.end());
                state = unite(std::move(state), right_state);
                auto result = unknown(e.type);
                result.moves = std::move(right.moves);
                return result;
            }
            [[fallthrough]];
        default: {
            // R4d d1: `&T` -> `&I` keeps the operand's loans (the fat ref is the same borrow).
            // d4 slice 3 (D753): `own Env` -> `own Fn(..)` moves its operand in the same way.
            if (e.kind == Expr::Cast && (e.type.interface_reference() || e.type.owned_closure())) {
                return expression(*e.args[0], state);
            }
            Value result = unknown(e.type);
            // An operand-less intrinsic with a borrowed result (`reflect::type_name<T>()`,
            // `reflect_descriptor<T>()`: compiler-emitted text) can view only static data: a
            // shared static-text loan like a text literal's (D427) or RF1.c's no-input call
            // result. With no loan, a `from` call on it (`strip(type_name<T>())`) had a
            // loan-less borrowed result, so F3 pruned its `some` edge and the `if let` body
            // went unchecked (a missing `move` there reached lowering as E9000).
            // `reflect_field_annotation<T, A>(index)` / `reflect_variant_annotation<E, A>(tag)`
            // take only a plain index and also return compiler-emitted static data (an
            // annotation value such as `json::typed::Member { name: StringView }`): same loan;
            // the index operand is evaluated like any value.
            const bool static_annotation =
                e.kind == Expr::PointerMethod &&
                (e.text == "reflect_field_annotation" || e.text == "reflect_variant_annotation");
            if (e.kind == Expr::PointerMethod && (e.args.empty() || static_annotation) &&
                e.type.contains_borrow()) {
                for (const auto& arg : e.args) {
                    auto value = expression(*arg, state);
                    result.moves.insert(value.moves.begin(), value.moves.end());
                }
                std::vector<std::pair<Projection, Type::Form>> paths;
                borrow_paths(e.type, {}, paths);
                const Access text{{global_root(static_text_name), {}}, {}, false, true};
                for (const auto& [at, kind] : paths) {
                    if (kind == Type::MutableReference) {
                        continue;
                    }
                    auto output = borrow(e, text, false, state);
                    output.at = at;
                    result.references.add(output);
                }
                return result;
            }
            // H2.2c (D574, D660): a raw view borrows its anchor (a reborrow of each of the
            // anchor's loans, like a call's `from` input), else its pointer's own place (scoped
            // like `&p`), so storing or returning it past that source is E0204.
            // H2.3b: `bytes_of[_mut](&v)` borrows its reference operand the same way (an anchor).
            // UA.5: `meta_variant_field[_mut](&e)` borrows `&E` into `&F?` / `&mut F?`.
            const bool bytes_view =
                e.kind == Expr::PointerMethod &&
                (e.text == "bytes_of" || e.text == "bytes_of_mut" ||
                 e.text == "meta_variant_field" || e.text == "meta_variant_field_mut");
            if (e.kind == Expr::PointerMethod && e.text == "meta_variant_is") {
                const auto& arg = *e.args[0];
                const bool reborrow =
                    arg.kind == Expr::Name && arg.type.form == Type::MutableReference;
                auto target = expression(arg, state, reborrow);
                result.moves.insert(target.moves.begin(), target.moves.end());
                return result;
            }
            if (e.kind == Expr::PointerMethod && e.text == "from_raw_parts_split") {
                // DF.3c (D772): the split anchor. The named anchor is read, not moved; the
                // owner stays borrowed (writing it while a view lives is E0202) and a view
                // never outlives the anchor's loans (E0204). Disjointness is the unsafe
                // obligation. HX1.2 (D1001): sibling-group loan. Each view takes a loan below
                // each anchor loan at a split origin of its call site, so views cut from one
                // anchor never conflict with each other (split origins are disjoint), while
                // the anchor itself (`view[0] = 1`, a place at the anchor loan) conflicts with
                // every live view for the views' whole life, not only inside the unsafe block.
                auto anchor = expression(*e.args[0], state, true);
                result.moves.insert(anchor.moves.begin(), anchor.moves.end());
                for (size_t i = 1; i < e.args.size(); ++i) {
                    auto value = expression(*e.args[i], state);
                    result.moves.insert(value.moves.begin(), value.moves.end());
                }
                if (!state.reachable()) {
                    return result;
                }
                if (!returned_origins.contains(&e) &&
                    returned_origins.size() >= split_origin_span - 1) { // carried_use_origin
                    source.fail("E0002", "a function exceeds 2^61 returned-borrow origins", e.span);
                }
                const size_t origin =
                    returned_origins.try_emplace(&e, returned_origins.size()).first->second;
                const LoanSet anchor_refs = anchor.references.def();
                for (const auto& reference : anchor_refs) {
                    // Copy the loan before borrow() can grow and reallocate the loan table.
                    const auto loan = loans.at(static_cast<size_t>(reference.loan));
                    Access place{referent_path(loan, reference.loan), reference.permits,
                                 referent_mut(loan), anchor_refs.size() == 1};
                    add_parent(place, reference.loan);
                    if (std::find(place.path.fields.begin(), place.path.fields.end(),
                                  split_projection - origin) != place.path.fields.end()) {
                        source.fail(
                            "E0902",
                            "loop-carried returned-borrow origin requires a more precise analysis",
                            e.span);
                    }
                    place.path.fields.push_back(split_projection - origin);
                    result.references.add(borrow(e, place, referent_mut(loan), state));
                }
                return result;
            }
            if (e.kind == Expr::PointerMethod &&
                (bytes_view || e.text == "from_raw_parts" || e.text == "from_raw_parts_mut")) {
                const bool mut = e.text == "from_raw_parts_mut" || e.text == "bytes_of_mut" ||
                                 e.text == "meta_variant_field_mut";
                const bool anchored = bytes_view || e.args.size() == 3;
                if (anchored) {
                    // A `&mut` local anchor is reborrowed like a call argument, not moved.
                    const auto& arg = *e.args[0];
                    const bool reborrow =
                        arg.kind == Expr::Name && arg.type.form == Type::MutableReference;
                    const size_t start = state.held().size();
                    auto anchor = expression(arg, state, reborrow);
                    result.moves.insert(anchor.moves.begin(), anchor.moves.end());
                    const LoanSet anchor_refs = anchor.references.def();
                    for (const auto& reference : anchor_refs) {
                        // Copy the loan before borrow() can grow and reallocate the loan table.
                        const auto loan = loans.at(static_cast<size_t>(reference.loan));
                        // CX-688: a view over `&mut *p` borrows the anchor's pointee.
                        Access place{referent_path(loan, reference.loan), reference.permits,
                                     referent_mut(loan), anchor_refs.size() == 1};
                        add_parent(place, reference.loan);
                        if (reborrow) {
                            place.ignore_local = arg.symbol;
                            place.held_limit = start;
                        }
                        auto out = borrow(e, place, mut && place.mut, state);
                        if (e.text == "meta_variant_field" || e.text == "meta_variant_field_mut") {
                            out.at = {optional_payload};
                        }
                        result.references.add(out);
                    }
                } else {
                    // places() evaluates index operands and borrow() reports a moved-from place
                    // (`h.p` after `move h`) as E0201, so the operand is not also run through
                    // expression(): that would evaluate `ps[idx(move h)]` twice.
                    // RF1.j (D1028): a pointer-method chain borrows its root pointer place;
                    // the chain's operands (`p.add(n)`'s n) are plain reads.
                    const Expr* root =
                        e.args[0]->is_place ? e.args[0].get() : raw_view_pointer_root(*e.args[0]);
                    for (const Expr* link = e.args[0].get(); link != root && link;
                         link = link->args.empty() ? nullptr : link->args[0].get()) {
                        for (size_t i = 1; i < link->args.size(); ++i) {
                            auto value = expression(*link->args[i], state);
                            result.moves.insert(value.moves.begin(), value.moves.end());
                        }
                    }
                    const auto paths = places(root ? *root : *e.args[0], state);
                    if (state.reachable()) {
                        for (const auto& place : paths) {
                            result.references.add(borrow(e, place, false, state));
                        }
                    }
                }
                // args[0] (anchor or pointer place) is done; the rest are plain values.
                for (size_t i = 1; i < e.args.size(); ++i) {
                    auto value = expression(*e.args[i], state);
                    result.moves.insert(value.moves.begin(), value.moves.end());
                }
                return result;
            }
            // D427 / D429: `view.bytes()` (a Cast from StringView to Slice<u8>) borrows the
            // view's bytes, keyed on the view's ORIGIN, never on its type. A text-literal
            // operand -> a shared loan on the static-text root: program lifetime, never written
            // (writes stay E0104 in the checker), no local root, so it outlives every scope and
            // may be returned. Any other view (a bound local, a parameter, `*r`, a temporary)
            // borrows the view's own place: scoped like `&view`, so it never escapes as static.
            // StringView to std source slice 1 (D776): a StringView carries the loans of the
            // bytes it views, so the retypes `view.bytes()` (StringView -> Slice<u8>) and
            // `StringView.from_utf8_unchecked(slice)` (Slice<u8> -> StringView) keep their
            // operand's loans: a literal's static-text loan, a param slice's caller loans.
            // D780: the view is a ref struct `{ data: Slice<u8> }` (D781), so the loans move
            // between the slice's own path and the view's field 0.
            if (e.kind == Expr::Cast && e.args.size() == 1 &&
                (e.args[0]->type.string_view() || e.type.string_view()) &&
                e.type.contains_borrow() && e.args[0]->type.contains_borrow()) {
                auto value = expression(*e.args[0], state);
                result.moves.insert(value.moves.begin(), value.moves.end());
                const bool from_view = e.args[0]->type.string_view();
                for (auto reference : value.references.def()) {
                    if (from_view) {
                        if (reference.at.empty() || reference.at.front() != 0) {
                            continue;
                        }
                        reference.at.erase(reference.at.begin());
                    } else {
                        reference.at.insert(reference.at.begin(), 0);
                    }
                    result.references.add(reference);
                }
                return result;
            }
            // DF.3c: `view.as_ptr()` / `as_mut_ptr()` read the view's address, not its
            // elements: the operand (`*view` after the checker's rewrite) is inspected, not
            // copied, so a view of noncopyable `T` has a data pointer too (was E0205).
            const bool address =
                e.kind == Expr::PointerMethod && (e.text == "as_ptr" || e.text == "as_mut_ptr");
            for (const auto& arg : e.args) {
                auto value = expression(*arg, state, address);
                result.moves.insert(value.moves.begin(), value.moves.end());
            }
            return result;
        }
        }
    }
    // The static-text root's name (D427): no link name contains a space.
    static constexpr const char* static_text_name = "static text";
    void store_local(State& state, int id, const Type& type, Value value, int level, Span span,
                     const Expr& init) {
        const bool fresh = fresh_task(type, init);
        if (fresh) {
            value.results.clear();
        }
        store(state, id, type, std::move(value), level, span);
        if (fresh && state.reachable()) {
            state.local_mut(id).task_executor = Local::idle;
        }
    }
    // A straight-line statement (the forward graph's Simple step); its Enter step charged it and
    // pruned at its Before point.
    void simple(const Stmt& st, State& state, State::HeldResults outer = {}) {
        switch (st.kind) {
        case Stmt::Binding: {
            generic_results.storage(st.type);
            if (st.name.starts_with("$s")) {
                for_heads.push_back(st.span); // L1 slice 2: a `for` loop's view / iterator
            }
            if (st.destructure) {
                destructured.insert(st.symbol); // R4-4: its fields move out past a destructor
            }
            if (!st.expr) {
                // D1121: `let x = if ..;` in statement form: x starts unset (as moved out),
                // and each arm of the `if` statement after it assigns x.
                store(state, st.symbol, st.type, Value{}, scope, st.span);
                if (state.reachable()) {
                    auto& local = state.local_mut(st.symbol);
                    local.status = Local::Moved;
                    local.move_site = {st.span};
                }
                break;
            }
            auto value = expression(*st.expr, state);
            if (!state.reachable()) {
                return;
            }
            store_local(state, st.symbol, st.type, std::move(value), scope, st.span, *st.expr);
            break;
        }
        case Stmt::Assign: {
            // c7 slice 4 (D736): `a[i] = v` through `a.index_mut(i)` evaluates `v` first, so the
            // `&mut a` loan of the place starts after the operands (`b[0] = b[1]`).
            const Expr& right = st.op == "=" ? *st.expr : *st.expr->args[1];
            // DF.2b (D759): the value may move the place out once (see move_restore).
            struct RestoreScope {
                BorrowChecker& owner;
                const Expr *place, *value;
                const std::vector<Access>* targets;
                bool moved;
                ~RestoreScope() {
                    owner.restore_place = place;
                    owner.restore_value = value;
                    owner.restore_targets = targets;
                    owner.restore_moved = moved;
                }
            } restore_scope{*this, restore_place, restore_value, restore_targets, restore_moved};
            restore_place = nullptr;
            // HX1.2 (D1000): overwriting a whole local drops its old value after the right side
            // is evaluated, which already released the loans the old value held; keep them for
            // the drop's exclusive use (below), unless the right side moved the old value out.
            LoanSet overwritten;
            if (st.op == "=" && st.place->kind == Expr::Name && st.place->link_name.empty()) {
                const auto* old = state.local(st.place->symbol);
                if (old && old->status != Local::Moved && old->type.drop_reads_loans()) {
                    overwritten = old->value.references.def();
                }
            } else if (st.op == "=" && st.place->type.drop_reads_loans()) {
                // HX1.3: a field / referent overwrite (`h.g = G{..}`, `*pg = ..`) drops the old
                // value too. Its carried loans are among those of the place's root local (the
                // holder, or the reference reaching it: a reference carries its referent's loans,
                // D765), so the drop uses all of them (a superset, sound; imprecise: a sibling
                // field's reborrow live across the overwrite is E0202, debt row, seed FO1).
                const Expr* root = st.place.get();
                while ((root->kind == Expr::Member || root->kind == Expr::Dereference) &&
                       !root->args.empty()) {
                    root = root->args[0].get();
                }
                if (root->kind == Expr::Name && root->link_name.empty()) {
                    const auto* holder = state.local(root->symbol);
                    if (holder && holder->status != Local::Moved) {
                        overwritten = holder->value.references.def();
                    }
                }
            }
            std::optional<Value> early;
            if (st.value_first) {
                early = expression(right, state);
                if (!state.reachable()) {
                    return;
                }
            }
            auto targets = places(*st.place, state, st.op == "=");
            // A destination address into a heap allocation must survive evaluation of the RHS.
            // Reserve each owning handle crossed to reach it; payload reads remain permitted.
            for (auto& target : targets) {
                for (size_t i = 0; i < target.path.fields.size(); ++i) {
                    if (target.path.fields[i] != owner_deref) {
                        continue;
                    }
                    auto handle = target;
                    handle.path.fields.resize(i);
                    handle.handle_read = true;
                    access(handle, false, state, st.span);
                    auto reservation = borrow(*st.place, handle, false, state);
                    target.permits.insert(reservation.loan);
                    add_parent(target, reservation.loan);
                    state.hold({reservation, target.certain});
                }
            }
            if (st.op != "=") {
                for (const auto& place : targets) {
                    access(place, false, state, st.span);
                }
            } else if (!st.value_first) {
                restore_place = st.place.get();
                restore_value = &right;
                restore_targets = &targets;
                restore_moved = false;
            }
            auto value = early ? std::move(*early) : expression(right, state);
            if (!state.reachable()) {
                return;
            }
            same_loan_store(*st.place, targets, value, state, st.span);
            if (st.place->kind != Expr::Name && !overwritten.empty() &&
                !std::ranges::all_of(
                    targets, [&](const Access& target) { return moved_out(state, target.path); })) {
                // HX1.3: the old field / referent value is dropped here (D1000's exclusive use),
                // unless the right side or an earlier move took it out (a hole refill).
                drop_carried(overwritten, state, st.span);
            }
            for (const auto& place : targets) {
                for (int id : value.moves) {
                    if (place.path.root == local_root(id)) {
                        source.fail("E0205", "overlapping move/reassignment is forbidden", st.span);
                    }
                }
                // D110: the right side moved a field the target lies in (`x.a.b = f(move x.a)`):
                // the destination is no longer the local's storage.
                if (const auto* local = local_find(state, place.path);
                    local && !local->moved_fields.empty()) {
                    // One probe per strict prefix of the target, not a scan (R4a.8 review).
                    const auto& fields = place.path.fields;
                    for (size_t length = 0; length < fields.size(); ++length) {
                        const Projection prefix(fields.begin(),
                                                fields.begin() + static_cast<ptrdiff_t>(length));
                        const auto moved = moved_at(local->moved_fields, prefix);
                        if (moved != local->moved_fields.end() && moved->path == prefix) {
                            source.fail("E0205", "overlapping move/reassignment is forbidden",
                                        st.span);
                        }
                    }
                }
                access(place, true, state, st.span);
                if (!state.pending().empty() && place.path.root.is_local() &&
                    program.is_lang_item(LangItem::LocalExecutor, st.place->type)) {
                    update_registrations(state, place.path.root.symbol(), Local::unknown_executor);
                }
                if (auto parameter = whole_parameter(place.path, st.place->type);
                    !cancellation && parameter) {
                    function.replaces_parameters[*parameter] = true;
                    function.replacement_spans[*parameter] = st.span;
                }
            }
            if (st.place->kind == Expr::Name && !st.place->link_name.empty()) {
                // R6a.7 slice 4: an `extern C var` is C storage (C-compatible, no borrows,
                // results or cleanup), not a local the checker tracks.
            } else if (st.place->kind == Expr::Name) {
                int id = st.place->symbol;
                if (const auto& old = state.local_at(id); !old.pending_results.empty()) {
                    if (any_result(old.type, old.pending_results)) {
                        source.fail(
                            "E0301",
                            "a result cannot be overwritten before it is handled or discarded",
                            st.span);
                    }
                    if (abandon_paths(old.type, old.pending_results)) {
                        fail_linear(old,
                                    "a linear value cannot be overwritten before it is consumed",
                                    st.span);
                    }
                }
                if (value.moves.contains(id)) {
                    source.fail("E0205",
                                "self-move and overlapping move/reassignment are forbidden",
                                st.span);
                }
                // HX1.2 (D1000): the old value is dropped here, before the new one is stored.
                if (state.local_at(id).status != Local::Moved) {
                    drop_carried(overwritten, state, st.span);
                }
                const int level = state.local_at(id).scope;
                store_local(state, id, st.type, std::move(value), level, st.span, right);
            } else if (st.place->kind == Expr::Index) {
                // PF1.b (D1036): an element write is a weak update of the array's loans (the
                // index is unknown, so every other element may still hold the old ones).
                // Stores through a reference were refused by same_loan_store (E0204).
                if (st.place->type.contains_borrow()) {
                    for (const auto& target : targets) {
                        auto* local = local_at(state, target.path);
                        if (!local) {
                            continue;
                        }
                        for (auto reference : value.references.def()) {
                            reference.at.insert(reference.at.begin(), target.path.fields.begin(),
                                                target.path.fields.end());
                            local->value.references.add(reference);
                        }
                        // Variant facts below the element are unknown now (any element).
                        std::erase_if(local->value.tags, [&](const auto& fact) {
                            return within(fact.first, target.path.fields);
                        });
                        if (!local->value.references.empty()) {
                            state.add_borrower(target.path.root.symbol());
                            state.touch(target.path.root.symbol());
                            note_holder(local->value.references, target.path.root.symbol(),
                                        NoteSite::field);
                        }
                    }
                }
            } else {
                // Array elements are copyable values without references or result obligations.
                for (const auto& target : targets) {
                    auto* local = local_at(state, target.path);
                    if (!local) {
                        // DF.4a: a store through a reference would drop the linear value there
                        // unless it refills a field this body moved out (K16a hole).
                        if (st.place->type.contains_linear() && !refills_hole(state, target.path)) {
                            std::string what = "a linear value behind a reference cannot be "
                                               "overwritten (the old value would be dropped)";
                            what += linear_consume_hint(program, st.place->type);
                            source.fail("E0208", what, st.span);
                        }
                        restore_hole(state, target.path);
                        continue;
                    }
                    // A returned borrow designates some subplace of `prefix`: a result written
                    // there may replace any of its results (D149).
                    const auto prefix = obligation_prefix(target.path.fields);
                    const bool widened = prefix.size() != target.path.fields.size() &&
                                         generic_results.tracks(st.place->type);
                    if (const auto old = project_results(local->pending_results,
                                                         widened ? prefix : target.path.fields);
                        !old.empty()) {
                        const Type* at =
                            widened ? type_at(local->type, prefix, 0) : &st.place->type;
                        if (!at || any_result(*at, old)) {
                            source.fail("E0301",
                                        "a result field cannot be overwritten before it is "
                                        "handled or discarded",
                                        st.span);
                        }
                        if (abandon_paths(*at, old)) {
                            fail_linear(
                                *local,
                                "a linear field cannot be overwritten before it is consumed",
                                st.span);
                        }
                    }
                    if (widened) {
                        reinstate(target.path, st.place->type, state);
                        continue;
                    }
                    local->task_executor = Local::unknown_executor;
                    embed(local->value, target.path.fields, value);
                    // D110: the field (and every field moved below it) is initialised again.
                    // They are contiguous from the target's lower bound; the erase shifts the
                    // later entries, charged like the insert in move_field.
                    auto& moved = local->moved_fields;
                    const auto first = moved_at(moved, target.path.fields);
                    auto last = first;
                    while (last != moved.end() && prefix_of(target.path.fields, last->path)) {
                        ++last;
                    }
                    if (first != last) {
                        charge(static_cast<uint64_t>(moved.end() - first));
                        moved.erase(first, last);
                    }
                    if (!local->value.references.empty()) {
                        state.add_borrower(target.path.root.symbol());
                        state.touch(target.path.root.symbol());
                        note_holder(local->value.references, target.path.root.symbol(),
                                    NoteSite::field);
                    }
                    replace_results(local->pending_results, target.path.fields, value.results);
                    if (!local->pending_results.empty()) {
                        state.add_pending(target.path.root.symbol());
                    }
                }
            }
            break;
        }
        case Stmt::Expression:
        case Stmt::Discard:
            if (st.destructure_end) {
                // R4-4: every obligation-bearing field moved out (checker: `..` hides none),
                // so the destructured value ends here, root obligation included.
                auto& local = state.local_mut(st.expr->symbol);
                abandon_paths(local.type, local.pending_results);
                local.pending_results = {};
                local.status = Local::Moved;
                local.move_site = {st.span};
                local.value.references.clear();
                break;
            }
            if (auto value = expression(*st.expr, state); st.kind == Stmt::Expression) {
                abandon_paths(st.expr->type, value.results);
            }
            break;
        case Stmt::Defer:
            registering_defer = &st;
            abandon_paths(st.expr->type, expression(*st.expr, state).results);
            registering_defer = nullptr;
            break;
        default:
            throw std::logic_error("internal error: control flow reached a simple statement");
        }
        if (!state.reachable()) {
            return;
        }
        state.clear_held();
        state.set_held_results(outer);
        prune(state, liveness->after(&st));
    }

    // Runs one forward-graph block from `state`; outs[i] = the state its successor i receives.
    // sp5 crosscheck: after a step with a record point, each live local the block has not written
    // equals its sparse entry phi.
    uint32_t record_point(const borrow_cfg::Step& step) const {
        using borrow_cfg::Step;
        if (step.kind == Step::Enter) {
            return liveness->before(step.stmt);
        }
        if (step.kind == Step::Simple || step.kind == Step::Prune) {
            return liveness->after(step.stmt);
        }
        return borrow_ssa::none;
    }
    // sp6h (replaces the D174 Assign-only `reaches` check): every step's writes, less the
    // symbols it found dead, stay inside its static-defs row (sp6 §7, I6) else E9000.
    void static_defs_check(uint32_t block, size_t index, size_t mark) {
        if (!step_defs) {
            return;
        }
        MeterPause pause;
        const auto& log = *borrow_sparse::writes();
        std::unordered_set<int> died;
        for (size_t i = mark; i < log.size(); ++i) {
            if (log[i].second == -3) {
                died.insert(log[i].first);
            }
        }
        for (size_t i = mark; i < log.size(); ++i) {
            const auto [id, origin] = log[i];
            if (origin == -3 || died.contains(id) || step_defs->contains(block, index, id)) {
                continue;
            }
            throw std::logic_error("internal error: static defs miss symbol " + std::to_string(id) +
                                   " (block " + std::to_string(block) + ", step " +
                                   std::to_string(index) + ")");
        }
    }
    void transfer(const borrow_cfg::Forward& graph, const borrow_cfg::ForwardBlock& block,
                  State state, std::vector<std::optional<State>>& outs) {
        using borrow_cfg::Step;
        outs.assign(block.succ_count, std::nullopt);
        // sp6h static-defs hook: each step's writes (and the branch's) checked against its row.
        struct StaticLog {
            bool own;
            explicit StaticLog(BorrowChecker& self)
                : own(self.step_defs != nullptr && borrow_sparse::writes() == nullptr) {
                if (own) {
                    self.static_log.clear();
                    borrow_sparse::writes() = &self.static_log;
                }
            }
            StaticLog(const StaticLog&) = delete;
            StaticLog& operator=(const StaticLog&) = delete;
            ~StaticLog() {
                if (own) {
                    borrow_sparse::writes() = nullptr;
                }
            }
        } static_scope(*this);
        const auto block_at = static_cast<uint32_t>(&block - graph.blocks.data());
        const auto steps = graph.block_steps(block_at);
        size_t step_index = 0, mark = 0;
        auto start_step = [&](size_t index) {
            step_index = index;
            mark = borrow_sparse::writes() ? borrow_sparse::writes()->size() : 0;
        };
        auto defs_check = [&] { static_defs_check(block_at, step_index, mark); };
        for (size_t index = 0; index < steps.size(); ++index) {
            const auto& step = steps[index];
            if (!state.reachable()) {
                return;
            }
            start_step(index);
            scope = step.level;
            switch (step.kind) {
            case Step::Enter:
                charge(1);
                prune(state, liveness->before(step.stmt));
                break;
            case Step::Simple:
                simple(*step.stmt, state);
                break;
            case Step::Close: {
                const auto scope_syms = graph.scope_symbols(step.scope);
                close(state, step.level, scope_syms.data(), step.count);
                break;
            }
            case Step::Prune:
                prune(state, liveness->after(step.stmt));
                break;
            case Step::ClearHeld:
                state.clear_held();
                break;
            case Step::ArmExpr:
                expression(*step.arm->expr, state);
                break;
            case Step::ArmGuard:
                guard_expression(*step.arm, state);
                break;
            case Step::Return: {
                const auto& st = *step.stmt;
                if (st.expr) {
                    auto value = expression(*st.expr, state);
                    if (!state.reachable()) {
                        defs_check(); // the expression's writes before it diverged
                        return;
                    }
                    check_holes(state, st.span); // K16a: before the result's loans are read
                    verify_return(value, st.span);
                }
                state.set_held_results({});
                // DF.4a: `return err(..)` is an error exit (linear values clean up).
                check_results(state, st.span,
                              st.expr && st.expr->result_constructor && st.expr->text == ".err");
                defs_check();
                return;
            }
            case Step::End:
                check_results(state, function.span, false);
                defs_check();
                return;
            }
            defs_check();
        }
        if (!state.reachable()) {
            return;
        }
        start_step(steps.size());
        scope = block.level;
        switch (block.branch) {
        case borrow_cfg::ForwardBlock::Goto:
            for (auto& out : outs) {
                out = state;
            }
            break;
        case borrow_cfg::ForwardBlock::If:
            branch_if(*block.stmt, std::move(state), outs);
            break;
        case borrow_cfg::ForwardBlock::Loop: {
            const auto& st = *block.stmt;
            if (st.condition) {
                expression(*st.condition, state);
            }
            if (!state.reachable()) {
                return;
            }
            state.clear_held();
            if (st.kind == Stmt::ConstFor && st.symbol >= 0) {
                auto branch = state;
                store(branch, st.symbol, st.type, Value{}, scope + 1, st.span);
                outs[0] = std::move(branch);
                outs[1] = std::move(state);
                break;
            }
            for (auto& out : outs) {
                out = state;
            }
            break;
        }
        case borrow_cfg::ForwardBlock::Match:
            branch_match(*block.stmt, std::move(state), outs);
            break;
        }
        defs_check();
    }
    // An `if let` body is walked by its statements (the forward graph emits no Enter for the
    // block itself), but a3 keys the then-edge deaths (and a `break`'s loop-exit lists) to
    // Before(body): prune there, after the payload store, or a holder dying on that edge stays.
    void prune_body(State& state, const Stmt& st) {
        charge(1);
        prune(state, liveness->before(st.body.get()));
    }
    void branch_if(const Stmt& st, State state, std::vector<std::optional<State>>& outs) {
        // Spec l.263: `if let v = &opt` / `&mut opt` binds `&T` / `&mut T` to the payload.
        const bool borrowed = st.kind == Stmt::IfLet && st.condition->type.reference();
        auto value =
            borrowed ? scrutinee_value(*st.condition, state) : expression(*st.condition, state);
        if (!state.reachable()) {
            return;
        }
        state.clear_held();
        state.set_held_results({});
        if (borrowed) {
            // The referent's presence is not tracked: both edges stay possible.
            auto branch = state;
            auto payload =
                borrowed_payload(*st.condition, value, {optional_payload}, st.type, branch);
            store(branch, st.symbol, st.type, std::move(payload), scope + 1, st.span);
            prune_body(branch, st);
            outs[0] = std::move(branch);
            outs[1] = std::move(state);
            return;
        }
        if (st.kind == Stmt::IfLet) {
            if (value.present()) {
                auto present = projection(value, {optional_payload}, st.type);
                auto branch = state;
                store(branch, st.symbol, st.type, std::move(present), scope + 1, st.span);
                prune_body(branch, st);
                outs[0] = std::move(branch);
            }
            if (value.absences.contains(0)) {
                outs[1] = std::move(state);
            }
            return;
        }
        outs[0] = state;
        outs[1] = std::move(state);
    }
    void branch_match(const Stmt& st, State state, std::vector<std::optional<State>>& outs) {
        const auto& e = *st.expr;
        const auto outer = state.held_results();
        auto scrutinee = match_scrutinee(e, state);
        if (!state.reachable()) {
            return;
        }
        state.set_held_results(outer);
        state.clear_held();
        freeze_guards(e, scrutinee);
        const bool has_struct_pattern = std::any_of(
            e.arms.begin(), e.arms.end(), [](const auto& a) { return a->is_struct_pattern; });
        for (size_t index = 0; index < e.arms.size(); ++index) {
            const auto& arm = e.arms[index];
            if (!match_arm_possible(e, *arm, scrutinee, has_struct_pattern)) {
                continue;
            }
            auto branch = state;
            ++scope;
            for (size_t i = 0; i < arm->symbols.size(); ++i) {
                if (arm->symbols[i] >= 0) {
                    auto payload = match_payload(e, *arm, i, scrutinee, branch);
                    store(branch, arm->symbols[i], arm->types[i], std::move(payload), scope,
                          arm->span);
                }
            }
            --scope;
            prune(branch, liveness->arm(arm.get()));
            outs[index] = std::move(branch);
        }
    }

    // Forward loan dataflow over the body's graph (r4-foundations.md R4a a4, D105): a worklist in
    // reverse postorder. A block re-runs only when its entry changed: the join of its
    // predecessors' outputs, accumulated at loop heads, so heads only grow and the iteration
    // ends (facts come from finite sets fixed by the function: loans are memoized per borrow site
    // and place, projections are bounded by type depth). Every other block is recomputed from
    // its predecessors, as the old recursive walk recomputed a loop body from its head.
    void forward(State start) {
        struct ForwardCfgScope {
            BorrowTables& t;
            borrow_cfg::Forward owned;
            bool pooled = false;
            ForwardCfgScope(BorrowTables& tables, const Stmt& body) : t(tables) {
                if (!tables.forward_cfg_in_use) {
                    borrow_cfg::build_forward_into(body, t.forward_cfg);
                    t.forward_cfg_in_use = true;
                    pooled = true;
                } else {
                    borrow_cfg::build_forward_into(body, owned);
                }
            }
            ForwardCfgScope(const ForwardCfgScope&) = delete;
            ForwardCfgScope& operator=(const ForwardCfgScope&) = delete;
            ~ForwardCfgScope() {
                if (pooled) {
                    t.forward_cfg_in_use = false;
                }
            }
            const borrow_cfg::Forward& get() const noexcept {
                return pooled ? t.forward_cfg : owned;
            }
        } const forward_scope(tables, *function.body);
        const auto& graph = forward_scope.get();
        const auto rank = borrow_cfg::forward_rank(graph);
        // sp6h: this pass's static-defs rows (CROSSCHECK; the oracle pass nests its own).
        std::optional<MayDefs> def_classes;
        std::optional<StaticDefs> defs;
        if (sparse_crosscheck()) {
            MeterPause pause;
            def_classes.emplace(function, program);
            defs.emplace(*def_classes, graph, sparse_fault() == Fault::static_m);
            static_def_count = defs->size();
        }
        struct DefsScope {
            const StaticDefs*& slot;
            const StaticDefs* outer;
            DefsScope(const StaticDefs*& slot, const StaticDefs* mine)
                : slot(slot), outer(std::exchange(slot, mine)) {}
            DefsScope(const DefsScope&) = delete;
            DefsScope& operator=(const DefsScope&) = delete;
            ~DefsScope() {
                slot = outer;
            }
        } defs_scope(step_defs, defs ? &*defs : nullptr);
        const size_t count = graph.blocks.size();
        std::vector<std::optional<State>> entry(count);
        std::vector<std::vector<std::optional<State>>> outs(count);
        std::vector<bool> queued(count, false);
        std::priority_queue<std::pair<uint32_t, uint32_t>,
                            std::vector<std::pair<uint32_t, uint32_t>>, std::greater<>>
            work;
        auto enqueue = [&](uint32_t block) {
            if (!queued[block] && rank[block] != UINT32_MAX) {
                queued[block] = true;
                work.emplace(rank[block], block);
            }
        };
        // sp6i slice 2 (D422): shared loop-head phis under the sparse engine. Guard: the head's
        // entry edge brings the owner's phi (or the owner's entry handle, before its phi is
        // made), else the head keeps its own phi (exact either way; sharing saves the
        // per-(head, symbol) versions that made nloops3 quadratic). Declared before join_keys,
        // which points at it, so it outlives the key.
        std::optional<ShareForest> share;
        const auto heads = std::count_if(graph.blocks.begin(), graph.blocks.end(),
                                         [](const auto& block) { return block.loop_head; });
        auto shared_owner = [&](const JoinKey& key, int slot) -> uint32_t {
            const uint32_t h = key.block;
            const uint32_t o = share->owner(h, slot);
            if (o == h) {
                return h;
            }
            const auto h_preds = graph.block_predecessors(h);
            const auto& edge = h_preds[0];
            if (edge.index >= outs[edge.from].size() || !outs[edge.from][edge.index]) {
                return h;
            }
            const Local* in = outs[edge.from][edge.index]->local(slot);
            const RefRegions::Handle x = in ? in->value.references.region() : nullptr;
            if (!x) {
                return h;
            }
            if (x == ref_regions()->find_phi({o, slot})) {
                ++shared_joins;
                return o;
            }
            const Local* at = entry[o] ? entry[o]->local(slot) : nullptr;
            if (at && at->value.references.region() == x) {
                ++shared_joins;
                return o;
            }
            return h;
        };
        JoinKey join_keys; // sp6e3: keyed join context (defer-argument slots numbered per body)
        if (ref_regions() && !share_disabled() && heads >= 2) { // sharing needs a nest
            {
                MeterPause pause;
                MayDefs classes(function, program);
                const StaticDefs rows(classes, graph, false);
                share.emplace(graph, rows);
            }
            {
                SiteScope site_scope(Site::region);
                charge(share->units);
            }
            join_keys.owner_context = &shared_owner;
            join_keys.owner = [](const void* context, const JoinKey& key, int slot) {
                return (*static_cast<const decltype(shared_owner)*>(context))(key, slot);
            };
        }
        // D410 (sp6e5 pulled into sp6e3): under the sparse engine the crosscheck is oracle-first
        // (the dense pass runs first, its fixpoint entries are compared at this one's fixpoint).
        std::vector<std::optional<State>> oracle;
        const bool oracle_first = engine == Engine::sparse && sparse_crosscheck();
        if (oracle_first) {
            ++oracle_runs;
            oracle = oracle_pass(start);
        }
        std::optional<State> initial = std::move(start);
        // Sparse engine (sp6 §4): the worklist below is phase 1, checks off; once it drains,
        // phase 2 re-runs every reached block once in RPO on its fixpoint entry with the checks
        // on. Outs equal to phase 1's -> done (accept needs a clean pass). Different (a stale
        // region snapshot; never with eager sets) -> keep the new outs, enqueue the successors
        // and resume phase 1, then validate again.
        const bool phased = engine == Engine::sparse;
        std::vector<uint32_t> order;
        if (phased) {
            region_checks = false;
            for (uint32_t block = 0; block < count; ++block) {
                if (rank[block] != UINT32_MAX) {
                    order.push_back(block);
                }
            }
            std::sort(order.begin(), order.end(),
                      [&](uint32_t a, uint32_t b) { return rank[a] < rank[b]; });
        }
        auto validate = [&] {
            if (!phased) {
                return false;
            }
            region_checks = true;
            bool stale = false;
            std::vector<std::optional<State>> again;
            for (const uint32_t at : order) {
                if (!entry[at]) {
                    continue;
                }
                ++phase2_runs;
                transfer(graph, graph.blocks[at], *entry[at], again);
                if (again != outs[at]) {
                    stale = true;
                    outs[at] = std::move(again);
                    const auto succs = graph.block_successors(at);
                    for (size_t i = 0; i < succs.size(); ++i) {
                        if (outs[at][i]) {
                            enqueue(succs[i]);
                        }
                    }
                }
            }
            if (!stale) {
                return false;
            }
            ++validations;
            region_checks = false;
            return true;
        };
        enqueue(0);
        while (!work.empty() || validate()) {
            if (work.empty()) {
                continue; // stale outs that fed no successor: the next pass is clean
            }
            const uint32_t at = work.top().second;
            work.pop();
            queued[at] = false;
            const auto& block = graph.blocks[at];
            struct Keyed { // sp6e3: this block's entry joins are keyed phis (sparse only)
                explicit Keyed(JoinKey* key, uint32_t at, bool head) {
                    if (key) {
                        key->block = at;
                        key->head = head;
                        join_key() = key;
                        ref_regions()->begin_join(); // D411: n-ary non-head phis
                    }
                }
                Keyed(const Keyed&) = delete;
                Keyed& operator=(const Keyed&) = delete;
                ~Keyed() {
                    if (join_key()) { // a throw mid-join: drop what it gathered (end_join charges)
                        ref_regions()->abandon_join();
                    }
                    join_key() = nullptr;
                }
            };
            std::optional<Keyed> keyed;
            keyed.emplace(ref_regions() ? &join_keys : nullptr, at, block.loop_head);
            std::optional<State> joined;
            if (at == 0) {
                joined = std::move(initial);
                initial.reset();
            }
            for (const auto& edge : graph.block_predecessors(at)) {
                ++forward_scans;
                if (edge.index >= outs[edge.from].size() || !outs[edge.from][edge.index]) {
                    continue;
                }
                const auto& out = *outs[edge.from][edge.index];
                joined = joined ? unite(std::move(*joined), out) : out;
            }
            if (block.loop_head && entry[at] && joined) {
                joined = unite(*entry[at], *joined);
            }
            if (join_key()) {
                ref_regions()->end_join();
            }
            keyed.reset();
            if (!joined) {
                continue;
            }
            if (share && !entry[at]) { // sp6i (D422): the owner head's anticipated phis
                if (const auto* owned = share->owned(at)) {
                    for (const int symbol : *owned) {
                        if (joined->local(symbol)) {
                            auto& references = joined->local_mut(symbol).value.references;
                            references.anticipate(at, symbol);
                            note_holder(references, symbol, NoteSite::join_local);
                        }
                    }
                }
            }
            if (entry[at]) {
                const SiteScope edge_scope(Site::edge);
                if (*entry[at] == *joined) {
                    continue;
                }
            }
            entry[at] = std::move(joined);
            ++forward_runs;
            const auto at_succs = graph.block_successors(at);
            forward_steps += block.step_count;
            transfer(graph, block, *entry[at], outs[at]);
            for (size_t i = 0; i < at_succs.size(); ++i) {
                if (outs[at][i]) {
                    enqueue(at_succs[i]);
                }
            }
        }
        if (oracle_first && !oracle.empty()) {
            oracle_verify(graph, entry, oracle);
        }
        if (oracle_sink) {
            *oracle_sink = std::move(entry);
        }
    }
    // D410: the dense oracle pass of a sparse body under CROSSCHECK. Runs `forward` with the
    // dense engine on an eager copy of the start state, off the meter, and hands back its
    // fixpoint entries; the body's loans / identities are shared (same ids in both passes),
    // its counters, diagnostics and use / move facts are restored. A dense reject -> no
    // oracle (empty): the verdict compare is borrow_diff's (--oracle).
    std::vector<std::optional<State>> oracle_pass(const State& start) {
        // On the meter with the body's budget (unbounded otherwise on the E0002 shapes); the
        // units it spends are taken back after. Out of budget -> no oracle.
        const uint64_t work = borrow_work();
        const auto sites = site_units();
        State eager = start;
        std::vector<int> ids;
        eager.for_each_local([&](int id, const Local&) { ids.push_back(id); });
        for (const int id : ids) {
            auto& references = eager.local_mut(id).value.references;
            references = references.frozen();
        }
        BorrowFacts* facts = borrow_facts_sink();
        const size_t moves = facts ? facts->moves.size() : 0;
        const size_t uses = facts ? facts->uses.size() : 0;
        const size_t diagnostics = source.diagnostics.size();
        const auto counters =
            std::tuple(forward_runs, forward_steps, forward_scans, prune_scans, end_locals,
                       phase2_runs, validations, exit_hits, exit_misses, revive_count(), scope);
        std::vector<std::optional<State>> entries;
        bool missed = false;
        auto index = place_index;
        auto origins = returned_origins;
        // exit_drop (the only exit_memo writer) is the sparse engine's: the dense pass leaves it
        const size_t memo_size = exit_memo.size();
        const uint64_t memo_ids = exit_memo_ids;
        const size_t loan_mark = loans.size();
        struct Dense {
            BorrowChecker& self;
            RefRegions* regions = std::exchange(ref_regions(), nullptr);
            bool masked = std::exchange(stale_masked(), false);
            explicit Dense(BorrowChecker& self, std::vector<std::optional<State>>& sink)
                : self(self) {
                self.engine = Engine::dense;
                self.oracle_sink = &sink;
            }
            Dense(const Dense&) = delete;
            Dense& operator=(const Dense&) = delete;
            ~Dense() {
                self.engine = Engine::sparse;
                self.oracle_sink = nullptr;
                ref_regions() = regions;
                stale_masked() = masked;
            }
        };
        try {
            // sp6h: its memo fills (set unions / differences) are taken back with its units.
            const borrow_undo::MemoUndoScope undo;
            const Dense scope_dense(*this, entries);
            forward(std::move(eager));
        } catch (const Stop&) {
            entries.clear();
        } catch (const WorkBudgetExceeded&) {
            entries.clear();
        } catch (const AddressedMiss&) {
            // D188: the guard (body_engine) throws before the loan exists, so the sparse pass
            // would meet the same miss; rethrown after the restore below so check_body reruns
            // the body dense now, not after a sparse pass over the oracle's partial state.
            entries.clear();
            missed = true;
        }
        if (!missed) {
            borrow_work() = work; // a miss keeps them: the partial before the rerun (D403)
            site_units() = sites;
        }
        std::tie(forward_runs, forward_steps, forward_scans, prune_scans, end_locals, phase2_runs,
                 validations, exit_hits, exit_misses, revive_count(), scope) = counters;
        region_checks = true;
        source.diagnostics.erase(source.diagnostics.begin() +
                                     static_cast<std::ptrdiff_t>(diagnostics),
                                 source.diagnostics.end());
        if (facts) {
            facts->moves.erase(facts->moves.begin() + static_cast<std::ptrdiff_t>(moves),
                               facts->moves.end());
            facts->uses.erase(facts->uses.begin() + static_cast<std::ptrdiff_t>(uses),
                              facts->uses.end());
        }
        if (missed) {
            throw AddressedMiss{};
        }
        place_index = std::move(index);
        returned_origins = std::move(origins);
        if (exit_memo.size() != memo_size || exit_memo_ids != memo_ids) {
            throw std::logic_error("internal error: the dense oracle pass wrote the exit memo");
        }
        oracle_loans = std::min(oracle_loans, loan_mark); // a later forward() keeps the marks
        oracle_indexed.resize(loans.size() - oracle_loans, false);
        return entries;
    }
    // D410: at the sparse fixpoint, each block both passes reached has the same live entry
    // locals (at the block's first record point), references compared materialized.
    void oracle_verify(const borrow_cfg::Forward& graph,
                       const std::vector<std::optional<State>>& entry,
                       const std::vector<std::optional<State>>& oracle) {
        MeterPause pause;
        auto fail = [&](uint32_t at, int id) {
            throw std::logic_error("internal error: sparse engine differs from the dense oracle "
                                   "at block " +
                                   std::to_string(at) + " for symbol " + std::to_string(id));
        };
        // Field by field (a Local copy per check cost more than the passes): every Local and
        // Value field, references materialized.
        auto same = [](const Local& a, const Local& b) {
            const Value& x = a.value;
            const Value& y = b.value;
            return a.status == b.status && a.scope == b.scope &&
                   a.task_executor == b.task_executor && a.pending_results == b.pending_results &&
                   a.moved_fields == b.moved_fields && a.move_site == b.move_site &&
                   x.absences == y.absences && x.moves == y.moves && x.results == y.results &&
                   x.tags == y.tags && x.terminal == y.terminal &&
                   x.references.frozen() == y.references.frozen() && a.type == b.type;
        };
        for (uint32_t at = 0; at < graph.blocks.size() && at < oracle.size(); ++at) {
            const bool mine = entry[at] && entry[at]->reachable();
            const bool theirs = oracle[at] && oracle[at]->reachable();
            if (mine != theirs) {
                fail(at, -1);
            }
            if (!mine) {
                continue;
            }
            uint32_t point = borrow_ssa::none;
            for (const auto& step : graph.block_steps(at)) {
                point = record_point(step);
                if (point != borrow_ssa::none) {
                    break;
                }
            }
            if (point == borrow_ssa::none) {
                continue;
            }
            auto compare = [&](const State& a, const State& b) {
                a.for_each_local([&](int id, const Local& local) {
                    if (!liveness->live(id, point)) {
                        return;
                    }
                    const Local* other = b.local(id);
                    if (!other || !same(local, *other) || sparse_fault() == Fault::oracle) {
                        fail(at, id);
                    }
                });
            };
            compare(*entry[at], *oracle[at]);
            compare(*oracle[at], *entry[at]);
        }
    }

  public:
    // `spent` = units this body already used (a dense replay of a sparse reject, D182): the meter
    // starts there, so the two runs share one budget.
    BorrowChecker(Source& source, Function& function, Program& program, Engine engine,
                  uint64_t spent = 0, const ReceiverViewLookup* receiver_views = nullptr,
                  size_t current_unit = SIZE_MAX, borrow_results::Edges* result_calls = nullptr)
        : source(source), function(function), program(program), receiver_views(receiver_views),
          current_unit(current_unit), generic_results(program, function, result_calls, charge),
          engine(engine), body_engine(engine), spent(spent) {}
    // forward-work `addressed_misses=1`: this dense run is the D188 rerun after an A miss.
    void after_addressed_miss() {
        addressed_misses = 1;
    }
    // D1092: a consuming method runs self's destructor on exit. Only its
    // directly guarded optional fields may remain then (linear_field_check
    // traps if one is still set). Keep these paths live during the body,
    // including at overwrites and cancellation points.
    bool released_by_self_drop(int id, const Local& local) const {
        if (!function.linear_consumer || id != function.parameters.front().symbol ||
            local.type.form != Type::Named || !local.type.traits->destructor ||
            local.type.traits->enumeration) {
            return false;
        }
        const auto& fields = program.structures->at(local.type.name)->fields;
        return std::ranges::all_of(local.pending_results, [&](const Projection& path) {
            if (const auto* at =
                    summary(path) ? summary_types[path.back()] : type_at(local.type, path, 0);
                at && !at->contains_linear()) {
                return true;
            }
            if (path.empty() || path.front() >= fields.size()) {
                return false;
            }
            const auto& field = fields[path.front()].type;
            return field.form == Type::Optional && !field.null_niche() && field.contains_linear() &&
                   !field.contains_result();
        });
    }
    // `error_exit`: a failing `try` or `return err(..)`, where a live linear value is cleaned up
    // normally (spec 9 Linear); a success exit must have consumed it (E0208).
    void check_results(const State& state, Span span, bool error_exit) {
        check_holes(state, span);
        if (state.held_results().definite) {
            source.fail("E0301", "this exit would discard an earlier unhandled result argument",
                        span);
        }
        for (const int slot : state.held_results().slots) {
            generic_results.abandon(static_cast<size_t>(slot));
        }
        // The pending index, not every local (one unit each). The diagnostic names no local, so
        // which pending one is found first does not matter.
        charge(1 + state.pending().size());
        const Local* linear = nullptr;
        int linear_id = -1;
        for (const int id : state.pending()) {
            const auto* local = state.local(id);
            if (local && !local->pending_results.empty()) {
                if (any_result(local->type, local->pending_results)) {
                    source.fail(
                        "E0301",
                        "a result must be handled or explicitly discarded on every exit path",
                        span);
                }
                if (abandon_paths(local->type, local->pending_results) && !error_exit &&
                    (!linear || id < linear_id) && !released_by_self_drop(id, *local)) {
                    linear = local; // the lowest id: deterministic across engines
                    linear_id = id;
                }
            }
        }
        if (linear) {
            fail_linear(*linear, "a linear value is not consumed before this exit", span);
        }
        if (close_check() || liveness_work_report()) {
            // Test hooks: the index covers every local with obligations; the locals still in
            // the state feed `end_locals` (forward-work line).
            size_t locals = 0;
            state.for_each_local([&](int id, const Local& local) {
                ++locals;
                if (!local.pending_results.empty() && !state.pending().contains(id)) {
                    throw std::logic_error(
                        "internal error: a local with pending results is missing from the index");
                }
            });
            end_locals = std::max(end_locals, locals);
        }
    }
    void run(bool check_cancellation = false) {
        cancellation = check_cancellation;
        borrow_work() = spent;
        site_units() = {};
        site_units()[static_cast<size_t>(Site::other)] = spent; // split sums to `units`
        revive_count() = 0;
        const uint64_t bytes = function.span.end - function.span.start;
        const uint64_t budget = work_budget(bytes, borrow_work_scale());
        struct Budget {
            explicit Budget(uint64_t units) {
                borrow_budget() = units;
            }
            Budget(const Budget&) = delete;
            Budget& operator=(const Budget&) = delete;
            ~Budget() {
                borrow_budget() = UINT64_MAX;
            }
        } scope_budget(budget);
        struct Pools {
            borrow_place::IdPool* ids;
            LoanPool* loans;
            Pools(borrow_place::IdPool& ids, LoanPool& loans)
                : ids(std::exchange(id_pool(), &ids)), loans(std::exchange(loan_pool(), &loans)) {}
            Pools(const Pools&) = delete;
            Pools& operator=(const Pools&) = delete;
            ~Pools() {
                id_pool() = ids;
                loan_pool() = loans;
            }
        } scope_pools(id_table, loan_table);
        struct Symbolic { // sp6e2: RefSets are region handles while this run is sparse
            RefRegions* saved;
            explicit Symbolic(RefRegions* table) : saved(std::exchange(ref_regions(), table)) {}
            Symbolic(const Symbolic&) = delete;
            Symbolic& operator=(const Symbolic&) = delete;
            ~Symbolic() {
                ref_regions() = saved;
            }
        } scope_symbolic(engine == Engine::sparse ? &region_table : nullptr);
        struct Mask { // D186: stale references masked while this run is sparse
            bool saved;
            explicit Mask(bool on) : saved(std::exchange(stale_masked(), on)) {}
            Mask(const Mask&) = delete;
            Mask& operator=(const Mask&) = delete;
            ~Mask() {
                stale_masked() = saved;
            }
        } scope_mask(engine == Engine::sparse);
        try {
            analyse();
            generic_results.publish();
        } catch (const WorkBudgetExceeded&) {
            source.fail("E0002",
                        "borrow analysis of '" + function.name + "' exceeds its work budget (" +
                            std::to_string(borrow_work()) + " > " + std::to_string(budget) +
                            " for " + std::to_string(bytes) +
                            " source bytes); split the function or pass --borrow-work-scale 0",
                        function.span);
        }
        // Only reached when analyse() returned (every error throws Stop out of run()), so the
        // fault hits exactly the bodies analyse() raised nothing on; a rejected body keeps its
        // own error. Raising it before analyse() would leave replaces_parameters unsized, and
        // the E0210 destructor pass indexes [0] (hardening-debt.md, sp6b).
        if (engine == Engine::sparse && sparse_fault() != Fault::off &&
            sparse_fault() != Fault::addressed && sparse_fault() != Fault::close &&
            sparse_fault() != Fault::oracle && sparse_fault() != Fault::lost) {
            source.fail("E9000",
                        "internal error: forced sparse borrow-engine fault in '" + function.name +
                            "' (CRUX_INTERNAL_BORROW_SPARSE_FAULT=" + fault_name(sparse_fault()) +
                            ")",
                        function.span);
        }
    }

  private:
    // Test hook (r4-foundations.md a3): CRUX_INTERNAL_LIVENESS_WORK=1 prints the liveness work
    // per function on stderr, so a test can show it stays linear in the body.
    static bool liveness_work_report() {
        static const bool on = environment_value("CRUX_INTERNAL_LIVENESS_WORK").value_or("") == "1";
        return on;
    }
    // Test hook (a5): CRUX_INTERNAL_CLOSE_CHECK=1 makes close() verify its no-loan shortcut
    // with the full E0204 scan, prune() its death-list walk with a scan of every holder, and
    // the sparse liveness its own invariants (consistency checks for tests; no verdict changes).
    // Test hook (borrow-sparse.md sp5, D410): CRUX_INTERNAL_SPARSE_CROSSCHECK=1 runs the dense
    // oracle pass beside a sparse body and the consistency hooks (static defs, index, permits,
    // region invariants), all off the meter (mismatch -> E9000).
    // Test / A-B hook (sp6i, D422): CRUX_INTERNAL_BORROW_SHARE=0 turns shared head phis off.
    static bool share_disabled() {
        static const bool off = environment_value("CRUX_INTERNAL_BORROW_SHARE").value_or("") == "0";
        return off;
    }
    static bool sparse_crosscheck() {
        static const bool on =
            environment_value("CRUX_INTERNAL_SPARSE_CROSSCHECK").value_or("") == "1";
        return on;
    }
    static bool close_check() {
        static const bool on = environment_value("CRUX_INTERNAL_CLOSE_CHECK").value_or("") == "1";
        return on;
    }
    // Loop forest + intervals + death lists (borrow-sparse.md sp3, D155), charged as it builds.
    void compute_liveness() {
        SiteScope site_scope(Site::edge);
        borrow_cfg::build_into(*function.body, cfg);
        // D401: a reference parameter's signature loans root at the parameter, so a reborrow
        // through it takes a loan there; A holds those parameters too.
        auto& addressed = cfg.addressed;
        for (const auto& parameter : function.parameters) {
            if (parameter.type.contains_borrow()) {
                addressed.insert(
                    std::lower_bound(addressed.begin(), addressed.end(), parameter.symbol),
                    parameter.symbol);
            }
        }
        addressed.erase(std::unique(addressed.begin(), addressed.end()), addressed.end());
        if (engine == Engine::sparse && sparse_fault() == Fault::addressed) {
            addressed.clear(); // test fault: A = {} (D188)
        }
        liveness.emplace(cfg, charge);
        const auto& work = liveness->work;
        if (liveness_work_report()) {
            std::cerr << "liveness-work " << function.name << " blocks=" << work.blocks
                      << " instructions=" << work.instructions << " loops=" << work.loops
                      << " visits=" << work.visits << " transfers=" << work.transfers
                      << " intervals=" << work.intervals << " deaths=" << work.deaths
                      << " versions=" << work.versions << " phis=" << work.phis
                      << " units=" << work.units << " exit_rows=" << work.exit_rows
                      << " exit_points=" << work.exit_points << "\n";
        }
        if (close_check()) {
            liveness->check();
        }
    }
    void analyse() {
        // Sized before anything here can throw (liveness internal errors, the meter): the E0210
        // destructor pass indexes [0] of every body, a failed one too.
        // Cancellation replay must preserve the transitive replacement facts
        // computed from the original bodies.
        if (!cancellation) {
            function.replaces_parameters.assign(function.parameters.size(), false);
            function.replacement_spans.resize(function.parameters.size());
            function.replacement_calls.clear();
        }
        compute_liveness();
        State state;
        carried_parameters.clear();
        carried_nested.clear();
        value_loan_parameter.clear();
        borrowed_carried.clear();
        returned_input_of.clear();
        generic_results.storage(function.result);
        for (size_t index = 0; index < function.parameters.size(); ++index) {
            const auto& parameter = function.parameters[index];
            generic_results.storage(parameter.type);
            parameter_roots[Root::parameter(parameter.symbol)] = index;
            auto value = unknown(parameter.type);
            if (cancellation) {
                check_rollback(parameter.type, value.results, parameter.span,
                               function.generator ? "before the first `next`"
                                                  : "before the first poll");
            }
            if (parameter.type.contains_borrow()) {
                std::vector<std::pair<Projection, Type::Form>> paths;
                borrow_paths(parameter.type, {}, paths);
                // R4b b6: a ref struct's borrowed fields name distinct referents (the caller
                // made them non-conflicting), so each loan roots at its own field path.
                const bool fields = parameter.type.contains_ref_struct();
                for (auto& [at, kind] : paths) {
                    Path path{Root::parameter(parameter.symbol), fields ? at : Projection{}};
                    int id = next_loan(parameter.span);
                    add_loan({std::move(path), kind == Type::MutableReference, parameter.span},
                             true);
                    value_loan_parameter[id] = index;
                    value.references.add({id, {id}, std::move(at)});
                }
            }
            if (parameter.type.reference() && parameter.type.element->contains_borrow()) {
                // R4b b7 (D745): `self: &mut Tokens` -- the referent's loans are distinct
                // referents reached through the parameter's loan (their parent), so reading
                // `self.p` yields them and the outer loan never conflicts with them.
                const int outer = value.references.def().begin()->loan;
                std::vector<std::pair<Projection, Type::Form>> inner;
                borrow_paths(*parameter.type.element, {}, inner);
                auto& carried = carried_parameters[parameter.symbol];
                const auto child = [&](int parent, int id) {
                    if (child_edges
                            .insert((static_cast<uint64_t>(static_cast<uint32_t>(parent)) << 32) |
                                    static_cast<uint32_t>(id))
                            .second) {
                        loan_children[parent].push_back(id);
                    }
                };
                for (auto& [at, kind] : inner) {
                    Projection fields{carried_loans};
                    fields.insert(fields.end(), at.begin(), at.end());
                    const bool exclusive = kind == Type::MutableReference &&
                                           parameter.type.form == Type::MutableReference;
                    int id = next_loan(parameter.span);
                    add_loan(
                        {{Root::parameter(parameter.symbol), fields}, exclusive, parameter.span},
                        true);
                    child(outer, id);
                    // DF.3b slice 5 (D767): a reference field whose referent carries loans
                    // (`f: &F` / `f: &mut F` in a closure env) gets a second carried level.
                    const Type& held = reference_type(*parameter.type.element, at);
                    if (held.reference() && held.element->contains_borrow()) {
                        std::vector<std::pair<Projection, Type::Form>> nested;
                        borrow_paths(*held.element, {}, nested);
                        for (auto& [below, form] : nested) {
                            Projection deeper = fields;
                            deeper.push_back(carried_loans);
                            deeper.insert(deeper.end(), below.begin(), below.end());
                            int inner_id = next_loan(parameter.span);
                            add_loan({{Root::parameter(parameter.symbol), std::move(deeper)},
                                      exclusive && form == Type::MutableReference,
                                      parameter.span},
                                     true);
                            child(id, inner_id);
                            carried_nested[parameter.symbol].push_back(
                                {at, {inner_id, {inner_id, id, outer}, std::move(below)}});
                        }
                    }
                    carried.push_back({id, {id, outer}, std::move(at)});
                }
            }
            store(state, parameter.symbol, parameter.type, std::move(value), scope, parameter.span);
            if (index == 0 && function.linear_consumer) {
                // DF.4a (D-DF2): a consumer ends `self` (its success exits drop it normally);
                // obligations its fields hold stay.
                auto& pending = state.local_mut(parameter.symbol).pending_results;
                expand_toward(pending, {}, true);
                pending.erase_if([](const Projection& at) { return at.empty(); });
            }
        }
        forward(std::move(state));
        if (liveness_work_report()) {
            std::cerr << "forward-work " << function.name << " runs=" << forward_runs
                      << " steps=" << forward_steps << " scans=" << forward_scans
                      << " prune_scans=" << prune_scans << " end_locals=" << end_locals
                      << " phase2=" << phase2_runs << " validations=" << validations
                      << " units=" << borrow_work() << " tables="
                      << id_table.footprint() + loan_table.footprint() + place_index.footprint() +
                             exit_memo_ids + region_table.footprint() + permit_memo.size() +
                             escape_memo.size()
                      << " regions=" << region_table.footprint() << " exit_hits=" << exit_hits
                      << " exit_misses=" << exit_misses << " revives=" << revive_count()
                      << " addressed_misses=" << addressed_misses
                      << " static_defs=" << static_def_count << " pools="
                      << id_table.footprint() + loan_table.footprint() + place_index.footprint()
                      << " dovetail_h=" << dovetail_counts().h
                      << " dovetail_c=" << dovetail_counts().c
                      << " dovetail_cut_units=" << dovetail_counts().cut_units
                      << " shared_joins=" << shared_joins << " oracle_runs=" << oracle_runs
                      << " site_other=" << site_units()[static_cast<size_t>(Site::other)]
                      << " site_version=" << site_units()[static_cast<size_t>(Site::version)]
                      << " site_edge=" << site_units()[static_cast<size_t>(Site::edge)]
                      << " site_interval=" << site_units()[static_cast<size_t>(Site::interval)]
                      << " site_region=" << site_units()[static_cast<size_t>(Site::region)]
                      << " site_hashcons_nodes=" << id_table.footprint() + loan_table.footprint()
                      << "\n";
            dovetail_counts() = {};
        }
    }
};

// D182 (sp6c): the sparse engine decides accept / reject; a body it rejects is replayed with the
// dense engine, whose first error becomes the body's diagnostic (on multi-error bodies phase 1
// can meet a rest-fact error before dense's first, D161). Not replayed: E0002 (a budget
// refusal is the engine's own verdict, and replaying it doubles the cost of the largest bodies),
// E9000 (the fault hook, unless FAULT=replay, D183), an error in another source. A replay the dense
// engine accepts (a verdict difference, the oracle's hard case) keeps the sparse diagnostics.
// `replay` tells the borrow log what happened, incl. the sparse engine's own first error.
struct Replay {
    std::optional<Diagnostic> sparse_first;
    uint64_t sparse_units = 0, micros = 0;
    bool out_of_budget = false;  // the dense replay ran out of the shared budget (E0002 dropped)
    bool addressed_miss = false; // D188: a loan root outside A; the body was rerun dense
    uint64_t miss_partial = 0;   // the sparse run's units before the miss (log `partial`)
    bool small = false;          // D452: a small body checked by the dense engine
};
// D452 (R4a+ perf carry, D177 fallback): a body of at most this many source bytes is checked by
// the dense engine (the D176 oracle), which skips the sparse engine's fixed per-body cost (phase
// 2 re-run, region tables) that dominates small bodies. Dense work on a small body is bounded
// by its size and the same per-body budget; a dense E0002 reruns the body sparse with a fresh
// budget (D403-like, total <= 2 budgets). CRUX_INTERNAL_BORROW_SMALL=<bytes> sets the cutoff
// (0 = off: every body sparse, what the sparse-engine tests pin). Off while a sparse test hook
// runs (CROSSCHECK, SPARSE_FAULT) or an engine is forced (DENSE=1, the fuzz override).
uint64_t small_body_bytes() {
    static const uint64_t bytes = [] {
        const auto value = environment_value("CRUX_INTERNAL_BORROW_SMALL");
        if (!value || value->empty()) {
            return uint64_t{2048};
        }
        uint64_t parsed = 0;
        for (const char c : *value) {
            if (c < '0' || c > '9' || parsed > UINT64_MAX / 10 - 1) {
                return uint64_t{2048};
            }
            parsed = parsed * 10 + static_cast<uint64_t>(c - '0');
        }
        return parsed;
    }();
    return bytes;
}
bool small_dense(const Function& function) {
    static const bool hooks =
        environment_value("CRUX_INTERNAL_SPARSE_CROSSCHECK").value_or("") == "1" ||
        sparse_fault() != Fault::off;
    return !hooks && !engine_override() && borrow_engine() == Engine::sparse &&
           function.span.end - function.span.start <= small_body_bytes();
}
uint64_t elapsed_micros(std::chrono::steady_clock::time_point start) {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                     std::chrono::steady_clock::now() - start)
                                     .count());
}
void check_body(Source& source, Function& function, Program& program, Replay& replay,
                const ReceiverViewLookup* receiver_views = nullptr, size_t current_unit = SIZE_MAX,
                bool cancellation = false, borrow_results::Edges* result_calls = nullptr) {
    const TypeFlagsScope flags_scope(program);
    const Engine engine = borrow_engine();
    const size_t first = source.diagnostics.size();
    // The facts sink's sizes before the body, so a replay can drop the sparse run's facts.
    struct FactsMark {
        BorrowFacts* facts = borrow_facts_sink();
        size_t moves = facts ? facts->moves.size() : 0, loans = facts ? facts->loans.size() : 0,
               uses = facts ? facts->uses.size() : 0;
        void cut() const {
            if (facts) {
                facts->moves.erase(facts->moves.begin() + static_cast<std::ptrdiff_t>(moves),
                                   facts->moves.end());
                facts->loans.erase(facts->loans.begin() + static_cast<std::ptrdiff_t>(loans),
                                   facts->loans.end());
                facts->uses.erase(facts->uses.begin() + static_cast<std::ptrdiff_t>(uses),
                                  facts->uses.end());
            }
        }
    } const mark;
    if (small_dense(function)) {
        try {
            BorrowChecker(source, function, program, Engine::dense, 0, receiver_views, current_unit,
                          result_calls)
                .run(cancellation);
            replay.small = true;
            return;
        } catch (const Stop&) {
            if (source.diagnostics.size() <= first || last_failure().source != &source ||
                source.diagnostics[first].code != "E0002") {
                replay.small = true;
                throw; // the dense verdict is the oracle's: the body's result
            }
        }
        // Dense out of budget: the sparse run below decides, on a fresh meter (the log keeps
        // only the sparse units; the refused dense attempt is bounded by one budget).
        source.diagnostics.erase(source.diagnostics.begin() + static_cast<std::ptrdiff_t>(first),
                                 source.diagnostics.end());
        mark.cut();
    }
    try {
        BorrowChecker(source, function, program, engine, 0, receiver_views, current_unit,
                      result_calls)
            .run(cancellation);
        return;
    } catch (const AddressedMiss&) {
        // D188: the dense rerun's result is the body's whole result (verdict, diagnostics,
        // facts). D403: it gets the full per-body budget once (a fresh meter, not D184's shared
        // one), so a body the dense engine alone accepts is never refused for the sparse run's
        // partial work; total <= 2 budgets, still bounded. The log keeps both runs' units.
        source.diagnostics.erase(source.diagnostics.begin() + static_cast<std::ptrdiff_t>(first),
                                 source.diagnostics.end());
        mark.cut();
        replay.addressed_miss = true;
        // The sparse partial joins the meter on every exit, a rerun that rejects (Stop, E0002
        // included) too: the log's units are both runs' either way.
        struct Carry {
            uint64_t partial = borrow_work();
            Carry() = default;
            Carry(const Carry&) = delete;
            Carry& operator=(const Carry&) = delete;
            ~Carry() {
                borrow_work() = std::min(borrow_work(), UINT64_MAX - partial) + partial;
            }
        } const carry;
        replay.miss_partial = carry.partial;
        BorrowChecker rerun(source, function, program, Engine::dense, 0, receiver_views,
                            current_unit, result_calls);
        rerun.after_addressed_miss();
        rerun.run(cancellation);
        return;
    } catch (const Stop&) {
        if (engine != Engine::sparse || source.diagnostics.size() <= first ||
            last_failure().source != &source || source.diagnostics[first].code == "E0002" ||
            (source.diagnostics[first].code == "E9000" && sparse_fault() != Fault::replay &&
             sparse_fault() != Fault::replay_stop)) {
            throw;
        }
    }
    const auto offset = static_cast<std::ptrdiff_t>(first);
    std::vector<Diagnostic> sparse(source.diagnostics.begin() + offset, source.diagnostics.end());
    source.diagnostics.erase(source.diagnostics.begin() + offset, source.diagnostics.end());
    mark.cut();
    replay.sparse_first = sparse.front();
    replay.sparse_units = borrow_work();
    const auto start = std::chrono::steady_clock::now();
    // The replay continues the sparse run's meter (one budget per body, not two). A replay that
    // runs out of it keeps the sparse diagnostics: the body is rejected either way, and the
    // sparse error is real, where E0002 would only say the diagnostic got too expensive; the
    // borrow log records the cut ("out":true). Any other Stop (E9000 from a check hook, a
    // failure in another source) is the replay's own verdict and propagates unchanged; a Stop
    // that added nothing here gets the sparse diagnostics back, so the rejected body keeps one.
    try {
        if (sparse_fault() == Fault::replay_stop) {
            throw Stop{};
        }
        BorrowChecker(source, function, program, Engine::dense, replay.sparse_units, receiver_views,
                      current_unit, result_calls)
            .run(cancellation);
    } catch (const Stop&) {
        if (source.diagnostics.size() <= first || last_failure().source != &source ||
            source.diagnostics[first].code != "E0002") {
            replay.micros = elapsed_micros(start);
            if (source.diagnostics.size() <= first) {
                source.diagnostics.insert(source.diagnostics.end(), sparse.begin(), sparse.end());
            }
            throw;
        }
        source.diagnostics.erase(source.diagnostics.begin() + offset, source.diagnostics.end());
        replay.out_of_budget = true;
    }
    replay.micros = elapsed_micros(start);
    source.diagnostics.insert(source.diagnostics.end(), sparse.begin(), sparse.end());
    throw Stop{};
}
} // namespace

namespace {
// Test hook (borrow-sparse.md sp1): CRUX_INTERNAL_BORROW_LOG=<dir> appends one JSON line per
// checked body to <dir>/<pid>.jsonl, so tests/borrow_diff.py can compare two compilers body by
// body: BLAKE3 of the source text, function name + start byte, verdict, number of errors, the
// first error (code, primary span, message, related notes), the body's work units and the engine
// (sp6b: "dense" | "sparse", never compared). Output
// only: the pass reads nothing back, so no verdict can change.
class BorrowLog {
  public:
    static BorrowLog* instance() {
        static BorrowLog* log = []() -> BorrowLog* {
            const auto directory = environment_value("CRUX_INTERNAL_BORROW_LOG");
            if (!directory || directory->empty()) {
                return nullptr;
            }
            static BorrowLog single{*directory};
            return &single;
        }();
        return log;
    }
    // A run's sources live until it ends; a later run (an LSP re-check) may reuse an address for
    // other text, so the per-source hash cache starts empty every run.
    void begin_run() {
        std::lock_guard guard(lock);
        hashes.clear();
    }
    // `first` = index of the body's first diagnostic in source.diagnostics (before the body ran).
    // A replayed body (D182) adds "replay":{"code","span","units","us"}: the sparse engine's own
    // first error, the dense replay's units (inside "units"), its wall time and "out":true when
    // the replay ran out of the shared budget (the sparse diagnostics stand).
    void record(const Source& source, const Function& function, size_t first, uint64_t units,
                const Replay& replay) {
        std::lock_guard guard(lock);
        auto [found, fresh] = hashes.try_emplace(&source);
        if (fresh) {
            found->second = hash_hex(source.text);
        }
        const size_t errors =
            source.diagnostics.size() > first ? source.diagnostics.size() - first : 0;
        std::string line = "{\"hash\":" + json_string(found->second) +
                           ",\"function\":" + json_string(function.name) +
                           ",\"start\":" + std::to_string(function.span.start) +
                           ",\"verdict\":" + (errors ? "\"reject\"" : "\"accept\"") +
                           ",\"errors\":" + std::to_string(errors);
        if (errors) {
            const auto& d = source.diagnostics[first];
            line += ",\"code\":" + json_string(d.code) + ",\"span\":[" +
                    std::to_string(d.span.start) + "," + std::to_string(d.span.end) +
                    "],\"message\":" + json_string(d.message) + ",\"related\":[";
            for (size_t i = 0; i < d.related.size(); ++i) {
                const auto& [at, message] = d.related[i];
                line += (i ? "," : "") + std::string("{\"span\":[") +
                        std::to_string(at.bytes.start) + "," + std::to_string(at.bytes.end) +
                        "],\"message\":" + json_string(message) + "}";
            }
            line += ']';
        }
        if (replay.sparse_first) {
            const auto& d = *replay.sparse_first;
            line += ",\"replay\":{\"code\":" + json_string(d.code) + ",\"span\":[" +
                    std::to_string(d.span.start) + "," + std::to_string(d.span.end) +
                    "],\"units\":" + std::to_string(units - replay.sparse_units) +
                    ",\"us\":" + std::to_string(replay.micros) +
                    (replay.out_of_budget ? ",\"out\":true}" : "}");
        }
        if (replay.addressed_miss) {
            line += ",\"miss\":true,\"partial\":" + std::to_string(replay.miss_partial);
        }
        line += ",\"units\":" + std::to_string(units) + ",\"engine\":" +
                (borrow_engine() == Engine::sparse && !replay.small ? "\"sparse\"" : "\"dense\"") +
                (replay.small ? ",\"small\":true" : "") + "}\n";
        out << line;
        out.flush();
    }

  private:
    explicit BorrowLog(const std::string& directory) {
        const std::filesystem::path folder(directory);
        std::error_code ignored;
        std::filesystem::create_directories(folder, ignored);
#ifdef _WIN32
        const auto pid = static_cast<unsigned long long>(_getpid());
#else
        const auto pid = static_cast<unsigned long long>(getpid());
#endif
        out.open(folder / (std::to_string(pid) + ".jsonl"), std::ios::app | std::ios::binary);
    }
    std::mutex lock;
    std::ofstream out;
    std::unordered_map<const Source*, std::string> hashes;
};

// One recovery per function (D201). D100: a refused (or rejected) body's units count too.
// `root_only` (D241): only units[0]'s functions are checked; the other units' replacement bits
// are final already, and nothing they call is in units[0] (nothing imports the root), so only
// the root's bits can still change.
const Structure* rv_lookup_struct(const Program& program, const Type& type) {
    if (!program.structures || type.form != Type::Named) {
        return nullptr;
    }
    const std::string& full = type.name.str();
    if (const auto found = program.structures->find(full); found != program.structures->end()) {
        return found->second;
    }
    if (const size_t lt = full.find('<'); lt != std::string::npos) {
        if (const auto found = program.structures->find(std::string_view(full).substr(0, lt));
            found != program.structures->end()) {
            return found->second;
        }
    }
    return nullptr;
}

bool rv_eligible_method(const Program& program, const Function& f, const Structure*& out_struct) {
    out_struct = nullptr;
    if (!f.body || f.summary_skipped || f.lazy_body.end > f.lazy_body.start || f.placeholder ||
        f.partial_body || f.default_body_template || !f.receiver || f.parameters.empty() ||
        !f.parameters[0].type.reference() || !f.parameters[0].type.element ||
        f.c_abi != Function::CAbi::None || !f.destructor_target.empty() || f.closure ||
        f.async_function || f.generator || f.fresh_loan || f.carried_view || f.foreign_symbol ||
        f.foreign_table || f.store_into) {
        return false;
    }
    const Structure* st = rv_lookup_struct(program, *f.parameters[0].type.element);
    if (!st || st->c_union || st->c_opaque || st->c_enum || st->ref_struct) {
        return false;
    }
    out_struct = st;
    return true;
}

bool rv_merge_entry(std::vector<ReceiverViewEntry>& entries, const ReceiverViewEntry& entry) {
    for (const auto& existing : entries) {
        if (existing.field_indices.size() <= entry.field_indices.size() &&
            std::equal(existing.field_indices.begin(), existing.field_indices.end(),
                       entry.field_indices.begin()) &&
            (existing.exclusive || !entry.exclusive)) {
            return false;
        }
    }
    bool merged = false;
    bool changed = false;
    size_t out = 0;
    for (size_t i = 0; i < entries.size(); ++i) {
        auto& existing = entries[i];
        if (existing.field_indices == entry.field_indices) {
            if (entry.exclusive && !existing.exclusive) {
                existing.exclusive = true;
                changed = true;
            }
            if (out != i) {
                entries[out] = std::move(existing);
            }
            ++out;
            merged = true;
            continue;
        }
        if (entry.field_indices.size() < existing.field_indices.size() &&
            std::equal(entry.field_indices.begin(), entry.field_indices.end(),
                       existing.field_indices.begin()) &&
            (entry.exclusive || !existing.exclusive)) {
            changed = true;
            continue;
        }
        if (out != i) {
            entries[out] = std::move(existing);
        }
        ++out;
    }
    entries.resize(out);
    if (!merged) {
        entries.push_back(entry);
        changed = true;
    }
    return changed;
}

bool rv_covered_by(const ReceiverView& written, const ReceiverViewEntry& used) {
    for (const auto& allow : written.entries) {
        if (allow.field_indices.size() <= used.field_indices.size() &&
            std::equal(allow.field_indices.begin(), allow.field_indices.end(),
                       used.field_indices.begin()) &&
            (allow.exclusive || !used.exclusive)) {
            return true;
        }
    }
    return false;
}

std::string rv_format_field(const Structure* root, const std::vector<size_t>& path) {
    std::string out;
    const Structure* cur = root;
    for (size_t idx : path) {
        if (!cur || idx >= cur->fields.size()) {
            return out.empty() ? "?" : out;
        }
        if (!out.empty()) {
            out += '.';
        }
        out += cur->fields[idx].name;
        cur = nullptr; // only resolve deeper if needed; field_indices below root
    }
    return out;
}

std::string rv_format_entry_names(const Program& program, const Structure* root,
                                  const ReceiverViewEntry& entry) {
    if (!entry.field_names.empty()) {
        std::string out;
        for (const auto& n : entry.field_names) {
            if (!out.empty()) {
                out += '.';
            }
            out += n;
        }
        return out;
    }
    std::string out;
    const Structure* cur = root;
    for (size_t idx : entry.field_indices) {
        if (!cur || idx >= cur->fields.size()) {
            return out.empty() ? rv_format_field(root, entry.field_indices) : out;
        }
        if (!out.empty()) {
            out += '.';
        }
        out += cur->fields[idx].name;
        cur = rv_lookup_struct(program, cur->fields[idx].type);
    }
    return out;
}

struct RvSelfInfo {
    bool whole = false;
    Span whole_span{};
    std::vector<ReceiverViewEntry> entries;
    std::vector<std::pair<const Function*, Span>> edges;
};

struct RvMethodWalk {
    const Program& program;
    const ReceiverViewLookup& lookup;
    const Structure* st;
    size_t unit_idx;
    int self_sym;
    RvSelfInfo info;
    std::vector<size_t> rev_scratch;
    std::vector<size_t> chain_scratch;

    bool extract_member_chain(const Expr& e, std::vector<size_t>& out_indices) {
        rev_scratch.clear();
        const Expr* at = &e;
        while (at->kind == Expr::Member) {
            if (!at->is_place || at->union_member || at->field_indices.empty() ||
                at->args.empty() || !at->args[0]) {
                return false;
            }
            rev_scratch.push_back(at->field_indices[0]);
            at = at->args[0].get();
        }
        if (at->kind != Expr::Dereference || at->args.size() != 1 || !at->args[0] ||
            at->args[0]->kind != Expr::Name || at->args[0]->symbol != self_sym ||
            !at->args[0]->link_name.empty()) {
            return false;
        }
        out_indices.assign(rev_scratch.rbegin(), rev_scratch.rend());
        const Structure* cur = st;
        for (size_t k = 0; k < out_indices.size(); ++k) {
            if (!cur || cur->c_union || out_indices[k] >= cur->fields.size()) {
                return false;
            }
            if (k + 1 < out_indices.size()) {
                cur = rv_lookup_struct(program, cur->fields[out_indices[k]].type);
            }
        }
        return !out_indices.empty();
    }

    bool is_whole_self_receiver(const Expr& arg) const {
        const Expr* p = &arg;
        if (p->kind == Expr::Borrow || p->kind == Expr::Move) {
            if (p->args.size() != 1 || !p->args[0]) {
                return false;
            }
            p = p->args[0].get();
        }
        if (p->kind == Expr::Dereference && p->args.size() == 1 && p->args[0]) {
            p = p->args[0].get();
        }
        return p->kind == Expr::Name && p->symbol == self_sym && p->link_name.empty();
    }

    void mark_whole(Span sp) {
        if (!info.whole) {
            info.whole = true;
            info.whole_span = sp;
        }
    }

    void walk_expr(const Expr& e, bool exclusive_ctx) {
        if (e.kind == Expr::Member) {
            chain_scratch.clear();
            if (extract_member_chain(e, chain_scratch)) {
                ReceiverViewEntry entry;
                entry.field_indices = chain_scratch;
                entry.exclusive = exclusive_ctx;
                entry.span = e.span;
                rv_merge_entry(info.entries, entry);
                return;
            }
        }
        switch (e.kind) {
        case Expr::Name:
            if (e.symbol == self_sym && e.link_name.empty()) {
                mark_whole(e.span);
            }
            return;
        case Expr::Borrow: {
            const bool mut = e.type.form == Type::MutableReference;
            if (!e.args.empty() && e.args[0]) {
                walk_expr(*e.args[0], mut);
            }
            return;
        }
        case Expr::RawAddress: {
            const bool mut = e.type.form == Type::Pointer;
            if (!e.args.empty() && e.args[0]) {
                walk_expr(*e.args[0], mut);
            }
            return;
        }
        case Expr::Subslice:
            if (!e.args.empty() && e.args[0]) {
                walk_expr(*e.args[0], e.type.form == Type::MutableReference);
            }
            for (size_t ai = 1; ai < e.args.size(); ++ai) {
                if (e.args[ai]) {
                    walk_expr(*e.args[ai], false);
                }
            }
            return;
        case Expr::Move:
            if (!e.args.empty() && e.args[0]) {
                walk_expr(*e.args[0], true);
            }
            return;
        case Expr::Index:
            if (!e.args.empty() && e.args[0]) {
                walk_expr(*e.args[0], exclusive_ctx);
            }
            for (size_t ai = 1; ai < e.args.size(); ++ai) {
                if (e.args[ai]) {
                    walk_expr(*e.args[ai], false);
                }
            }
            return;
        case Expr::Call: {
            size_t start_arg = 0;
            if (e.dyn_slot == -1 && !e.args.empty() && e.args[0] &&
                is_whole_self_receiver(*e.args[0])) {
                const Function* callee = nullptr;
                size_t callee_unit = SIZE_MAX;
                if (e.instance_call && e.instance_call->generic) {
                    callee = e.instance_call->generic;
                    if (const auto u = lookup.unit_of.find(callee); u != lookup.unit_of.end()) {
                        callee_unit = u->second;
                    }
                } else if (!e.link_name.empty()) {
                    if (const auto it = lookup.by_link.find(e.link_name);
                        it != lookup.by_link.end()) {
                        callee_unit = it->second.first;
                        callee = it->second.second;
                    }
                }
                const Structure* callee_st = nullptr;
                if (callee && callee->receiver && !callee->parameters.empty() &&
                    callee->parameters[0].type.reference() && callee->parameters[0].type.element) {
                    callee_st = rv_lookup_struct(program, *callee->parameters[0].type.element);
                }
                if (callee && callee_st == st) {
                    start_arg = 1;
                    if (callee_unit == unit_idx) {
                        info.edges.emplace_back(callee, e.span);
                    } else if (callee->exported_receiver_view.active) {
                        for (auto ce : callee->exported_receiver_view.entries) {
                            ce.span = e.span;
                            rv_merge_entry(info.entries, ce);
                        }
                    } else {
                        mark_whole(e.span);
                    }
                }
            }
            for (size_t ai = start_arg; ai < e.args.size(); ++ai) {
                if (e.args[ai]) {
                    walk_expr(*e.args[ai], e.args[ai]->type.form == Type::MutableReference);
                }
            }
            for (const auto& arm : e.arms) {
                if (arm->guard) {
                    walk_expr(*arm->guard, false);
                }
                if (arm->body) {
                    walk_stmt(*arm->body);
                }
                if (arm->expr) {
                    walk_expr(*arm->expr, false);
                }
            }
            return;
        }
        case Expr::Member:
        case Expr::Dereference:
            if (!e.args.empty() && e.args[0]) {
                walk_expr(*e.args[0], exclusive_ctx);
            }
            return;
        default:
            for (const auto& a : e.args) {
                if (a) {
                    walk_expr(*a, false);
                }
            }
            for (const auto& arm : e.arms) {
                if (arm->guard) {
                    walk_expr(*arm->guard, false);
                }
                if (arm->body) {
                    walk_stmt(*arm->body);
                }
                if (arm->expr) {
                    walk_expr(*arm->expr, false);
                }
            }
            return;
        }
    }

    void walk_stmt(const Stmt& s) {
        if (s.kind == Stmt::Assign) {
            if (s.place) {
                walk_expr(*s.place, true);
            }
            if (s.expr) {
                walk_expr(*s.expr, false);
            }
        } else {
            if (s.condition) {
                walk_expr(*s.condition, false);
            }
            if (s.place) {
                walk_expr(*s.place, false);
            }
            if (s.expr) {
                walk_expr(*s.expr, false);
            }
        }
        for (const auto& child : s.statements) {
            if (child) {
                walk_stmt(*child);
            }
        }
        if (s.body) {
            walk_stmt(*s.body);
        }
        if (s.otherwise) {
            walk_stmt(*s.otherwise);
        }
        if (s.init) {
            walk_stmt(*s.init);
        }
        if (s.increment) {
            walk_stmt(*s.increment);
        }
    }
};

void infer_receiver_views(Program& program, const ReceiverViewLookup& lookup,
                          const std::vector<size_t>& order, size_t workers) {
    struct UnitMethod {
        size_t unit_idx;
        Function* fn;
        const Structure* st;
        RvSelfInfo info;
    };
    std::vector<std::vector<UnitMethod>> per_unit(order.size());
    const auto scan_unit = [&](size_t oi) {
        const size_t unit_idx = order[oi];
        auto& unit = *program.units[unit_idx];
        auto& out = per_unit[oi];
        auto register_fn = [&](Function& f) {
            f.inferred_receiver_view = {};
            const Structure* st = nullptr;
            if (!rv_eligible_method(program, f, st)) {
                return;
            }
            const int self_sym = f.parameters[0].symbol;
            if (self_sym < 0) {
                return;
            }
            RvMethodWalk walker{program, lookup, st, unit_idx, self_sym, {}, {}, {}};
            walker.walk_stmt(*f.body);
            out.push_back({unit_idx, &f, st, std::move(walker.info)});
        };
        for (auto& f : unit.module.functions) {
            register_fn(f);
        }
        for (auto& fp : unit.module.synthesized_methods) {
            if (fp) {
                register_fn(*fp);
            }
        }
    };
    if (workers > 1 && order.size() >= 4 && !thread_scopes_bound()) {
        const auto errors = run_frontend_pool(workers, order.size(), [&](size_t oi) {
            scan_unit(oi);
            return true;
        });
        for (const auto& err : errors) {
            if (err) {
                std::rethrow_exception(err);
            }
        }
    } else {
        for (size_t oi = 0; oi < order.size(); ++oi) {
            scan_unit(oi);
        }
    }
    size_t total_methods = 0;
    for (const auto& v : per_unit) {
        total_methods += v.size();
    }
    if (total_methods == 0) {
        return;
    }
    std::unordered_map<Function*, RvSelfInfo> info_map;
    info_map.reserve(total_methods);
    std::vector<std::tuple<size_t, Function*, const Structure*>> methods;
    methods.reserve(total_methods);
    for (auto& v : per_unit) {
        for (auto& m : v) {
            info_map.emplace(m.fn, std::move(m.info));
            methods.emplace_back(m.unit_idx, m.fn, m.st);
        }
    }
    // Monotone worklist fixpoint across same-unit call edges.
    bool changed = true;
    while (changed) {
        changed = false;
        for (const auto& [unit_idx, f, st] : methods) {
            (void)unit_idx;
            (void)st;
            auto& caller_info = info_map.at(f);
            if (caller_info.whole) {
                continue;
            }
            for (const auto& [callee, call_span] : caller_info.edges) {
                auto callee_it = info_map.find(const_cast<Function*>(callee));
                if (callee_it == info_map.end() || callee_it->second.whole) {
                    caller_info.whole = true;
                    caller_info.whole_span = call_span;
                    changed = true;
                    break;
                }
                for (auto ce : callee_it->second.entries) {
                    ce.span = call_span;
                    if (rv_merge_entry(caller_info.entries, ce)) {
                        changed = true;
                    }
                }
            }
        }
    }
    for (const auto& [unit_idx, f, st] : methods) {
        auto& info = info_map.at(f);
        if (!info.whole) {
            f->inferred_receiver_view.active = true;
            f->inferred_receiver_view.entries = info.entries;
        } else {
            f->inferred_receiver_view = {};
        }
        if (f->receiver_view_written && f->exported_receiver_view.active) {
            auto& source = *program.units[unit_idx]->source;
            recover(source, [&] {
                if (info.whole) {
                    source.fail("E0201",
                                "method body uses whole `self`, which exceeds its written "
                                "receiver view",
                                info.whole_span);
                }
                for (const auto& used : info.entries) {
                    if (!rv_covered_by(f->exported_receiver_view, used)) {
                        const std::string field = rv_format_entry_names(program, st, used);
                        source.fail("E0201",
                                    std::string(used.exclusive ? "method mutably borrows `self."
                                                               : "method borrows `self.") +
                                        field + "`, which is not permitted by its receiver view",
                                    used.span);
                    }
                }
            });
        }
    }
}

ReceiverViewLookup::ReceiverViewLookup(const Program& program) {
    size_t total_fns = 0;
    for (const auto& u : program.units) {
        total_fns += u->module.functions.size() + u->module.synthesized_methods.size();
    }
    unit_of.reserve(total_fns);
    by_link.reserve(total_fns);
    for (size_t u = 0; u < program.units.size(); ++u) {
        const auto& unit = *program.units[u];
        const auto contains_role = [&](LangItem role) {
            return std::ranges::any_of(unit.module.structures, [&](const Structure& decl) {
                return program.lang_struct(role) == &decl;
            });
        };
        const bool local_tasks = unit.shipped_std && program.lang_struct(LangItem::Task) &&
                                 contains_role(LangItem::Task) &&
                                 contains_role(LangItem::LocalExecutor);
        for (const auto& f : program.units[u]->module.functions) {
            // The trusted contract covers only these declarations in the
            // defining unit of both sealed types. Callers use identity.
            if (local_tasks && f.public_symbol && !f.poisoned) {
                if (f.name == "Task.new" && f.parameters.size() == 1) {
                    task_new = &f;
                } else if (f.name == "Task.take" && f.parameters.size() == 1) {
                    task_take = &f;
                } else if (f.name == "LocalExecutor.spawn_in" && f.parameters.size() == 2) {
                    task_spawn = &f;
                } else if (f.name == "LocalExecutor.run" && f.parameters.size() == 1) {
                    task_run = &f;
                }
            }
            unit_of.emplace(&f, u);
            if (!f.link_name.empty()) {
                by_link.emplace(f.link_name, std::pair{u, &f});
            }
        }
        for (const auto& fp : program.units[u]->module.synthesized_methods) {
            if (fp) {
                unit_of.emplace(fp.get(), u);
                if (!fp->link_name.empty()) {
                    by_link.emplace(fp->link_name, std::pair{u, fp.get()});
                }
            }
        }
    }
}

void check_borrow_functions(Program& program, uint64_t& work, bool root_only,
                            const std::vector<size_t>* only_units = nullptr) {
    BorrowLog* const log = BorrowLog::instance();
    if (log) {
        log->begin_run();
    }
    std::vector<uint8_t> visit_mask;
    if (only_units) {
        visit_mask.assign(program.units.size(), 0);
        for (const size_t u : *only_units) {
            if (u < visit_mask.size()) {
                visit_mask[u] = 1;
            }
        }
    }
    const auto visits = [&](size_t index) {
        if (only_units) {
            return index < visit_mask.size() && visit_mask[index] != 0;
        }
        if (root_only) {
            return index == 0;
        }
        return index < program.units.size() && !program.units[index]->snapshot_hydrated;
    };
    std::vector<size_t> order;
    if (only_units) {
        order.reserve(only_units->size());
        for (const size_t u : program.order) {
            if (visits(u)) {
                order.push_back(u);
            }
        }
    } else if (root_only) {
        order = {0};
    } else {
        order.reserve(program.order.size());
        for (const size_t u : program.order) {
            if (visits(u)) {
                order.push_back(u);
            }
        }
    }
    // P2 b4: a summarized unit's plain bodies keep their recorded bits and are not walked; a
    // plain body that reports here is never summarized.
    auto* const summaries = (root_only || only_units) ? nullptr : program.body_summaries;
    if (summaries) {
        apply_summary_bits(program);
    }
    const ReceiverViewLookup rv_lookup(program);
    const size_t rv_workers = frontend_workers(order.size());
    infer_receiver_views(program, rv_lookup, order, rv_workers);
    // One unit's bodies in order; `spent` sums their meter readings (saturating).
    std::vector<borrow_results::Edges> result_calls(program.units.size());
    const auto check_unit = [&](size_t index, uint64_t& spent) {
        result_calls[index].clear();
        if (summaries && summaries->trace) {
            summaries->observations[index].borrow_reports.clear();
        }
        const auto add_work = [&] {
            spent = borrow_work() > UINT64_MAX - spent ? UINT64_MAX : spent + borrow_work();
        };
        auto& unit = *program.units[index];
        const progress::Step step(&unit.module.name);
        const bool skipped = summaries && summaries->skips(index);
        auto check_fn = [&](Function& function) {
            if (function.c_abi == Function::CAbi::Extern || function.builtin) {
                // R6a.1: no body; C never replaces a Crux owner through a parameter.
                function.replaces_parameters.assign(function.parameters.size(), false);
                function.replacement_spans.assign(function.parameters.size(), Span{});
                return;
            }
            const bool plain = summaries && summary_plain_function(function);
            if (plain && skipped && function.summary_skipped) {
                return; // a4b: a skipped unit's copied bodies are still walked
            }
            const size_t first = unit.source->diagnostics.size();
            const size_t warned = unit.source->warnings.size();
            // A plain body that reports anything makes its unit unsummarizable (P2 b4).
            const auto taint = [&] {
                if (plain && (unit.source->diagnostics.size() != first ||
                              unit.source->warnings.size() != warned)) {
                    summaries->tainted[index] = 1;
                    if (summaries->trace) {
                        summaries->observations[index].borrow_reports.push_back(&function);
                    }
                }
            };
            Replay replay;
            try {
                recover(*unit.source, [&] {
                    check_body(*unit.source, function, program, replay, &rv_lookup, index, false,
                               &result_calls[index]);
                });
            } catch (const Stop&) {
                taint();
                add_work();
                if (log) {
                    log->record(*unit.source, function, first, borrow_work(), replay);
                }
                throw;
            }
            taint();
            add_work();
            if (log) {
                log->record(*unit.source, function, first, borrow_work(), replay);
            }
        };
        for (auto& function : unit.module.functions) {
            check_fn(function);
        }
        for (auto& function : unit.module.synthesized_methods) {
            check_fn(*function);
        }
    };
    // P2 b3 (D-P2.42): units on the frontend pool. A body writes only its own Function's
    // replacement fields and its unit's diagnostics; the engine state is thread_local. Kept
    // serial for the hooks whose output order is per run (borrow log, facts sink, liveness
    // report), a forced engine (thread_local) and bound thread scopes (editor cancellation,
    // spellings). Any escape (error limit Stop, internal error) rolls the units back and the
    // serial loop reruns them, so the outcome is always the serial one.
    static const bool liveness_report =
        environment_value("CRUX_INTERNAL_LIVENESS_WORK").value_or("") == "1";
    const progress::Scope stage(progress::Stage::borrow, order.size());
    const size_t workers = frontend_workers(order.size());
    const bool parallel = workers > 1 && !log && !borrow_facts_sink() && !engine_override() &&
                          !liveness_report && !thread_scopes_bound();
    bool done = false;
    if (parallel) {
        struct Mark {
            size_t diagnostics, warnings;
            uint8_t tainted;
        };
        std::vector<Mark> marks;
        marks.reserve(order.size());
        for (size_t index : order) {
            const auto& source = *program.units[index]->source;
            marks.push_back({source.diagnostics.size(), source.warnings.size(),
                             summaries ? summaries->tainted[index] : uint8_t{0}});
        }
        std::vector<uint64_t> spent(order.size(), 0);
        // LPT scheduling: dispatch heaviest units first so large stdlib modules do not straggle
        // at the end of topological post-order; diagnostics and work still adopt in exact `order`.
        std::vector<size_t> work_order(order.size());
        for (size_t i = 0; i < order.size(); ++i) {
            work_order[i] = i;
        }
        std::sort(work_order.begin(), work_order.end(), [&](size_t a, size_t b) {
            const auto& ua = *program.units[order[a]];
            const auto& ub = *program.units[order[b]];
            const size_t sa = ua.source ? ua.source->text.size() : 0;
            const size_t sb = ub.source ? ub.source->text.size() : 0;
            if (sa != sb) {
                return sa > sb;
            }
            return a < b;
        });
        const auto errors = run_frontend_pool(workers, order.size(), [&](size_t k) {
            const size_t i = work_order[k];
            check_unit(order[i], spent[i]);
            return true;
        });
        done = std::ranges::none_of(errors, [](const auto& error) { return error != nullptr; });
        for (size_t i = 0; i < order.size(); ++i) {
            auto& source = *program.units[order[i]]->source;
            if (done) {
                adopt_failures(source, marks[i].diagnostics); // renumbered in unit order
                work = spent[i] > UINT64_MAX - work ? UINT64_MAX : work + spent[i];
                continue;
            }
            source.diagnostics.erase(source.diagnostics.begin() +
                                         static_cast<std::ptrdiff_t>(marks[i].diagnostics),
                                     source.diagnostics.end());
            source.warnings.erase(source.warnings.begin() +
                                      static_cast<std::ptrdiff_t>(marks[i].warnings),
                                  source.warnings.end());
            if (summaries) {
                summaries->tainted[order[i]] = marks[i].tainted;
            }
        }
    }
    if (!done) {
        progress::reset_counts(order.size()); // the serial rerun counts every unit again
        for (size_t index : order) {
            uint64_t spent = 0;
            struct Add {
                uint64_t& work;
                uint64_t& spent;
                ~Add() {
                    work = spent > UINT64_MAX - work ? UINT64_MAX : work + spent;
                }
            } const add{work, spent};
            check_unit(index, spent);
        }
    }
    if (summaries && summaries->trace) {
        BodyEffects effects;
        effects.add(SummaryEffect::BorrowDiagnostic);
        for (auto& observation : summaries->observations) {
            for (const Function* function : observation.borrow_reports) {
                observation.record(*function, effects);
            }
            observation.borrow_reports.clear();
        }
    }
    {
        // Result obligations can cross units, so meter the serial graph as
        // one pass at the normal per-pass ceiling, outside the body meters.
        const MeterPause saved;
        borrow_work() = 0;
        borrow_budget() = work_budget(UINT64_MAX, borrow_work_scale());
        try {
            borrow_results::validate(program, result_calls, charge);
        } catch (const WorkBudgetExceeded&) {
            program.units.front()->source->fail(
                "E0002", "generic result obligations exceed the borrow work budget", {});
        }
        work = std::min(work, UINT64_MAX - borrow_work()) + borrow_work();
    }
    struct Caller {
        Function* function;
        size_t parameter;
        Span span;
    };
    struct CallerKeyHash {
        size_t operator()(const std::pair<std::string_view, size_t>& k) const noexcept {
            return std::hash<std::string_view>{}(k.first) ^ (k.second * 0x9e3779b97f4a7c15ULL);
        }
    };
    std::unordered_map<std::pair<std::string_view, size_t>, std::vector<Caller>, CallerKeyHash>
        callers;
    std::vector<std::pair<Function*, size_t>> pending;
    for (size_t index = 0; index < program.units.size(); ++index) {
        const auto& unit = program.units[index];
        auto note_edges = [&](Function& function) {
            for (size_t i = 0; i < function.replaces_parameters.size(); ++i) {
                if (function.replaces_parameters[i]) {
                    pending.emplace_back(&function, i);
                }
            }
            if (!visits(index)) {
                return;
            }
            for (const auto& edge : function.replacement_calls) {
                callers[{std::string_view(edge.callee), edge.callee_parameter}].push_back(
                    {&function, edge.parameter, edge.span});
            }
        };
        for (auto& function : unit->module.functions) {
            note_edges(function);
        }
        for (auto& function : unit->module.synthesized_methods) {
            note_edges(*function);
        }
    }
    // Every parameter bit changes at most once, including through mutually recursive calls.
    for (size_t i = 0; i < pending.size(); ++i) {
        auto [callee, parameter] = pending[i];
        auto found = callers.find({std::string_view(callee->link_name), parameter});
        if (found == callers.end()) {
            continue;
        }
        for (const auto& caller : found->second) {
            if (!caller.function->replaces_parameters[caller.parameter]) {
                caller.function->replaces_parameters[caller.parameter] = true;
                caller.function->replacement_spans[caller.parameter] = caller.span;
                pending.emplace_back(caller.function, caller.parameter);
            }
        }
    }
    for (size_t index = 0; index < program.units.size(); ++index) {
        if (!visits(index)) {
            continue;
        }
        const auto& unit = program.units[index];
        for (const auto& function : unit->module.functions) {
            recover(*unit->source, [&] {
                if (!function.destructor_target.empty() && !function.replaces_parameters.empty() &&
                    function.replaces_parameters[0]) {
                    unit->source->fail("E0210",
                                       "a destructor cannot replace the object being destroyed, "
                                       "including through a helper call",
                                       function.replacement_spans[0]);
                }
            });
        }
    }
}
} // namespace

void set_borrow_engine_for_testing(std::optional<bool> dense) {
    engine_override() =
        dense ? std::optional<Engine>(*dense ? Engine::dense : Engine::sparse) : std::nullopt;
}

void check_frame_cancellation(Program& program, Source& source, Function& function) {
    const ReceiverViewLookup views(program);
    const auto unit =
        std::ranges::find_if(program.units, [&](const auto& u) { return u->source == &source; });
    Replay replay;
    check_body(source, function, program, replay, &views,
               static_cast<size_t>(unit - program.units.begin()), true);
}

static void recheck_instance_borrows(Program& program, size_t unit, Function& instance,
                                     const ReceiverViewLookup& views) {
    auto& source = *program.units[unit]->source;
    const size_t first = source.diagnostics.size();
    Replay replay;
    std::optional<Diagnostic> broken;
    try {
        recover(source, [&] { check_body(source, instance, program, replay, &views, unit); });
    } catch (const Stop&) { // NOLINT(bugprone-empty-catch): Stop follows a recorded diagnostic,
                            // read just below and turned into the E9000 recheck report
    }
    if (source.diagnostics.size() > first) {
        broken = source.diagnostics[first];
        source.diagnostics.resize(first);
    }
    if (broken) {
        source.fail("E9000",
                    "internal compiler error: instance '" + instance.link_name +
                        "' fails the borrow check its generic passed: " + broken->code + " " +
                        broken->message + "; please report",
                    broken->span);
    }
}

std::function<void(size_t, Function&)> instance_borrow_checker(Program& program) {
    // Receiver views apply even when the program has no Task effects. Index callees once,
    // as in check_borrow_functions, then use each instance's defining unit for visibility.
    const auto views = std::make_shared<const ReceiverViewLookup>(program);
    return [&program, views](size_t unit, Function& instance) {
        recheck_instance_borrows(program, unit, instance, *views);
    };
}

void check_borrows(Program& program, uint64_t& work, bool root_only, BorrowFacts* facts) {
    // R3d.5 (D260): the facts sink for this check; one fact per site after the fixpoints.
    struct Sink {
        BorrowFacts* facts;
        BorrowFacts* outer; // a check nested in another one (or a test) gets its sink back
        explicit Sink(BorrowFacts* to) : facts(to), outer(borrow_facts_sink()) {
            borrow_facts_sink() = to;
        }
        Sink(const Sink&) = delete;
        Sink& operator=(const Sink&) = delete;
        ~Sink() {
            borrow_facts_sink() = outer;
            if (facts) {
                try {
                    dedupe_borrow_facts(*facts);
                } catch (...) { // a destructor never throws: out of memory leaves raw facts
                    facts->uses.clear();
                }
            }
        }
    } const sink(facts);
    // The TypeFlags memos answer for this run only (types and traits are final while it lasts).
    struct Run {
        Program& program;
        uint64_t outer;
        explicit Run(Program& p) : program(p), outer(p.borrow_run) {
            program.borrow_run = ++borrow_runs;
        }
        Run(const Run&) = delete;
        Run& operator=(const Run&) = delete;
        ~Run() {
            program.borrow_run = outer;
        }
    } const run(program);
    // Diagnostics reach the entry source once, in report order (D202); any error stops the
    // build after every function was checked.
    auto& entry = *program.units[0]->source;
    const size_t entry_start = entry.diagnostics.size();
    std::vector<std::pair<const Source*, size_t>> starts;
    starts.reserve(program.units.size());
    for (const auto& unit : program.units) {
        starts.emplace_back(unit->source, unit->source->diagnostics.size());
    }
    try {
        if (!root_only) {
            program.borrows_checked = false;
        }
        check_borrow_functions(program, work, root_only && program.borrows_checked);
        program.borrows_checked = true;
    } catch (const Stop&) {
        merge_diagnostics(entry, entry_start, starts);
        spell_item_paths(program, entry, entry_start);
        throw;
    }
    merge_diagnostics(entry, entry_start, starts);
    spell_item_paths(program, entry, entry_start);
    if (entry.diagnostics.size() > entry_start) {
        throw Stop{};
    }
}

void check_borrows_units(Program& program, const std::vector<size_t>& units, uint64_t& work) {
    if (units.empty() || program.units.empty()) {
        return;
    }
    struct Run {
        Program& program;
        uint64_t outer;
        explicit Run(Program& p) : program(p), outer(p.borrow_run) {
            program.borrow_run = ++borrow_runs;
        }
        Run(const Run&) = delete;
        Run& operator=(const Run&) = delete;
        ~Run() {
            program.borrow_run = outer;
        }
    } const run(program);
    auto& entry = *program.units[0]->source;
    const size_t entry_start = entry.diagnostics.size();
    std::vector<std::pair<const Source*, size_t>> starts;
    starts.reserve(program.units.size());
    for (const auto& unit : program.units) {
        starts.emplace_back(unit->source, unit->source->diagnostics.size());
    }
    try {
        check_borrow_functions(program, work, false, &units);
    } catch (const Stop&) {
        merge_diagnostics(entry, entry_start, starts);
        spell_item_paths(program, entry, entry_start);
        throw;
    }
    merge_diagnostics(entry, entry_start, starts);
    spell_item_paths(program, entry, entry_start);
    if (entry.diagnostics.size() > entry_start) {
        throw Stop{};
    }
}
} // namespace crux
