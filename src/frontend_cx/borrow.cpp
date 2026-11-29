// P3.5 borrow checker seam (docs/architecture/frontend-crux.md "P3.5 plan"): passes the fns the
// C++ borrow pass checked (crux.hpp BorrowFnRecord, check order) and their checked bodies to
// cxf_borrow, whose `crux-borrow-1` dump body src/borrow_dump.cpp writes under --frontend=crux.
// Shadow mode: the C++ borrow checker still decides; B2-B5 widen the body arena as the Crux port
// grows.
#include "crux.hpp"
#include "cxf_abi.h"
#include "frontend_cx/ast_schema.hpp"
#include "frontend_cx/bridge.hpp"
#include "frontend_cx/host.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace crux::frontend_cx {
namespace {
constexpr uint32_t facts_format = 3;

uint32_t narrow(size_t value) {
    return value > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(value);
}

struct Facts {
    std::vector<uint32_t> words;
    std::string bytes;
    ast::Arena body;

    // A string: its (start, end) words.
    void text(std::string_view value) {
        words.push_back(narrow(bytes.size()));
        bytes += value;
        words.push_back(narrow(bytes.size()));
    }
};

// The body arena (B1, compiler/src/borrow/dump.cx `run`): the checked bodies as the
// ast_schema.hpp node columns, with only the fields the borrow port reads. Root = a k_module node
// with one `body` pair per fn (0 = none). Stmt (sub = kind): symbol, loop_depth, value_first,
// borrow_bits (of its type), op (1 = `=`), then the children expr, condition, place, statements,
// body, otherwise, init, increment. Expr (sub = kind): symbol, terminates, operands_first,
// constant (1 = a constant other than 0), borrow_bits, link_name (1 = set), args, arms.
// MatchArm: symbols, types (borrow_bits per binding type), terminates, guard, expr, body.
// borrow_bits (B2): 1 = the type contains a borrow, 2 = a reference, 4 = a ref struct, 8 = its
// drop reads loans (`type_bits`). A parent's id is below its children's (begin before the
// children), and a node has one parent (the Crux side checks both).
class BodyWriter {
  public:
    explicit BodyWriter(ast::Arena& out) : a(out) {}

    uint32_t root(const std::vector<const Function*>& fns) {
        const uint32_t id = begin(ast::k_module, 0, Span{});
        std::vector<uint32_t> pairs;
        for (const Function* fn : fns) {
            put(pairs, CxfTag_body, fn && fn->body ? stmt(*fn->body) : 0);
        }
        end(id, pairs);
        a.root = id;
        return id;
    }
    bool ok = true;

  private:
    ast::Arena& a;

    static uint32_t word(int value) {
        return static_cast<uint32_t>(value);
    }
    static uint32_t type_bits(const Type& t) {
        return (t.contains_borrow() ? 1U : 0U) | (t.reference() ? 2U : 0U) |
               (t.ref_struct() ? 4U : 0U) | (t.drop_reads_loans() ? 8U : 0U);
    }
    void put(std::vector<uint32_t>& pairs, uint32_t tag, uint32_t value) {
        pairs.push_back(tag);
        pairs.push_back(value);
    }
    uint32_t offset(size_t value) {
        if (value > UINT32_MAX) {
            ok = false;
            return 0;
        }
        return static_cast<uint32_t>(value);
    }
    uint32_t begin(uint8_t kind, uint8_t sub, Span span) {
        const uint32_t id = offset(a.kinds.size());
        a.kinds.push_back(kind);
        a.subs.push_back(sub);
        a.starts.push_back(offset(span.start));
        a.ends.push_back(offset(span.end < span.start ? span.start : span.end));
        a.texts.push_back(0);
        a.firsts.push_back(0);
        a.lens.push_back(0);
        return id;
    }
    void end(uint32_t id, const std::vector<uint32_t>& pairs) {
        a.firsts[id] = offset(a.extra.size());
        a.lens[id] = offset(pairs.size() / 2);
        a.extra.insert(a.extra.end(), pairs.begin(), pairs.end());
    }
    uint32_t expr_or_none(const std::unique_ptr<Expr>& e) {
        return e ? expr(*e) : 0;
    }
    uint32_t stmt_or_none(const std::unique_ptr<Stmt>& s) {
        return s ? stmt(*s) : 0;
    }
    uint32_t stmt(const Stmt& s) {
        const uint32_t id = begin(ast::k_stmt, static_cast<uint8_t>(s.kind), s.span);
        std::vector<uint32_t> pairs;
        if (s.symbol != -1) {
            put(pairs, CxfTag_symbol, word(s.symbol));
        }
        if (s.loop_depth != -1) {
            put(pairs, CxfTag_loop_depth, word(s.loop_depth));
        }
        if (s.value_first) {
            put(pairs, CxfTag_value_first, 1);
        }
        if (const uint32_t bits = type_bits(s.type)) {
            put(pairs, CxfTag_borrow_bits, bits);
        }
        if (s.op == "=") {
            put(pairs, CxfTag_op, 1);
        }
        const auto child = [&](uint32_t tag, uint32_t value) {
            if (value) {
                put(pairs, tag, value);
            }
        };
        child(CxfTag_expr, expr_or_none(s.expr));
        child(CxfTag_condition, expr_or_none(s.condition));
        child(CxfTag_place, expr_or_none(s.place));
        for (const auto& inner : s.statements) {
            put(pairs, CxfTag_statements, stmt_or_none(inner));
        }
        child(CxfTag_body, stmt_or_none(s.body));
        child(CxfTag_otherwise, stmt_or_none(s.otherwise));
        child(CxfTag_init, stmt_or_none(s.init));
        child(CxfTag_increment, stmt_or_none(s.increment));
        end(id, pairs);
        return id;
    }
    uint32_t expr(const Expr& e) {
        const uint32_t id = begin(ast::k_expr, static_cast<uint8_t>(e.kind), e.span);
        std::vector<uint32_t> pairs;
        if (e.symbol != -1) {
            put(pairs, CxfTag_symbol, word(e.symbol));
        }
        if (e.terminates) {
            put(pairs, CxfTag_terminates, 1);
        }
        if (e.operands_first) {
            put(pairs, CxfTag_operands_first, 1);
        }
        if (e.constant && *e.constant != 0) {
            put(pairs, CxfTag_constant, 1);
        }
        if (const uint32_t bits = type_bits(e.type)) {
            put(pairs, CxfTag_borrow_bits, bits);
        }
        if (!e.link_name.empty()) {
            put(pairs, CxfTag_link_name, 1);
        }
        for (const auto& arg : e.args) {
            put(pairs, CxfTag_args, expr_or_none(arg));
        }
        for (const auto& arm : e.arms) {
            put(pairs, CxfTag_arms, arm ? this->arm(*arm) : 0);
        }
        end(id, pairs);
        return id;
    }
    uint32_t arm(const MatchArm& m) {
        const uint32_t id = begin(ast::k_arm, 0, m.span);
        std::vector<uint32_t> pairs;
        for (const int symbol : m.symbols) {
            put(pairs, CxfTag_symbols, word(symbol));
        }
        for (const Type& type : m.types) {
            put(pairs, CxfTag_types, type_bits(type));
        }
        if (m.terminates) {
            put(pairs, CxfTag_terminates, 1);
        }
        if (m.guard) {
            put(pairs, CxfTag_guard, expr(*m.guard));
        }
        if (m.expr) {
            put(pairs, CxfTag_expr, expr(*m.expr));
        }
        if (m.body) {
            put(pairs, CxfTag_body, stmt(*m.body));
        }
        end(id, pairs);
        return id;
    }
};

// Words (compiler/src/borrow/dump.cx `run`): format, unit count, then per unit its module name,
// fn count and each fn's link name, strings as (start, end) byte ranges; the body arena has one
// root `body` pair per fn in the same order.
bool borrow_facts(const Program& program, const std::vector<BorrowFnRecord>& fns, Facts& facts) {
    facts.words = {facts_format, narrow(program.units.size())};
    // Per unit its fns in check order (borrow_dump.cpp y_unit); body pairs in the same order.
    std::vector<const Function*> bodies;
    bodies.reserve(fns.size());
    const auto units = borrow_dump_by_unit(program, fns);
    for (size_t i = 0; i < program.units.size(); ++i) {
        facts.text(program.units[i]->module.name);
        facts.words.push_back(narrow(units[i].size()));
        for (const size_t k : units[i]) {
            facts.text(fns[k].name);
            bodies.push_back(fns[k].function);
        }
    }
    BodyWriter writer(facts.body);
    writer.root(bodies);
    return writer.ok;
}

CxfBorrowStatus borrow_words(CxfSession* session, const Facts& facts, CxfBorrowed* out,
                             bool null_words = false, bool null_bytes = false,
                             bool null_body = false) {
    static const uint8_t no_bytes = 0;
    static const uint32_t no_words = 0;
    CxfBorrowInput input{};
    CxfAst body = facts.body.view();
    // Empty columns still pass a pointer (null = a column the host did not send).
    if (!body.extra) {
        body.extra = &no_words;
    }
    if (!body.string_ends) {
        body.string_ends = &no_words;
    }
    input.body = null_body ? nullptr : &body;
    input.words = null_words ? nullptr : facts.words.data();
    input.word_count = facts.words.size();
    input.bytes = null_bytes            ? nullptr
                  : facts.bytes.empty() ? &no_bytes
                                        : reinterpret_cast<const uint8_t*>(facts.bytes.data());
    input.byte_len = facts.bytes.size();
    return cxf_borrow(session, &input, out);
}

bool borrow_hook(const Program& program, const std::vector<BorrowFnRecord>& fns, std::string& body,
                 std::string& error) {
    CxfSession* session = thread_session();
    if (!session) {
        error = "has no session";
        return false;
    }
    Facts facts;
    if (!borrow_facts(program, fns, facts)) {
        error = "has a body past the arena bounds";
        return false;
    }
    CxfBorrowed out{};
    if (borrow_words(session, facts, &out) != CxfBorrowStatus_checked || !out.dump) {
        error = "refused the program";
        return false;
    }
    body.assign(reinterpret_cast<const char*>(out.dump), out.dump_len);
    return true;
}

// A hand-built body arena node for the selftest: (kind, sub, pairs); returns its id.
uint32_t hand_node(ast::Arena& a, uint8_t kind, uint8_t sub, const std::vector<uint32_t>& pairs) {
    const auto id = static_cast<uint32_t>(a.kinds.size());
    a.kinds.push_back(kind);
    a.subs.push_back(sub);
    a.starts.push_back(0);
    a.ends.push_back(0);
    a.texts.push_back(0);
    a.firsts.push_back(static_cast<uint32_t>(a.extra.size()));
    a.lens.push_back(static_cast<uint32_t>(pairs.size() / 2));
    a.extra.insert(a.extra.end(), pairs.begin(), pairs.end());
    return id;
}
} // namespace

void install_borrow_checker() {
    set_borrow_hook(&borrow_hook);
}

bool borrow_selftest() {
    CxfSession* session = thread_session();
    if (!session) {
        return false;
    }
    // One unit `m` with fns `f` (body `{ return; }`) and `g` (no body). Nodes: 1 root, 2 the
    // Block, 3 the Return; `stmt_at` / `pairs_at` index node 3's sub and first pair.
    const auto block = static_cast<uint8_t>(Stmt::Block);
    const auto ret = static_cast<uint8_t>(Stmt::Return);
    const auto make = [&](uint8_t sub3, const std::vector<uint32_t>& pairs3,
                          const std::vector<uint32_t>& root_pairs) {
        Facts facts;
        facts.words = {facts_format, 1};
        facts.text("m");
        facts.words.push_back(2);
        facts.text("f");
        facts.text("g");
        hand_node(facts.body, ast::k_module, 0, root_pairs);
        hand_node(facts.body, ast::k_stmt, block, {CxfTag_statements, 3});
        hand_node(facts.body, ast::k_stmt, sub3, pairs3);
        facts.body.root = 1;
        return facts;
    };
    const std::vector<uint32_t> two_fns = {CxfTag_body, 2, CxfTag_body, 0};
    const Facts sample = make(ret, {}, two_fns);
    CxfBorrowed out{};
    if (borrow_words(session, sample, &out) != CxfBorrowStatus_checked || out.unsupported != 2) {
        return false;
    }
    const std::string_view want =
        "crux-borrow-1\nunits 1\nunit 0 \"m\"\n  fn \"f\"\n    forward 2 0\n"
        "      b 0 goto succ steps E0 R0\n      b 1 goto succ steps N0\n      scope 0\n"
        "    rank 0 -\n    live 3 2\n      b 0 succ 1 ins B B in\n      b 1 succ ins in\n"
        "      b 2 succ 1 ins A A in\n    addressed\n"
        "    unsupported not-ported\n  fn \"g\"\n    unsupported not-ported\n";
    if (std::string_view(reinterpret_cast<const char*>(out.dump), out.dump_len) != want) {
        return false;
    }
    // A loop's `break` by depth: 0 names the loop, 5 is past the loop stack.
    const auto loop = [&](uint32_t depth) {
        Facts facts = make(static_cast<uint8_t>(Stmt::While), {CxfTag_body, 4}, two_fns);
        hand_node(facts.body, ast::k_stmt, static_cast<uint8_t>(Stmt::Break),
                  {CxfTag_loop_depth, depth});
        return borrow_words(session, facts, &out);
    };
    if (loop(0) != CxfBorrowStatus_checked) {
        return false;
    }
    // One tampered copy per bound: format, unit count past the words, fn count past the words,
    // a string past the bytes, a reversed range, trailing words.
    auto tampered = [&](size_t word, uint32_t value) {
        Facts copy = sample;
        copy.words[word] = value;
        return borrow_words(session, copy, &out) == CxfBorrowStatus_invalid;
    };
    Facts trailing = sample;
    trailing.words.push_back(0);
    Facts empty;
    empty.words = {facts_format};
    const bool refused =
        tampered(0, 1) && tampered(1, 2) && tampered(4, 3) && tampered(4, 0x7fffffff) &&
        tampered(6, 99) && tampered(5, 3) &&
        borrow_words(session, trailing, &out) == CxfBorrowStatus_invalid &&
        borrow_words(session, empty, &out) == CxfBorrowStatus_invalid &&
        borrow_words(session, sample, &out, true) == CxfBorrowStatus_invalid &&
        borrow_words(session, sample, &out, false, true) == CxfBorrowStatus_invalid &&
        borrow_words(session, sample, &out, false, false, true) == CxfBorrowStatus_invalid &&
        borrow_words(nullptr, sample, &out) == CxfBorrowStatus_invalid &&
        borrow_words(session, sample, nullptr) == CxfBorrowStatus_invalid;
    // The body arena's bounds: a child at or below its parent (a cycle), a shared child, an
    // unknown tag, a `break` outside any loop, a body count other than the fn count, an unknown
    // statement kind, an `if` without its body, a child of the wrong kind, a loop depth past
    // the loop stack, a root of the wrong kind.
    const auto bad_body = [&](const Facts& facts) {
        return borrow_words(session, facts, &out) == CxfBorrowStatus_invalid;
    };
    Facts wrong_root = sample;
    wrong_root.body.kinds[1] = ast::k_stmt;
    Facts wrong_kind = sample;
    wrong_kind.body.kinds[2] = ast::k_expr;
    const bool body_refused =
        bad_body(make(ret, {CxfTag_statements, 2}, two_fns)) &&
        bad_body(make(ret, {}, {CxfTag_body, 2, CxfTag_body, 3})) &&
        bad_body(make(ret, {CxfTag_label, 1}, two_fns)) &&
        bad_body(make(static_cast<uint8_t>(Stmt::Break), {}, two_fns)) &&
        bad_body(make(ret, {}, {CxfTag_body, 2})) && bad_body(make(15, {}, two_fns)) &&
        bad_body(make(static_cast<uint8_t>(Stmt::If), {}, two_fns)) && bad_body(wrong_kind) &&
        loop(5) == CxfBorrowStatus_invalid && bad_body(wrong_root);
    return refused && body_refused &&
           borrow_words(session, sample, &out) == CxfBorrowStatus_checked;
}
} // namespace crux::frontend_cx
