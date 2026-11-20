#include "borrow_cfg.hpp"
#include "crux.hpp"

#include <unordered_map>
#include <unordered_set>

namespace crux {
namespace {
using Live = std::set<int>;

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
    bool operator==(const Facts&) const = default;
    bool operator<(const Facts& other) const {
        return values < other.values;
    }
};

// Temporary (a3 diff hook): nodes the old walk visits, for the linear-work comparison.
uint64_t& old_liveness_visits() {
    thread_local uint64_t visits = 0;
    return visits;
}
Live expression_liveness(Source& source, Expr& e, Live live, bool address = false) {
    ++old_liveness_visits();
    e.live_after.assign(live.begin(), live.end());
    if (e.kind == Expr::Match) {
        Live branches;
        for (auto& arm : e.arms) {
            auto branch = expression_liveness(source, *arm->expr, live);
            arm->live_before.assign(branch.begin(), branch.end());
            for (int symbol : arm->symbols) {
                branch.erase(symbol);
            }
            branches.insert(branch.begin(), branch.end());
        }
        return expression_liveness(source, *e.args[0], std::move(branches));
    }
    for (auto it = e.args.rbegin(); it != e.args.rend(); ++it) {
        bool child_address = (address && e.kind == Expr::Member) || e.kind == Expr::Borrow;
        live = expression_liveness(source, **it, std::move(live), child_address);
    }
    if (e.kind == Expr::Name && e.link_name.empty() && e.type.contains_borrow() && !address) {
        live.insert(e.symbol);
    }
    return live;
}

// Loop heads of the function whose liveness is being computed (reset around each function's
// analysis in BorrowChecker::run), so nested loops restart from their previous fixpoint.
struct LoopHeads {
    std::unordered_map<const Stmt*, Live> heads;
    int depth = 0;
};
// Function-local so a throwing first construction reaches the caller (not thread start-up).
LoopHeads& liveness_loops() {
    thread_local LoopHeads heads;
    return heads;
}

// Borrow-check work meter (borrow-stopgap.md, D52): units = analysis facts touched by the
// operations whose cost grows with the analysed body (State copies, joins, equality tests,
// unknown() positions, statement / expression visits, liveness loop rounds). Reset per function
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
// borrowing.cpp catches only Stop between charge() and run(), so this always reaches run().
struct WorkBudgetExceeded : std::exception {
    const char* what() const noexcept override {
        return "borrow-check work budget exceeded";
    }
};
// S1 calibration (borrow-stopgap.md Notes S1): F = slowest Release rate x 0.5 s, k = 16 x the
// legit corpus's max units per source byte.
constexpr uint64_t borrow_work_floor = 5'200'000;
constexpr uint64_t borrow_work_per_byte = 9;
uint64_t saturating_multiply(uint64_t a, uint64_t b) {
    return b != 0 && a > UINT64_MAX / b ? UINT64_MAX : a * b;
}
uint64_t work_budget(uint64_t source_bytes, uint64_t scale) {
    if (scale == 0) {
        return UINT64_MAX;
    }
    const uint64_t base =
        std::max(borrow_work_floor, saturating_multiply(borrow_work_per_byte, source_bytes));
    return saturating_multiply(base, scale);
}
void charge(uint64_t units) {
    auto& total = borrow_work();
    total = units > UINT64_MAX - total ? UINT64_MAX : total + units;
    if (total > borrow_budget()) {
        throw WorkBudgetExceeded{};
    }
}

Live liveness(Source& source, Stmt& st, Live after, const Live& breaks = {},
              const Live& continues = {}) {
    ++old_liveness_visits();
    st.live_after.assign(after.begin(), after.end());
    auto add = [&](const E& e, bool address = false) {
        if (e) {
            after = expression_liveness(source, *e, std::move(after), address);
        }
    };
    switch (st.kind) {
    case Stmt::Block:
        for (auto it = st.statements.rbegin(); it != st.statements.rend(); ++it) {
            after = liveness(source, **it, std::move(after), breaks, continues);
        }
        break;
    case Stmt::Binding:
        after.erase(st.symbol);
        add(st.expr);
        break;
    case Stmt::Assign:
        if (st.place->kind == Expr::Name && st.op == "=") {
            after.erase(st.place->symbol);
        }
        add(st.expr);
        add(st.place, st.op == "=");
        break;
    case Stmt::Expression:
    case Stmt::Defer:
    case Stmt::Discard:
        add(st.expr);
        break;
    case Stmt::Match: {
        Live branches;
        for (auto& arm : st.expr->arms) {
            auto branch = arm->body ? liveness(source, *arm->body, after, breaks, continues)
                                    : expression_liveness(source, *arm->expr, after);
            arm->live_before.assign(branch.begin(), branch.end());
            for (int symbol : arm->symbols) {
                branch.erase(symbol);
            }
            branches.insert(branch.begin(), branch.end());
        }
        after = expression_liveness(source, *st.expr->args[0], std::move(branches));
        break;
    }
    case Stmt::Return:
        after.clear();
        add(st.expr);
        break;
    case Stmt::Break:
        after = breaks;
        break;
    case Stmt::Continue:
        after = continues;
        break;
    case Stmt::If:
    case Stmt::IfLet: {
        auto yes = liveness(source, *st.body, after, breaks, continues);
        if (st.kind == Stmt::IfLet) {
            yes.erase(st.symbol);
        }
        auto no = st.otherwise ? liveness(source, *st.otherwise, after, breaks, continues) : after;
        after.insert(yes.begin(), yes.end());
        after.insert(no.begin(), no.end());
        add(st.condition);
        break;
    }
    case Stmt::While:
    case Stmt::For: {
        // Backward fixpoint at the loop head. Joining each result into the previous head makes
        // the chain ascending by construction; each non-final round adds at least one binding
        // of this function, so it ends within (bindings + 1) rounds, without an iteration cap.
        // A loop inside another restarts from the head it reached on the enclosing loop's
        // previous round: liveness is monotone and that input only grew, so the old head lies
        // below the new fixpoint, and nested loops stay polynomial instead of 2^depth rounds.
        Live exit = after, head = after;
        LoopHeads& loops = liveness_loops();
        const bool nested = loops.depth > 0;
        if (nested) {
            if (auto cached = loops.heads.find(&st); cached != loops.heads.end()) {
                head.insert(cached->second.begin(), cached->second.end());
            }
        }
        ++loops.depth;
        for (;;) {
            auto step = st.increment ? liveness(source, *st.increment, head, exit, head) : head;
            auto body = liveness(source, *st.body, step, exit, step);
            body.insert(exit.begin(), exit.end());
            if (st.condition) {
                body = expression_liveness(source, *st.condition, std::move(body));
            }
            body.insert(head.begin(), head.end());
            charge(body.size());
            if (body == head) {
                break;
            }
            head = std::move(body);
        }
        --loops.depth;
        if (nested) {
            loops.heads.insert_or_assign(&st, head);
        }
        after = st.init ? liveness(source, *st.init, head, breaks, continues) : head;
        break;
    }
    }
    st.live_before.assign(after.begin(), after.end());
    return after;
}

struct Path {
    std::string root;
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

bool overlaps(const Path& a, const Path& b) {
    if (a.root != b.root) {
        return false;
    }
    for (size_t i = 0; i < std::min(a.fields.size(), b.fields.size()); ++i) {
        if (returned_origin(a.fields[i]) || returned_origin(b.fields[i])) {
            if (a.fields[i] != b.fields[i]) {
                return true;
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
constexpr size_t optional_payload = static_cast<size_t>(-2);

struct Reference {
    int loan;
    Facts<int> permits;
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

bool within(const Projection& path, const Projection& prefix) {
    return path.size() >= prefix.size() && std::equal(prefix.begin(), prefix.end(), path.begin());
}

Facts<Projection> project(const Facts<Projection>& paths, const Projection& prefix) {
    Facts<Projection> result;
    for (const auto& path : paths) {
        if (within(path, prefix)) {
            result.insert(
                Projection(path.begin() + static_cast<std::ptrdiff_t>(prefix.size()), path.end()));
        }
    }
    return result;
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
    Facts<Reference> references;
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
    if (!value.terminal || !value.absences.empty() || value.references.size() != 1) {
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
uint64_t facts(const Value& value) {
    uint64_t total = 1 + value.absences.size() + value.moves.size() + value.results.size();
    for (const auto& reference : value.references) {
        total += 1 + reference.permits.size() + reference.at.size();
    }
    for (const auto& [path, tags] : value.tags) {
        total += 1 + path.size() + tags.size();
    }
    return total;
}

Value unite(Value a, const Value& b) {
    charge(facts(b));
    a.references.insert(b.references.begin(), b.references.end());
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

struct Local {
    enum Status { Ready, Moved, MaybeMoved } status = Ready;
    Type type;
    Value value;
    int scope = 0;
    Facts<Projection> pending_results;
    bool operator==(const Local&) const = default;
};
struct Held {
    Reference reference;
    bool certain;
    bool operator==(const Held&) const = default;
};
struct Deferred {
    const Stmt* site;
    int scope;
    std::vector<Value> arguments;
    bool certain = true;
    bool operator==(const Deferred&) const = default;
};
struct State;
uint64_t facts(const State& state);
struct State {
    using Locals = std::map<int, Local>;
    std::unique_ptr<Locals> storage = std::make_unique<Locals>();
    // Ids of the locals whose type contains a borrow: the only ones prune() can change, so it
    // visits these instead of every local after each expression (O(nodes x locals) otherwise).
    // Kept equal to that subset of the locals' keys by store, close and unite.
    Facts<int> borrowers;
    std::vector<Held> held;
    std::vector<Deferred> deferred;
    size_t held_results = 0;
    bool reachable = true;
    State() = default;
    State(const State& other)
        : storage((charge(facts(other)), std::make_unique<Locals>(*other.storage))),
          borrowers(other.borrowers), held(other.held), deferred(other.deferred),
          held_results(other.held_results), reachable(other.reachable) {}
    State(State&&) noexcept = default;
    State& operator=(const State& other) {
        State replacement(other);
        *this = std::move(replacement);
        return *this;
    }
    State& operator=(State&&) noexcept = default;
    Locals& locals() {
        return *storage;
    }
    const Locals& locals() const {
        return *storage;
    }
    bool operator==(const State& other) const {
        charge(facts(other));
        return *storage == *other.storage && held == other.held && deferred == other.deferred &&
               held_results == other.held_results && reachable == other.reachable;
    }
};

uint64_t facts(const Local& local) {
    return 1 + facts(local.value) + local.pending_results.size();
}
uint64_t facts(const State& state) {
    uint64_t total = 1 + state.held.size();
    for (const auto& [id, local] : state.locals()) {
        (void)id;
        total += facts(local);
    }
    for (const auto& action : state.deferred) {
        total += 1;
        for (const auto& argument : action.arguments) {
            total += facts(argument);
        }
    }
    return total;
}

// Charges b's facts outside its locals' values (unite(Value) charges those as it joins them).
State unite(State a, const State& b) {
    if (!a.reachable) {
        return b;
    }
    if (!b.reachable) {
        return a;
    }
    charge(1 + b.locals().size() + b.held.size() + a.held.size() + b.deferred.size());
    a.held_results = std::max(a.held_results, b.held_results);
    if (!a.deferred.empty() || !b.deferred.empty()) {
        // Sites are unique within one state: match them through an index, linear in the list.
        std::unordered_map<const Stmt*, size_t> in_a, in_b;
        for (size_t i = 0; i < a.deferred.size(); ++i) {
            in_a.emplace(a.deferred[i].site, i);
        }
        for (size_t i = 0; i < b.deferred.size(); ++i) {
            in_b.emplace(b.deferred[i].site, i);
        }
        for (auto& action : a.deferred) {
            if (!in_b.contains(action.site)) {
                action.certain = false;
            }
        }
        for (const auto& action : b.deferred) {
            auto found = in_a.find(action.site);
            if (found == in_a.end()) {
                auto conditional = action;
                conditional.certain = false;
                a.deferred.push_back(std::move(conditional));
            } else {
                auto& target = a.deferred[found->second];
                target.certain = target.certain && action.certain;
                for (size_t i = 0; i < action.arguments.size(); ++i) {
                    target.arguments[i] =
                        unite(std::move(target.arguments[i]), action.arguments[i]);
                }
            }
        }
    }
    for (const auto& [id, local] : b.locals()) {
        auto found = a.locals().find(id);
        if (found == a.locals().end()) {
            charge(facts(local));
            a.locals().emplace(id, local);
            if (b.borrowers.contains(id)) {
                a.borrowers.insert(id);
            }
            continue;
        }
        if (found->second.status != local.status) {
            found->second.status = Local::MaybeMoved;
        }
        found->second.value = unite(found->second.value, local.value);
        found->second.pending_results.insert(local.pending_results.begin(),
                                             local.pending_results.end());
    }
    for (const auto& held : b.held) {
        if (std::find(a.held.begin(), a.held.end(), held) == a.held.end()) {
            a.held.push_back(held);
        }
    }
    return a;
}

struct Flow {
    std::optional<State> normal;
    std::vector<State> breaks, continues;
};

void append(std::vector<State>& to, std::vector<State> from) {
    for (auto& state : from) {
        to.push_back(std::move(state));
    }
}

struct Loan {
    Path path;
    bool mut;
    Span span;
    bool handle_read = false;
};
struct Access {
    Path path;
    Facts<int> permits;
    bool mut = true, certain = true;
    int ignore_local = -1;
    std::optional<size_t> held_limit = {};
    bool handle_read = false;
};

class BorrowChecker {
    Source& source;
    Function& function;
    Program& program;
    std::vector<Loan> loans;
    // Loans ever taken per root: {all, exclusive}. A place conflicts only with a loan of its own
    // root, so access() skips the live-loan scan (linear in locals) when the root has none that
    // could conflict; without this, a call passing n references costs O(n^2).
    std::unordered_map<std::string, std::pair<size_t, size_t>> root_loans;
    void add_loan(Loan loan) {
        auto& counts = root_loans[loan.path.root];
        ++counts.first;
        counts.second += loan.mut ? 1 : 0;
        loans.push_back(std::move(loan));
    }
    // Fixpoint head each loop nested in another loop reached last time (see Stmt::While).
    std::unordered_map<const Stmt*, State> loop_heads;
    int loop_depth = 0;
    std::map<const Expr*, std::map<std::pair<Path, bool>, int>> identities;
    std::map<const Expr*, size_t> returned_origins;
    std::map<std::string, int> root_scopes;
    std::set<std::string> temporary_resources;
    std::set<std::string> temporary_roots;
    std::map<std::string, size_t> parameter_roots;
    std::set<ReplacementCall> replacement_edges;
    const Stmt* registering_defer = nullptr;
    int scope = 0;

    void result_paths(const Type& type, Projection prefix, Facts<Projection>& paths) const {
        // Unbounded by count: every result path is a distinct Result inside one value, so the
        // paths are bounded by the value's storage (storage_limit), and the recursion depth by
        // the type nesting and aggregate nesting guards.
        if (!type.contains_result()) {
            return;
        }
        if (type.form == Type::Result) {
            paths.insert(prefix);
            auto success = prefix;
            success.insert(success.end(), {0, 0});
            result_paths(*type.element, std::move(success), paths);
            prefix.insert(prefix.end(), {1, 0});
            result_paths(*type.error, std::move(prefix), paths);
        } else if (type.form == Type::Optional) {
            prefix.push_back(optional_payload);
            result_paths(*type.element, std::move(prefix), paths);
        } else if (type.form == Type::Named) {
            if (type.traits->enumeration) {
                const auto& variants = program.enumerations->at(type.name)->variants;
                for (size_t v = 0; v < variants.size(); ++v) {
                    for (size_t f = 0; f < variants[v].fields.size(); ++f) {
                        auto field = prefix;
                        field.push_back(v);
                        field.push_back(f);
                        result_paths(variants[v].fields[f].type, std::move(field), paths);
                    }
                }
            } else {
                const auto& fields = program.structures->at(type.name)->fields;
                for (size_t f = 0; f < fields.size(); ++f) {
                    auto field = prefix;
                    field.push_back(f);
                    result_paths(fields[f].type, std::move(field), paths);
                }
            }
        } else {
            throw std::logic_error(
                "internal error: indirect result storage reached value analysis");
        }
    }
    Value unknown(const Type& type) const {
        auto value = basic_value(type);
        result_paths(type, {}, value.results);
        // Positions built, each a path written word by word (deep result types).
        charge(facts(value) + words(value.results));
        return value;
    }
    Value projection(const Value& value, const Projection& prefix, const Type& type) const {
        auto result = unknown(type);
        result.results = project(value.results, prefix);
        result.moves = value.moves;
        for (auto reference : value.references) {
            if (within(reference.at, prefix)) {
                reference.at.erase(reference.at.begin(),
                                   reference.at.begin() +
                                       static_cast<std::ptrdiff_t>(prefix.size()));
                result.references.insert(reference);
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
        } else if (type.form == Type::Optional) {
            prefix.push_back(optional_payload);
            borrow_paths(*type.element, std::move(prefix), paths);
        } else if (type.form == Type::Result) {
            auto success = prefix;
            success.insert(success.end(), {0, 0});
            borrow_paths(*type.element, std::move(success), paths);
            prefix.insert(prefix.end(), {1, 0});
            borrow_paths(*type.error, std::move(prefix), paths);
        } else {
            throw std::logic_error(
                "internal error: unsupported borrowed aggregate reached analysis");
        }
    }
    const Type& reference_type(const Type& type, const Projection& path) const {
        const Type* current = &type;
        for (size_t i = 0; i < path.size();) {
            if (current->form == Type::Optional && path[i] == optional_payload) {
                current = current->element.get();
                ++i;
            } else if (current->form == Type::Result && i + 1 < path.size() && path[i + 1] == 0) {
                current = path[i] == 0 ? current->element.get() : current->error.get();
                i += 2;
            } else {
                throw std::logic_error("internal error: invalid carried-reference type projection");
            }
        }
        if (!current->reference()) {
            throw std::logic_error(
                "internal error: carried-reference projection is not a reference");
        }
        return *current;
    }
    void embed(Value& into, const Projection& prefix, const Value& payload) const {
        replace(into.results, prefix, payload.results);
        for (auto reference : payload.references) {
            reference.at.insert(reference.at.begin(), prefix.begin(), prefix.end());
            into.references.insert(reference);
        }
        std::erase_if(into.tags, [&](const auto& fact) { return within(fact.first, prefix); });
        for (const auto& [path, tags] : payload.tags) {
            auto combined = prefix;
            combined.insert(combined.end(), path.begin(), path.end());
            set_tags(into, combined, tags);
        }
    }
    bool available(const Type& type, Value& value, Projection prefix = {}) const {
        if (!type.contains_borrow()) {
            return true;
        }
        if (type.reference()) {
            return std::any_of(value.references.begin(), value.references.end(),
                               [&](const Reference& reference) { return reference.at == prefix; });
        }
        if (type.form == Type::Optional) {
            Facts<size_t> possible;
            if (may_tag(value, prefix, 0)) {
                possible.insert(0);
            }
            auto payload = prefix;
            payload.push_back(optional_payload);
            if (may_tag(value, prefix, 1) && available(*type.element, value, std::move(payload))) {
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
                    available(variant == 0 ? *type.element : *type.error, value,
                              std::move(payload))) {
                    possible.insert(variant);
                }
            }
            const bool exists = !possible.empty();
            set_tags(value, prefix, std::move(possible));
            return exists;
        }
        throw std::logic_error("internal error: unsupported borrowed-value availability");
    }
    void filter_results(Value& value) const {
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
    void verify_return(const Value& value, Span span) const {
        if (!function.borrow_source) {
            return;
        }
        const auto& parameter = function.parameters[*function.borrow_source];
        const auto origin = "parameter:" + std::to_string(parameter.symbol);
        for (const auto& reference : value.references) {
            if (loans.at(static_cast<size_t>(reference.loan)).path.root != origin) {
                source.fail("E0204",
                            "returned reference must borrow from input '" + parameter.name + "'",
                            span);
            }
        }
    }
    bool match_arm_possible(const Expr& e, const MatchArm& arm, const Value& value) const {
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
            if (!candidate->wildcard) {
                named.insert(candidate->variant_index);
            }
        }
        return std::any_of(tags->begin(), tags->end(),
                           [&](size_t variant) { return !named.contains(variant); });
    }
    static Local* local_at(State& state, const Path& path) {
        if (!path.root.starts_with("local:")) {
            return nullptr;
        }
        auto found = state.locals().find(std::stoi(path.root.substr(6)));
        return found == state.locals().end() ? nullptr : &found->second;
    }
    void consume(const Expr& e, State& state) {
        for (const auto& place : places(e, state)) {
            auto* local = local_at(state, place.path);
            if (!local) {
                source.fail("E0902", "result storage provenance could not be established", e.span);
            }
            replace(local->pending_results, place.path.fields, {});
        }
    }

    static std::string local_root(int id) {
        return "local:" + std::to_string(id);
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
                if (kind == Type::MutableReference && *reference_type(*input, at).element == type) {
                    return found->second;
                }
            }
        }
        return {};
    }
    // Loan ids are `int` (a representation bound: one function cannot hold 2^31 borrow sites).
    int next_loan(Span span) const {
        if (loans.size() >= static_cast<size_t>(INT32_MAX)) {
            source.fail("E0002", "a function exceeds 2^31 - 1 loans (32-bit loan ids)", span);
        }
        return static_cast<int>(loans.size());
    }
    void require_ready(const Local& local, Span span) {
        if (local.status != Local::Ready) {
            source.fail(local.status == Local::Moved ? "E0201" : "E0203",
                        "noncopyable value was moved on an incoming control-flow path", span);
        }
        const Type* type = &local.type;
        while (type->form == Type::Optional) {
            type = type->element.get();
        }
        if (type->reference() && local.value.terminal && local.value.references.empty()) {
            source.fail("E0902", "reference liveness could not be established", span);
        }
    }
    void retain(State& state, const Value& value) {
        for (const auto& reference : value.references) {
            state.held.push_back({reference, certain_reference(value, reference)});
        }
    }
    std::map<int, bool> active(const State& state, int ignore_local = -1,
                               std::optional<size_t> held_limit = {}) const {
        std::map<int, bool> result;
        auto add = [&](const Reference& reference, bool certain) {
            for (int id : reference.permits) {
                result[id] = result[id] || certain;
            }
        };
        for (const auto& [id, local] : state.locals()) {
            if (id == ignore_local || local.status == Local::Moved) {
                continue;
            }
            for (const auto& reference : local.value.references) {
                add(reference,
                    local.status == Local::Ready && certain_reference(local.value, reference));
            }
        }
        for (const auto& action : state.deferred) {
            for (const auto& value : action.arguments) {
                for (const auto& reference : value.references) {
                    add(reference, action.certain && certain_reference(value, reference));
                }
            }
        }
        for (size_t i = 0; i < std::min(state.held.size(), held_limit.value_or(state.held.size()));
             ++i) {
            const auto& held = state.held[i];
            add(held.reference, held.certain);
        }
        return result;
    }
    void access(const Access& place, bool write, const State& state, Span span) {
        if (!state.reachable) {
            return;
        }
        const auto counts = root_loans.find(place.path.root);
        if (counts == root_loans.end() ||
            (write ? counts->second.first : counts->second.second) == 0) {
            return;
        }
        for (const auto& [id, certain] : active(state, place.ignore_local, place.held_limit)) {
            const auto& loan = loans.at(static_cast<size_t>(id));
            if (place.permits.contains(id) || !overlaps(place.path, loan.path) ||
                (!write && !loan.mut)) {
                continue;
            }
            if (loan.handle_read && place.path.fields.size() > loan.path.fields.size() &&
                place.path.fields[loan.path.fields.size()] == static_cast<size_t>(-1)) {
                continue;
            }
            if (place.handle_read && loan.path.fields.size() > place.path.fields.size() &&
                std::equal(place.path.fields.begin(), place.path.fields.end(),
                           loan.path.fields.begin()) &&
                loan.path.fields[place.path.fields.size()] == static_cast<size_t>(-1)) {
                continue;
            }
            source.fail(certain && place.certain ? "E0202" : "E0902",
                        "access conflicts with a live " +
                            std::string(loan.mut ? "exclusive" : "shared") +
                            " loan; merged/conditional loans may require a simpler scope",
                        span);
        }
    }
    Reference borrow(const Expr& point, const Access& place, bool mut, State& state) {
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
        access(place, mut, state, point.span);
        if (found == by_path.end()) {
            by_path[std::move(key)] = id;
            add_loan({place.path, mut, point.span, place.handle_read});
        }
        Reference result{id, place.permits};
        result.permits.insert(id);
        return result;
    }
    void prune(State& state, const std::vector<int>& live) {
        for (int id : state.borrowers) {
            if (!std::binary_search(live.begin(), live.end(), id)) {
                state.locals().at(id).value.references.clear();
            }
        }
    }
    void close(State& state, int level) {
        if (!state.reachable) {
            return;
        }
        std::erase_if(state.deferred,
                      [&](const Deferred& action) { return action.scope >= level; });
        for (auto it = state.locals().begin(); it != state.locals().end();) {
            if (it->second.scope >= level) {
                if (!it->second.pending_results.empty()) {
                    source.fail(
                        "E0301",
                        "a result leaves its scope without being handled or explicitly discarded",
                        function.span);
                }
                it = state.locals().erase(it);
            } else {
                ++it;
            }
        }
        state.borrowers.erase_if([&](int id) { return !state.locals().contains(id); });
        state.held.clear();
        for (const auto& [id, certain] : active(state)) {
            (void)certain;
            auto root = root_scopes.find(loans.at(static_cast<size_t>(id)).path.root);
            if (root != root_scopes.end() && root->second >= level) {
                source.fail("E0204", "a reference would outlive its source storage",
                            loans[static_cast<size_t>(id)].span);
            }
        }
    }
    void close(Flow& flow, int level) {
        if (flow.normal) {
            close(*flow.normal, level);
        }
        for (auto& state : flow.breaks) {
            close(state, level);
        }
        for (auto& state : flow.continues) {
            close(state, level);
        }
    }
    void store(State& state, int id, Type type, Value value, int level, Span span) {
        if (!state.reachable) {
            return;
        }
        for (const auto& reference : value.references) {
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
        value.moves.clear();
        // Mutable callees can change scalar optional storage. Do not retain stale tag facts.
        if (!type.contains_borrow() && !type.contains_result()) {
            value = unknown(type);
        }
        auto pending = value.results;
        if (type.contains_borrow()) {
            state.borrowers.insert(id);
        }
        state.locals()[id] = {Local::Ready, std::move(type), std::move(value), level,
                              std::move(pending)};
        root_scopes[local_root(id)] = level;
    }
    std::vector<Access> places(const Expr& e, State& state, bool overwrite = false) {
        switch (e.kind) {
        case Expr::Name:
            if (!e.link_name.empty()) {
                return {{{"global:" + e.link_name, {}}, {}, false, true}};
            }
            if (state.locals().contains(e.symbol)) {
                auto& local = state.locals().at(e.symbol);
                if (!overwrite && local.status != Local::Ready) {
                    source.fail(local.status == Local::Moved ? "E0201" : "E0203", "place was moved",
                                e.span);
                }
            }
            return {{{local_root(e.symbol), {}}, {}, e.mutable_place, true}};
        case Expr::Member: {
            auto result = places(*e.args[0], state);
            for (auto& path : result) {
                path.path.fields.push_back(e.field_indices[0]);
            }
            return result;
        }
        case Expr::Dereference: {
            if (e.args[0]->type.form == Type::Owner) {
                auto result = places(*e.args[0], state);
                for (auto& path : result) {
                    path.handle_read = true;
                    access(path, false, state, e.span);
                    path.handle_read = false;
                    path.path.fields.push_back(static_cast<size_t>(-1));
                    path.mut = e.mutable_place;
                }
                return result;
            }
            auto value = expression(*e.args[0], state, true);
            std::vector<Access> result;
            for (const auto& reference : value.references) {
                const auto& loan = loans.at(static_cast<size_t>(reference.loan));
                result.push_back({loan.path, reference.permits,
                                  e.args[0]->type.form == Type::MutableReference && loan.mut,
                                  value.references.size() == 1});
            }
            if (!state.reachable) {
                return {};
            }
            if (result.empty()) {
                source.fail("E0902", "dereference provenance could not be established", e.span);
            }
            return result;
        }
        case Expr::Index: {
            // Element writes and reads conservatively access the whole array or slice referent.
            // The base address is computed before the index, so the base must stay unchanged
            // while the index runs: hold a shared reservation on every base path meanwhile.
            auto result = places(*e.args[0], state);
            // Pop exactly what was pushed: an outer expression may hold an equal entry.
            const size_t before = state.held.size();
            for (const auto& path : result) {
                state.held.push_back({borrow(e, path, false, state), path.certain});
            }
            expression(*e.args[1], state);
            if (state.reachable) {
                state.held.resize(before);
            }
            for (auto& path : result) {
                path.mut = path.mut && e.mutable_place;
            }
            return result;
        }
        case Expr::Temporary: {
            auto value = expression(*e.args[0], state);
            temporary_roots.insert(local_root(e.symbol));
            if (e.type.needs_cleanup()) {
                temporary_resources.insert(local_root(e.symbol));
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
            for (const auto& reference : operand.references) {
                reservations.push_back({reference, operand.references.size() == 1});
            }
        } else {
            paths = places(base, state);
            for (const auto& path : paths) {
                reservations.push_back({borrow(e, path, false, state), path.certain});
            }
        }
        if (!state.reachable) {
            return unknown(e.type);
        }
        // Pop exactly what was pushed: an outer argument or index may hold an equal entry.
        const size_t before = state.held.size();
        state.held.insert(state.held.end(), reservations.begin(), reservations.end());
        expression(*e.args[1], state);
        if (state.reachable) {
            expression(*e.args[2], state);
        }
        if (!state.reachable) {
            return unknown(e.type);
        }
        state.held.resize(before);
        if (inherit) {
            Value result;
            result.references = operand.references;
            return result;
        }
        Value result;
        for (const auto& path : paths) {
            result.references.insert(borrow(e, path, e.type.form == Type::MutableReference, state));
        }
        return result;
    }
    Value match_scrutinee(const Expr& e, State& state) {
        const auto& arg = *e.args[0];
        if (arg.kind != Expr::Name || arg.type.form != Type::MutableReference) {
            return expression(arg, state);
        }
        const size_t held = state.held.size();
        auto parent = expression(arg, state, true);
        auto result = unknown(arg.type);
        for (const auto& reference : parent.references) {
            const auto loan = loans.at(static_cast<size_t>(reference.loan));
            Access place{loan.path, reference.permits, loan.mut, parent.references.size() == 1};
            place.ignore_local = arg.symbol;
            place.held_limit = held;
            result.references.insert(borrow(arg, place, true, state));
        }
        retain(state, result);
        return result;
    }
    Value match_payload(const Expr& e, const MatchArm& arm, size_t index, const Value& scrutinee,
                        State& state) {
        if (!e.args[0]->type.reference()) {
            return projection(scrutinee, {arm.variant_index, arm.field_indices[index]},
                              arm.types[index]);
        }
        auto result = unknown(arm.types[index]);
        for (const auto& reference : scrutinee.references) {
            const auto loan = loans.at(static_cast<size_t>(reference.loan));
            Access place{loan.path, reference.permits, loan.mut, scrutinee.references.size() == 1};
            place.path.fields.push_back(arm.variant_index);
            place.path.fields.push_back(arm.field_indices[index]);
            result.references.insert(
                borrow(*e.args[0], place, arm.types[index].form == Type::MutableReference, state));
        }
        return result;
    }
    Value expression(const Expr& e, State& state, bool inspect = false) {
        if (!state.reachable) {
            return unknown(e.type);
        }
        size_t held = state.held.size();
        size_t held_results = state.held_results;
        auto value = evaluate(e, state, inspect);
        if (!state.reachable) {
            state.held.clear();
            state.held_results = 0;
            return value;
        }
        if (state.held.size() < held) {
            throw std::logic_error("internal error: borrowing temporary stack imbalance");
        }
        state.held.resize(held);
        state.held_results = held_results + (!value.results.empty() && !inspect ? 1 : 0);
        if (e.type.contains_borrow()) {
            retain(state, value);
        }
        prune(state, e.live_after);
        return value;
    }
    Value evaluate(const Expr& e, State& state, bool inspect) {
        charge(1);
        switch (e.kind) {
        case Expr::Try: {
            auto value = expression(*e.args[0], state);
            if (!state.reachable) {
                return unknown(e.type);
            }
            if (!value.results.empty()) {
                --state.held_results;
                if (may_tag(value, {}, 1)) {
                    auto error = projection(value, {1, 0}, *e.args[0]->type.error);
                    verify_return(error, e.span);
                    check_results(state, e.span);
                }
            }
            if (!may_tag(value, {}, 0)) {
                state.reachable = false;
                return unknown(e.type);
            }
            auto payload = projection(value, {0, 0}, e.type);
            payload.moves = std::move(value.moves);
            return payload;
        }
        case Expr::Match: {
            const size_t outer_held = state.held.size();
            auto scrutinee = match_scrutinee(e, state);
            if (!state.reachable) {
                return unknown(e.type);
            }
            if (!scrutinee.results.empty()) {
                --state.held_results;
            }
            state.held.resize(outer_held);
            auto held = state.held;
            auto held_results = state.held_results;
            std::optional<State> joined;
            std::optional<Value> value;
            for (const auto& arm : e.arms) {
                if (!match_arm_possible(e, *arm, scrutinee)) {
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
                prune(branch, arm->live_before);
                auto result = expression(*arm->expr, branch);
                for (const auto& reference : result.references) {
                    if (!branch.reachable) {
                        break;
                    }
                    auto origin =
                        root_scopes.find(loans.at(static_cast<size_t>(reference.loan)).path.root);
                    if (origin != root_scopes.end() && origin->second >= scope) {
                        source.fail("E0204", "a match result cannot borrow an arm-local payload",
                                    arm->span);
                    }
                }
                close(branch, scope);
                --scope;
                branch.held = held;
                branch.held_results = held_results;
                if (branch.reachable) {
                    value = value ? unite(std::move(*value), result) : std::move(result);
                }
                joined = joined ? unite(std::move(*joined), branch) : std::move(branch);
            }
            if (!joined) {
                state.reachable = false;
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
                return unknown(e.type);
            }
            auto found = state.locals().find(e.symbol);
            if (found == state.locals().end()) {
                throw std::logic_error("internal error: missing local in borrow checking");
            }
            require_ready(found->second, e.span);
            if (!inspect && !e.type.copyable()) {
                source.fail("E0205", "an existing noncopyable value requires explicit move",
                            e.span);
            }
            if (!inspect && e.type.contains_result()) {
                found->second.pending_results.clear();
            }
            return found->second.value;
        }
        case Expr::Borrow: {
            Value value;
            for (const auto& place : places(*e.args[0], state)) {
                value.references.insert(
                    borrow(e, place, e.type.form == Type::MutableReference, state));
            }
            return value;
        }
        case Expr::Move: {
            auto value = expression(*e.args[0], state, true);
            if (e.type.contains_result()) {
                consume(*e.args[0], state);
            }
            if (!e.type.copyable()) {
                if (e.args[0]->kind != Expr::Name || !e.args[0]->link_name.empty()) {
                    source.fail("E0902", "partial moves of noncopyable places are not implemented",
                                e.span);
                }
                int id = e.args[0]->symbol;
                if (e.type.needs_cleanup()) {
                    for (const auto& place : places(*e.args[0], state)) {
                        access(place, true, state, e.span);
                    }
                }
                state.locals().at(id).status = Local::Moved;
                state.locals().at(id).value.references.clear();
                value.moves.insert(id);
            }
            return value;
        }
        case Expr::Dereference:
        case Expr::Member:
            if (!inspect && !e.type.copyable()) {
                source.fail(
                    e.is_place ? "E0205" : "E0902",
                    "noncopyable fields/payloads require move; partial moves are not implemented",
                    e.span);
            }
            if (e.is_place) {
                std::optional<Value> result;
                for (const auto& place : places(e, state)) {
                    access(place, false, state, e.span);
                    if (e.type.contains_result()) {
                        auto* local = local_at(state, place.path);
                        if (!local) {
                            source.fail("E0902",
                                        "result storage provenance could not be established",
                                        e.span);
                        }
                        auto projected = projection(local->value, place.path.fields, e.type);
                        result =
                            result ? unite(std::move(*result), projected) : std::move(projected);
                    }
                }
                if (result) {
                    if (!inspect) {
                        consume(e, state);
                    }
                    return std::move(*result);
                }
            } else {
                auto base = expression(*e.args[0], state);
                if (e.kind != Expr::Member) {
                    return unknown(e.type);
                }
                const Projection prefix{e.field_indices[0]};
                for (const auto& path : base.results) {
                    if (!within(path, prefix)) {
                        source.fail(
                            "E0301",
                            "field selection would discard an unhandled result in another field",
                            e.span);
                    }
                }
                return projection(base, prefix, e.type);
            }
            return unknown(e.type);
        case Expr::Index:
        case Expr::Length:
            for (const auto& place : places(e.kind == Expr::Index ? e : *e.args[0], state)) {
                access(place, false, state, e.span);
            }
            return unknown(e.type);
        case Expr::ArrayLiteral:
            for (const auto& element : e.args) {
                expression(*element, state);
                if (!state.reachable) {
                    break;
                }
            }
            return unknown(e.type);
        case Expr::Subslice:
            return subslice(e, state);
        case Expr::ArrayRepeat:
            // The element is evaluated once (even for count 0) and copied; the count is constant.
            expression(*e.args[0], state);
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
            std::vector<Value> arguments;
            Value returned_input;
            for (size_t argument_index = 0; argument_index < e.args.size(); ++argument_index) {
                const auto& arg = e.args[argument_index];
                size_t argument_start = state.held.size();
                int source_local = -1;
                Value argument;
                if (arg->kind == Expr::Name && arg->type.form == Type::MutableReference) {
                    auto value = expression(*arg, state, true);
                    Value reborrow;
                    for (const auto& reference : value.references) {
                        const auto& loan = loans.at(static_cast<size_t>(reference.loan));
                        Access place{loan.path, reference.permits, loan.mut,
                                     value.references.size() == 1};
                        place.ignore_local = arg->symbol;
                        place.held_limit = argument_start;
                        reborrow.references.insert(borrow(*arg, place, true, state));
                    }
                    retain(state, reborrow);
                    argument = std::move(reborrow);
                    source_local = arg->symbol;
                } else {
                    argument = expression(*arg, state);
                }
                if (!state.reachable) {
                    return result;
                }
                // Callees may exercise the entire declared capability. A moved parent
                // reference cannot bypass a still-live reborrow in the caller.
                for (const auto& reference : argument.references) {
                    const auto& loan = loans.at(static_cast<size_t>(reference.loan));
                    const auto& argument_type = reference_type(arg->type, reference.at);
                    if (argument_type.form == Type::MutableReference) {
                        if (auto parameter = whole_parameter(loan.path, *argument_type.element)) {
                            ReplacementCall edge{e.link_name, argument_index, *parameter,
                                                 arg->span};
                            if (replacement_edges.insert(edge).second) {
                                function.replacement_calls.push_back(std::move(edge));
                            }
                        }
                    }
                    Access place{loan.path, reference.permits, loan.mut,
                                 certain_reference(argument, reference)};
                    // Alternatives of this one argument are mutually exclusive, not
                    // simultaneous loans. Earlier arguments and all other holders remain active.
                    place.ignore_local = source_local;
                    place.held_limit = argument_start;
                    access(place, loan.mut, state, arg->span);
                }
                result.moves.insert(argument.moves.begin(), argument.moves.end());
                if (e.borrow_source == argument_index) {
                    returned_input = argument;
                }
                if (capture) {
                    for (const auto& reference : argument.references) {
                        const auto& path = loans.at(static_cast<size_t>(reference.loan)).path;
                        if (temporary_resources.contains(path.root)) {
                            source.fail("E0902",
                                        "bind the owning receiver/temporary before deferring a "
                                        "loan into it",
                                        arg->span);
                        }
                        if (temporary_roots.contains(path.root)) {
                            source.fail("E0204",
                                        "a deferred reference cannot borrow a temporary receiver",
                                        arg->span);
                        }
                    }
                    argument.moves.clear();
                    arguments.push_back(std::move(argument));
                }
            }
            if (capture) {
                state.deferred.push_back({registering_defer, scope, std::move(arguments)});
            }
            if (e.borrow_source && !capture) {
                if (!returned_origins.contains(&e) &&
                    returned_origins.size() >= returned_origin_span) {
                    source.fail("E0002", "a function exceeds 2^62 returned-borrow origins", e.span);
                }
                auto [origin, inserted] = returned_origins.try_emplace(&e, returned_origins.size());
                (void)inserted;
                const size_t projection = returned_projection - origin->second;
                std::vector<std::pair<Projection, Type::Form>> paths;
                borrow_paths(e.type, {}, paths);
                for (const auto& reference : returned_input.references) {
                    // Copy the loan before borrow() can grow and reallocate the loan table.
                    const auto loan = loans.at(static_cast<size_t>(reference.loan));
                    Access place{loan.path, reference.permits, loan.mut,
                                 returned_input.references.size() == 1 &&
                                     returned_input.absences.empty()};
                    if (std::find(place.path.fields.begin(), place.path.fields.end(), projection) !=
                        place.path.fields.end()) {
                        source.fail(
                            "E0902",
                            "loop-carried returned-borrow origin requires a more precise analysis",
                            e.span);
                    }
                    place.path.fields.push_back(projection);
                    for (const auto& [at, kind] : paths) {
                        if (kind == Type::MutableReference && !loan.mut) {
                            continue;
                        }
                        auto output = borrow(e, place, kind == Type::MutableReference, state);
                        output.at = at;
                        result.references.insert(output);
                    }
                }
                state.reachable = available(e.type, result);
                refresh_presence(result, e.type);
                filter_results(result);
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
            if (e.type.form == Type::Result) {
                result.results.insert(Projection{});
            }
            return result;
        }
        case Expr::Binary:
            if (e.text == "??" || e.text == "&&" || e.text == "||") {
                size_t held = state.held.size();
                size_t held_results = state.held_results;
                auto left = expression(*e.args[0], state);
                if (!state.reachable) {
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
                right_state.held.resize(held);
                if (e.text == "??") {
                    // This branch proves absence, so the left operand holds no result payload.
                    right_state.held_results = held_results;
                }
                auto right = expression(*e.args[1], right_state);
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
                    if (!right_state.reachable) {
                        return payload;
                    }
                    state = unite(std::move(state), right_state);
                    return unite(std::move(payload), right);
                }
                if (!right_state.reachable) {
                    if (e.args[0]->constant) {
                        state = std::move(right_state);
                    }
                    auto result = unknown(e.type);
                    result.moves = std::move(left.moves);
                    return result;
                }
                state = unite(std::move(state), right_state);
                auto result = unknown(e.type);
                result.moves = std::move(right.moves);
                return result;
            }
            [[fallthrough]];
        default: {
            Value result = unknown(e.type);
            for (const auto& arg : e.args) {
                auto value = expression(*arg, state);
                result.moves.insert(value.moves.begin(), value.moves.end());
            }
            return result;
        }
        }
    }
    Flow block(const Stmt& st, State state, bool new_scope = true) {
        if (new_scope) {
            ++scope;
        }
        Flow flow{std::move(state), {}, {}};
        for (const auto& child : st.statements) {
            if (!flow.normal) {
                break;
            }
            auto next = statement(*child, std::move(*flow.normal));
            flow.normal = std::move(next.normal);
            append(flow.breaks, std::move(next.breaks));
            append(flow.continues, std::move(next.continues));
        }
        if (new_scope) {
            close(flow, scope);
            --scope;
        }
        return flow;
    }
    Flow statement(const Stmt& st, State state) {
        charge(1);
        if (!state.reachable) {
            return {};
        }
        prune(state, st.live_before);
        Flow result;
        switch (st.kind) {
        case Stmt::Block:
            return block(st, std::move(state));
        case Stmt::Binding: {
            auto value = expression(*st.expr, state);
            if (!state.reachable) {
                return result;
            }
            store(state, st.symbol, st.type, std::move(value), scope, st.span);
            break;
        }
        case Stmt::Assign: {
            auto targets = places(*st.place, state, st.op == "=");
            // A destination address into a heap allocation must survive evaluation of the RHS.
            // Reserve each owning handle crossed to reach it; payload reads remain permitted.
            for (auto& target : targets) {
                for (size_t i = 0; i < target.path.fields.size(); ++i) {
                    if (target.path.fields[i] != static_cast<size_t>(-1)) {
                        continue;
                    }
                    auto handle = target;
                    handle.path.fields.resize(i);
                    handle.handle_read = true;
                    access(handle, false, state, st.span);
                    auto reservation = borrow(*st.place, handle, false, state);
                    target.permits.insert(reservation.loan);
                    state.held.push_back({reservation, target.certain});
                }
            }
            if (st.op != "=") {
                for (const auto& place : targets) {
                    access(place, false, state, st.span);
                }
            }
            auto value = expression(st.op == "=" ? *st.expr : *st.expr->args[1], state);
            if (!state.reachable) {
                return result;
            }
            for (const auto& place : targets) {
                for (int id : value.moves) {
                    if (place.path.root == local_root(id)) {
                        source.fail("E0205", "overlapping move/reassignment is forbidden", st.span);
                    }
                }
                access(place, true, state, st.span);
                if (auto parameter = whole_parameter(place.path, st.place->type)) {
                    function.replaces_parameters[*parameter] = true;
                    function.replacement_spans[*parameter] = st.span;
                }
            }
            if (st.place->kind == Expr::Name) {
                int id = st.place->symbol;
                if (!state.locals().at(id).pending_results.empty()) {
                    source.fail("E0301",
                                "a result cannot be overwritten before it is handled or discarded",
                                st.span);
                }
                if (value.moves.contains(id)) {
                    source.fail("E0205",
                                "self-move and overlapping move/reassignment are forbidden",
                                st.span);
                }
                int level = state.locals().at(id).scope;
                store(state, id, st.type, std::move(value), level, st.span);
            } else if (st.place->kind != Expr::Index) {
                // Array elements are copyable values without references or result obligations.
                for (const auto& target : targets) {
                    auto* local = local_at(state, target.path);
                    if (!local) {
                        continue;
                    }
                    if (!project(local->pending_results, target.path.fields).empty()) {
                        source.fail("E0301",
                                    "a result field cannot be overwritten before it is handled or "
                                    "discarded",
                                    st.span);
                    }
                    embed(local->value, target.path.fields, value);
                    replace(local->pending_results, target.path.fields, value.results);
                }
            }
            break;
        }
        case Stmt::Expression:
        case Stmt::Discard:
            expression(*st.expr, state);
            break;
        case Stmt::Match: {
            const auto& e = *st.expr;
            auto scrutinee = match_scrutinee(e, state);
            if (!state.reachable) {
                return result;
            }
            if (!scrutinee.results.empty()) {
                --state.held_results;
            }
            state.held.clear();
            Flow joined;
            for (const auto& arm : e.arms) {
                if (!match_arm_possible(e, *arm, scrutinee)) {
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
                prune(branch, arm->live_before);
                Flow flow;
                if (arm->body) {
                    flow = block(*arm->body, std::move(branch), false);
                } else {
                    expression(*arm->expr, branch);
                    if (branch.reachable) {
                        flow.normal = std::move(branch);
                    }
                }
                close(flow, scope);
                --scope;
                if (flow.normal) {
                    joined.normal = joined.normal ? unite(std::move(*joined.normal), *flow.normal)
                                                  : std::move(flow.normal);
                }
                append(joined.breaks, std::move(flow.breaks));
                append(joined.continues, std::move(flow.continues));
            }
            if (joined.normal) {
                prune(*joined.normal, st.live_after);
            }
            return joined;
        }
        case Stmt::Defer:
            registering_defer = &st;
            expression(*st.expr, state);
            registering_defer = nullptr;
            break;
        case Stmt::Return:
            if (st.expr) {
                auto value = expression(*st.expr, state);
                if (!state.reachable) {
                    return result;
                }
                verify_return(value, st.span);
            }
            state.held_results = 0;
            check_results(state, st.span);
            return result;
        case Stmt::Break:
            state.held.clear();
            result.breaks.push_back(std::move(state));
            return result;
        case Stmt::Continue:
            state.held.clear();
            result.continues.push_back(std::move(state));
            return result;
        case Stmt::If:
        case Stmt::IfLet: {
            auto value = expression(*st.condition, state);
            if (!state.reachable) {
                return result;
            }
            state.held.clear();
            state.held_results = 0;
            Flow yes, no;
            if (st.kind == Stmt::IfLet) {
                if (value.present()) {
                    auto present = projection(value, {optional_payload}, st.type);
                    auto branch = state;
                    ++scope;
                    store(branch, st.symbol, st.type, std::move(present), scope, st.span);
                    yes = block(*st.body, std::move(branch), false);
                    close(yes, scope);
                    --scope;
                }
                if (value.absences.contains(0)) {
                    no = st.otherwise ? statement(*st.otherwise, state) : Flow{state, {}, {}};
                }
            } else {
                yes = statement(*st.body, state);
                no = st.otherwise ? statement(*st.otherwise, state) : Flow{state, {}, {}};
            }
            if (yes.normal && no.normal) {
                result.normal = unite(std::move(*yes.normal), *no.normal);
            } else {
                result.normal = yes.normal ? std::move(yes.normal) : std::move(no.normal);
            }
            append(result.breaks, std::move(yes.breaks));
            append(result.breaks, std::move(no.breaks));
            append(result.continues, std::move(yes.continues));
            append(result.continues, std::move(no.continues));
            if (result.normal) {
                prune(*result.normal, st.live_after);
            }
            return result;
        }
        case Stmt::While:
        case Stmt::For: {
            ++scope;
            if (st.init) {
                auto init = statement(*st.init, std::move(state));
                if (!init.normal) {
                    --scope;
                    return init;
                }
                state = std::move(*init.normal);
            }
            // Forward fixpoint at the loop head. The transfer is not monotone everywhere (tags,
            // liveness pruning can drop facts), so termination does not rest on it: each round's
            // state is joined into the previous head, so the heads ascend by construction and a
            // round that adds no fact ends the loop. Facts are drawn from finite sets fixed by
            // the function (loans are memoized per borrow site and place, projections are
            // bounded by type depth), so the chain is finite: no iteration cap.
            // An enclosing loop re-analyzes this one on each of its rounds. Starting from the
            // head this loop reached last time, joined with the new entry, keeps nested loops
            // polynomial (from scratch, depth d costs 2^d rounds). Each outer round only grows
            // this loop's entry, so wherever the transfer is monotone the old head lies below the
            // new fixpoint and the iteration ends exactly on it; where it narrows, the old head
            // can keep a fact a fresh start would drop. Extra facts only make the analysis more
            // conservative (more loans live), never unsound, and test_reference_analysis_limits
            // checks that nesting a loop does not change its verdict.
            State entry = state, head = state;
            const bool nested = loop_depth > 0;
            if (nested) {
                if (auto cached = loop_heads.find(&st); cached != loop_heads.end()) {
                    head = unite(std::move(head), cached->second);
                }
            }
            ++loop_depth;
            for (;;) {
                auto condition = head;
                if (st.condition) {
                    expression(*st.condition, condition);
                }
                if (!condition.reachable) {
                    break;
                }
                condition.held.clear();
                auto body = statement(*st.body, condition);
                std::vector<State> back = std::move(body.continues);
                if (body.normal) {
                    back.push_back(std::move(*body.normal));
                }
                State next = entry;
                for (auto& edge : back) {
                    if (st.increment) {
                        auto step = statement(*st.increment, std::move(edge));
                        if (!step.normal) {
                            continue;
                        }
                        edge = std::move(*step.normal);
                    }
                    edge.held.clear();
                    next = unite(std::move(next), edge);
                }
                next = unite(std::move(next), head);
                // Converged when head already holds every fact of `next` (order-insensitive:
                // the held and deferred lists may list the same facts in another order).
                if (unite(head, next) == head) {
                    if (st.condition && (!st.condition->constant || !*st.condition->constant)) {
                        result.normal = std::move(condition);
                    }
                    for (auto& exit : body.breaks) {
                        result.normal = result.normal ? unite(std::move(*result.normal), exit)
                                                      : std::move(exit);
                    }
                    break;
                }
                head = std::move(next);
            }
            --loop_depth;
            if (nested) {
                loop_heads.insert_or_assign(&st, std::move(head));
            }
            close(result, scope);
            --scope;
            if (result.normal) {
                prune(*result.normal, st.live_after);
            }
            return result;
        }
        }
        if (!state.reachable) {
            return result;
        }
        state.held.clear();
        state.held_results = 0;
        prune(state, st.live_after);
        result.normal = std::move(state);
        return result;
    }

  public:
    BorrowChecker(Source& source, Function& function, Program& program)
        : source(source), function(function), program(program) {}
    void check_results(const State& state, Span span) {
        if (state.held_results) {
            source.fail("E0301",
                        "error propagation would discard an earlier unhandled result argument",
                        span);
        }
        for (const auto& [id, local] : state.locals()) {
            (void)id;
            if (!local.pending_results.empty()) {
                source.fail("E0301",
                            "a result must be handled or explicitly discarded on every exit path",
                            span);
            }
        }
    }
    void run() {
        borrow_work() = 0;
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
        try {
            analyse();
        } catch (const WorkBudgetExceeded&) {
            liveness_loops() = {};
            source.fail("E0002",
                        "borrow analysis of '" + function.name + "' exceeds its work budget (" +
                            std::to_string(borrow_work()) + " > " + std::to_string(budget) +
                            " for " + std::to_string(bytes) +
                            " source bytes); split the function or pass --borrow-work-scale 0",
                        function.span);
        }
    }

  private:
    // Temporary a3 diff hook (removed with the old walk): CRUX_INTERNAL_LIVENESS_DIFF=<file> runs
    // the old recursive liveness first, unmetered, and fails when a worklist set is not a subset
    // of the old one; one summary line per function is appended to <file>.
    static const std::optional<std::string>& liveness_diff_file() {
        static const auto file = environment_value("CRUX_INTERNAL_LIVENESS_DIFF");
        return file;
    }
    // Test hook (r4-foundations.md a3): CRUX_INTERNAL_LIVENESS_WORK=1 prints the worklist's
    // work per function on stderr, so a test can show it stays linear in the body.
    static bool liveness_work_report() {
        static const bool on = environment_value("CRUX_INTERNAL_LIVENESS_WORK").value_or("") == "1";
        return on;
    }
    void compute_liveness() {
        auto graph = borrow_cfg::build(*function.body);
        const auto& diff = liveness_diff_file();
        std::vector<std::pair<const std::vector<int>*, std::vector<int>>> old_sets;
        if (diff) {
            const uint64_t units = borrow_work(), budget = borrow_budget();
            borrow_budget() = UINT64_MAX;
            liveness_loops() = {};
            old_liveness_visits() = 0;
            liveness(source, *function.body, {});
            liveness_loops() = {};
            borrow_work() = units;
            borrow_budget() = budget;
            for (const auto& block : graph.blocks) {
                for (const auto& instruction : block.instructions) {
                    using I = borrow_cfg::Instruction;
                    const std::vector<int>* set = nullptr;
                    switch (instruction.kind) {
                    case I::Evaluate:
                        set = &instruction.expr->live_after;
                        break;
                    case I::Before:
                        set = &instruction.stmt->live_before;
                        break;
                    case I::After:
                        set = &instruction.stmt->live_after;
                        break;
                    case I::Arm:
                        set = &instruction.arm->live_before;
                        break;
                    case I::Kill:
                        break;
                    }
                    if (set) {
                        old_sets.emplace_back(set, *set);
                    }
                }
            }
        }
        const auto work = borrow_cfg::liveness(graph, charge);
        if (liveness_work_report()) {
            std::cerr << "liveness-work " << function.name << " blocks=" << work.blocks
                      << " instructions=" << work.instructions << " visits=" << work.visits
                      << " transfers=" << work.transfers;
            if (diff) {
                std::cerr << " old_visits=" << old_liveness_visits();
            }
            std::cerr << "\n";
        }
        if (diff) {
            size_t equal = 0, smaller = 0;
            for (const auto& [set, old] : old_sets) {
                if (!std::includes(old.begin(), old.end(), set->begin(), set->end())) {
                    std::ofstream(*diff, std::ios::app)
                        << "SUPERSET " << source.path << " " << function.name << "\n";
                    throw std::logic_error("internal error: liveness exceeds the old walk");
                }
                (*set == old ? equal : smaller) += 1;
            }
            std::ofstream(*diff, std::ios::app)
                << source.path << " " << function.name << " sets=" << old_sets.size()
                << " equal=" << equal << " smaller=" << smaller << "\n";
        }
    }
    void analyse() {
        compute_liveness();
        function.replaces_parameters.assign(function.parameters.size(), false);
        function.replacement_spans.resize(function.parameters.size());
        function.replacement_calls.clear();
        State state;
        for (size_t index = 0; index < function.parameters.size(); ++index) {
            const auto& parameter = function.parameters[index];
            parameter_roots["parameter:" + std::to_string(parameter.symbol)] = index;
            auto value = unknown(parameter.type);
            if (parameter.type.contains_borrow()) {
                std::vector<std::pair<Projection, Type::Form>> paths;
                borrow_paths(parameter.type, {}, paths);
                for (auto& [at, kind] : paths) {
                    Path path{"parameter:" + std::to_string(parameter.symbol), {}};
                    int id = next_loan(parameter.span);
                    add_loan({std::move(path), kind == Type::MutableReference, parameter.span});
                    value.references.insert({id, {id}, std::move(at)});
                }
            }
            store(state, parameter.symbol, parameter.type, std::move(value), scope, parameter.span);
        }
        auto result = block(*function.body, std::move(state), false);
        if (result.normal) {
            check_results(*result.normal, function.span);
        }
        if (!result.breaks.empty() || !result.continues.empty()) {
            throw std::logic_error("internal error: unbound loop control in borrowing");
        }
    }
};
} // namespace

namespace {
// One recovery per function (D201). D100: a refused (or rejected) body's units count too.
void check_borrow_functions(Program& program, uint64_t& work) {
    const auto add_work = [&] {
        work = borrow_work() > UINT64_MAX - work ? UINT64_MAX : work + borrow_work();
    };
    for (size_t index : program.order) {
        auto& unit = *program.units[index];
        for (auto& function : unit.module.functions) {
            try {
                recover(*unit.source,
                        [&] { BorrowChecker(*unit.source, function, program).run(); });
            } catch (const Stop&) {
                add_work();
                throw;
            }
            add_work();
        }
    }
    struct Caller {
        Function* function;
        size_t parameter;
        Span span;
    };
    std::map<std::pair<std::string, size_t>, std::vector<Caller>> callers;
    std::vector<std::pair<Function*, size_t>> pending;
    for (const auto& unit : program.units) {
        for (auto& function : unit->module.functions) {
            for (size_t i = 0; i < function.replaces_parameters.size(); ++i) {
                if (function.replaces_parameters[i]) {
                    pending.emplace_back(&function, i);
                }
            }
            for (const auto& edge : function.replacement_calls) {
                callers[{edge.callee, edge.callee_parameter}].push_back(
                    {&function, edge.parameter, edge.span});
            }
        }
    }
    // Every parameter bit changes at most once, including through mutually recursive calls.
    for (size_t i = 0; i < pending.size(); ++i) {
        auto [callee, parameter] = pending[i];
        auto found = callers.find({callee->link_name, parameter});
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
    for (const auto& unit : program.units) {
        for (const auto& function : unit->module.functions) {
            recover(*unit->source, [&] {
                if (!function.destructor_target.empty() && function.replaces_parameters[0]) {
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

void check_borrows(Program& program, uint64_t& work) {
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
        check_borrow_functions(program, work);
    } catch (const Stop&) {
        merge_diagnostics(entry, entry_start, starts);
        throw;
    }
    merge_diagnostics(entry, entry_start, starts);
    if (entry.diagnostics.size() > entry_start) {
        throw Stop{};
    }
}
} // namespace crux
