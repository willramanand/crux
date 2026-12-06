// P3.5 borrow checker seam (docs/architecture/frontend-crux.md "P3.5 plan"): passes the fns the
// C++ borrow pass checked (crux.hpp BorrowFnRecord, check order) and their checked bodies to
// cxf_borrow, whose `crux-borrow-1` dump body src/borrow_dump.cpp writes under --frontend=crux.
// Shadow mode: the C++ borrow checker still decides; B2-B5 widen the body arena as the Crux port
// grows.
#include "borrow_cfg.hpp"
#include "crux.hpp"
#include "cxf_abi.h"
#include "frontend_cx/ast_schema.hpp"
#include "frontend_cx/bridge.hpp"
#include "frontend_cx/host.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace crux::frontend_cx {
namespace {
constexpr uint32_t facts_format = 13;

struct TransparentHash {
    using is_transparent = void;
    size_t operator()(std::string_view sv) const noexcept {
        return std::hash<std::string_view>{}(sv);
    }
};
using StringIdMap = std::unordered_map<std::string, uint32_t, TransparentHash, std::equal_to<>>;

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
// body, otherwise, init, increment; B4: destructure (1 = a destructure binding, 2 = its end, 4 =
// a part; B4 slice 4: 8 = a `for` loop's `$s` head binding, borrowing.cpp `for_heads`). Expr (sub =
// kind): symbol, terminates, operands_first, constant (1 = a constant other than 0, B4: 2 = the
// constant 0), borrow_bits, link_name (1 = set), args, arms; B4: is_place, borrow_source (a call's
// special fields, `call_bits`), op (a Binary `&&` 1, `||` 2, `??` 3; a PointerMethod's
// `pointer_method`; B5: a Cast to `&I` / `own Fn(..)` 1); B4 slice 2 (format 5):
// mutable_place, field_indices (a Member's, not a union member's). MatchArm: symbols, types
// (borrow_bits per binding type), terminates, guard, expr, body. borrow_bits (B2): 1 = the type
// contains a borrow, 2 = a reference, 4 = a ref struct, 8 = its drop reads loans; B4: 16 = not
// copyable, 32 = contains an obligation, 64 = a reference whose referent contains a borrow
// (`type_bits`). A parent's id is below its children's (begin before the children), and a node has
// one parent (the Crux side checks both).
// B5 slice 2 (format 8): borrowing.cpp `borrow_paths` (the projection of each reference a value
// of the type carries, and whether it is `&mut`), with the type each path ends at.
struct BorrowPath {
    std::vector<uint32_t> at;
    bool mut = false;
    const Type* type = nullptr;
};

class BorrowPaths {
  public:
    explicit BorrowPaths(const Program& p) : program(p) {}

    void collect(const Type& type, std::vector<uint32_t> prefix,
                 std::vector<BorrowPath>& paths) const {
        if (!type.contains_borrow()) {
            return;
        }
        if (type.reference()) {
            paths.push_back({std::move(prefix), type.form == Type::MutableReference, &type});
        } else if (type.form == Type::Array && type.element) {
            collect(*type.element, std::move(prefix), paths);
        } else if (type.borrow_parameter()) {
            paths.push_back({std::move(prefix), type.traits->mutable_borrows, &type});
        } else if (type.form == Type::Optional && type.element) {
            prefix.push_back(0xfffffffeU); // borrowing.cpp `optional_payload`
            collect(*type.element, std::move(prefix), paths);
        } else if (type.form == Type::Result && type.element && type.error) {
            auto success = prefix;
            success.insert(success.end(), {0, 0});
            collect(*type.element, std::move(success), paths);
            prefix.insert(prefix.end(), {1, 0});
            collect(*type.error, std::move(prefix), paths);
        } else if (type.ref_struct() && type.traits->enumeration) {
            const auto found = program.enumerations->find(type.name);
            if (found == program.enumerations->end()) {
                return;
            }
            const auto& variants = found->second->variants;
            for (size_t v = 0; v < variants.size(); ++v) {
                for (size_t f = 0; f < variants[v].fields.size(); ++f) {
                    auto field = prefix;
                    field.insert(field.end(), {narrow(v), narrow(f)});
                    collect(variants[v].fields[f].type, std::move(field), paths);
                }
            }
        } else if (type.ref_struct()) {
            const auto found = program.structures->find(type.name);
            if (found == program.structures->end()) {
                return;
            }
            const auto& fields = found->second->fields;
            for (size_t f = 0; f < fields.size(); ++f) {
                auto field = prefix;
                field.push_back(narrow(f));
                collect(fields[f].type, std::move(field), paths);
            }
        }
    }
    // Every step a struct field (or an array, transparent) ending at a reference: no step needs
    // the variant tags (an optional, a Result, a ref enum) and no `ref T` opaque loan.
    bool plain(const Type& type) const {
        if (!type.contains_borrow() || type.reference()) {
            return true;
        }
        if (type.form == Type::Array && type.element) {
            return plain(*type.element);
        }
        if (!type.ref_struct() || type.borrow_parameter() || type.traits->enumeration) {
            return false;
        }
        const auto found = program.structures->find(type.name);
        if (found == program.structures->end()) {
            return false;
        }
        for (const auto& field : found->second->fields) {
            if (!plain(field.type)) {
                return false;
            }
        }
        return true;
    }
    // A path list: count, then per path (length << 1 | mut) and its projection.
    void put(std::vector<uint32_t>& out, const std::vector<BorrowPath>& paths) const {
        out.push_back(narrow(paths.size()));
        for (const auto& path : paths) {
            out.push_back((narrow(path.at.size()) << 1) | (path.mut ? 1U : 0U));
            out.insert(out.end(), path.at.begin(), path.at.end());
        }
    }

  private:
    const Program& program;
};

// Format 9: interned borrow-type and obligation-type descriptors for flow.cx (one table per
// borrow_facts call, appended after the units).
struct BorrowTypeEntry {
    uint32_t kind = 0;
    uint32_t flags = 0;
    uint32_t referent_ob = 0;
    bool plain = true;
    std::vector<uint32_t> data;
};

struct ObChild {
    std::vector<uint32_t> steps;
    uint32_t ob_id = 0;
};

struct ObTypeEntry {
    uint32_t flags = 0;
    uint32_t hint_start = 0;
    uint32_t hint_end = 0;
    std::vector<ObChild> children;
};

class TypeTables {
  public:
    TypeTables(const Program& p, Facts& f) : program(p), facts(f) {}
    const Program& prog() const {
        return program;
    }

    bool is_plain(uint32_t bt) const {
        return bt == 0 || bt_entries[bt - 1].plain;
    }
    uint32_t elem_bt(uint32_t bt) const {
        return bt == 0 || bt_entries[bt - 1].data.empty() ? 0 : bt_entries[bt - 1].data[0];
    }

    static uint32_t opt_depth(const Type& t) {
        uint32_t depth = 0;
        const Type* cur = &t;
        while (cur && cur->form == Type::Optional && depth < 31) {
            ++depth;
            cur = cur->element.get();
        }
        return depth;
    }

    uint32_t bt_id(const Type& t) {
        if (!t.contains_borrow()) {
            return 0;
        }
        key_buf.clear();
        type_key(t, key_buf);
        if (const auto it = bt_map.find(key_buf); it != bt_map.end()) {
            return it->second;
        }
        const uint32_t id = static_cast<uint32_t>(bt_entries.size()) + 1;
        bt_map.emplace(key_buf, id);
        bt_entries.emplace_back();

        BorrowTypeEntry entry;
        entry.flags = (t.contains_ref_struct() ? 2U : 0U) |
                      (t.form == Type::MutableReference ? 4U : 0U) |
                      (t.reference() && t.element && t.element->form == Type::Result ? 8U : 0U);
        if (t.reference()) {
            entry.kind = 0;
            entry.plain = true;
            if (t.form == Type::MutableReference) {
                entry.flags |= 1U;
            }
            if (t.element) {
                if (const uint32_t elem_bt = bt_id(*t.element)) {
                    entry.data.push_back(elem_bt);
                }
                if (t.element->contains_obligation()) {
                    entry.referent_ob = ob_id(*t.element);
                }
            }
        } else if (t.borrow_parameter()) {
            entry.kind = 1;
            entry.plain = false;
            if (t.traits && t.traits->mutable_borrows) {
                entry.flags |= 1U;
            }
        } else if (t.form == Type::Array && t.element) {
            entry.kind = 2;
            const uint32_t elem_bt = bt_id(*t.element);
            entry.data.push_back(elem_bt);
            entry.plain = is_plain(elem_bt);
        } else if (t.form == Type::Optional && t.element) {
            entry.kind = 3;
            entry.data.push_back(bt_id(*t.element));
            entry.plain = false;
        } else if (t.form == Type::Result && t.element && t.error) {
            entry.kind = 4;
            entry.data.push_back(bt_id(*t.element));
            entry.data.push_back(bt_id(*t.error));
            entry.plain = false;
        } else if (t.ref_struct() && t.traits && t.traits->enumeration) {
            entry.kind = 5;
            entry.plain = false;
            if (const auto found = program.enumerations->find(t.name);
                found != program.enumerations->end()) {
                const auto& variants = found->second->variants;
                entry.data.push_back(static_cast<uint32_t>(variants.size()));
                for (size_t v = 0; v < variants.size(); ++v) {
                    const size_t count_at = entry.data.size();
                    entry.data.push_back(0);
                    uint32_t count = 0;
                    for (size_t f = 0; f < variants[v].fields.size(); ++f) {
                        if (const uint32_t child = bt_id(variants[v].fields[f].type)) {
                            entry.data.push_back(static_cast<uint32_t>(f));
                            entry.data.push_back(child);
                            ++count;
                        }
                    }
                    entry.data[count_at] = count;
                }
            } else {
                entry.data.push_back(0);
            }
        } else if (t.ref_struct()) {
            entry.kind = 6;
            if (const auto found = program.structures->find(t.name);
                found != program.structures->end()) {
                const auto& fields = found->second->fields;
                bool all_plain = true;
                entry.data.push_back(0);
                uint32_t count = 0;
                for (size_t f = 0; f < fields.size(); ++f) {
                    if (const uint32_t child = bt_id(fields[f].type)) {
                        entry.data.push_back(static_cast<uint32_t>(f));
                        entry.data.push_back(child);
                        ++count;
                        if (!is_plain(child)) {
                            all_plain = false;
                        }
                    }
                }
                entry.data[0] = count;
                entry.plain = all_plain;
            } else {
                entry.data.push_back(0);
                entry.plain = false;
            }
        } else {
            entry.kind = 7;
            entry.plain = false;
        }
        bt_entries[id - 1] = std::move(entry);
        return id;
    }

    uint32_t ob_id(const Type& t) {
        if (!t.contains_obligation()) {
            return 0;
        }
        key_buf.clear();
        type_key(t, key_buf);
        if (const auto it = ob_map.find(key_buf); it != ob_map.end()) {
            return it->second;
        }
        const uint32_t id = static_cast<uint32_t>(ob_entries.size()) + 1;
        ob_map.emplace(key_buf, id);
        ob_entries.emplace_back();

        ObTypeEntry entry;
        const bool is_enum = t.form == Type::Named && t.traits && t.traits->enumeration;
        const bool is_linear_root = t.form == Type::Named && t.traits && t.traits->linear_root;
        entry.flags = (t.contains_result() ? 1U : 0U) | (t.contains_linear() ? 2U : 0U) |
                      (t.form == Type::Result ? 4U : 0U) | (is_linear_root ? 8U : 0U) |
                      (t.form == Type::Optional ? 16U : 0U) | (t.form == Type::Owner ? 32U : 0U) |
                      (t.form == Type::Named && is_enum ? 64U : 0U) |
                      (t.form == Type::Named && !is_enum ? 128U : 0U);
        if (t.contains_linear()) {
            const std::string hint = linear_consume_hint(program, t);
            entry.hint_start = static_cast<uint32_t>(facts.bytes.size());
            facts.bytes += hint;
            entry.hint_end = static_cast<uint32_t>(facts.bytes.size());
        }
        if (t.form == Type::Result && t.element && t.error) {
            if (const uint32_t c = ob_id(*t.element)) {
                entry.children.push_back({{0, 0}, c});
            }
            if (const uint32_t c = ob_id(*t.error)) {
                entry.children.push_back({{1, 0}, c});
            }
        } else if (t.form == Type::Optional && t.element) {
            if (const uint32_t c = ob_id(*t.element)) {
                entry.children.push_back({{0xfffffffeU}, c});
            }
        } else if (t.form == Type::Owner && t.element) {
            if (const uint32_t c = ob_id(*t.element)) {
                entry.children.push_back({{0xffffffffU}, c});
            }
        } else if (t.form == Type::Named && is_enum) {
            if (const auto found = program.enumerations->find(t.name);
                found != program.enumerations->end()) {
                const auto& variants = found->second->variants;
                for (size_t v = 0; v < variants.size(); ++v) {
                    for (size_t f = 0; f < variants[v].fields.size(); ++f) {
                        if (const uint32_t c = ob_id(variants[v].fields[f].type)) {
                            entry.children.push_back(
                                {{static_cast<uint32_t>(v), static_cast<uint32_t>(f)}, c});
                        }
                    }
                }
            }
        } else if (t.form == Type::Named) {
            if (const auto found = program.structures->find(t.name);
                found != program.structures->end()) {
                const auto& fields = found->second->fields;
                for (size_t f = 0; f < fields.size(); ++f) {
                    if (const uint32_t c = ob_id(fields[f].type)) {
                        entry.children.push_back({{static_cast<uint32_t>(f)}, c});
                    }
                }
            }
        }
        ob_entries[id - 1] = std::move(entry);
        return id;
    }

    void write(std::vector<uint32_t>& out) const {
        out.push_back(static_cast<uint32_t>(bt_entries.size()));
        for (const auto& e : bt_entries) {
            out.push_back(e.kind);
            out.push_back(e.flags);
            out.push_back(e.referent_ob);
            if (e.kind == 0 || e.kind == 2 || e.kind == 3 || e.kind == 4) {
                out.push_back(static_cast<uint32_t>(e.data.size()));
                out.insert(out.end(), e.data.begin(), e.data.end());
            } else if (e.kind == 5 || e.kind == 6) {
                out.insert(out.end(), e.data.begin(), e.data.end());
            } else {
                out.push_back(0);
            }
        }
        out.push_back(static_cast<uint32_t>(ob_entries.size()));
        for (const auto& e : ob_entries) {
            out.push_back(e.flags);
            out.push_back(e.hint_start);
            out.push_back(e.hint_end);
            out.push_back(static_cast<uint32_t>(e.children.size()));
            for (const auto& c : e.children) {
                out.push_back(static_cast<uint32_t>(c.steps.size()));
                out.insert(out.end(), c.steps.begin(), c.steps.end());
                out.push_back(c.ob_id);
            }
        }
    }

  private:
    const Program& program;
    Facts& facts;
    StringIdMap bt_map;
    std::vector<BorrowTypeEntry> bt_entries;
    StringIdMap ob_map;
    std::vector<ObTypeEntry> ob_entries;
    std::string key_buf;

    static void type_key(const Type& t, std::string& out) {
        out.push_back(static_cast<char>(t.form));
        uint8_t tb = 0;
        if (t.traits) {
            tb = (t.traits->borrows ? 1U : 0U) | (t.traits->mutable_borrows ? 2U : 0U) |
                 (t.traits->enumeration ? 4U : 0U) | (t.traits->linear_root ? 8U : 0U) |
                 (t.traits->results ? 16U : 0U) | (t.traits->linear ? 32U : 0U);
        }
        out.push_back(static_cast<char>(tb));
        if (t.form == Type::Named || t.form == Type::Parameter || t.form == Type::Interface ||
            t.form == Type::FnPointer) {
            out.append(t.name.str());
            out.push_back('\0');
        }
        if (t.form == Type::Array) {
            for (int k = 0; k < 8; ++k) {
                out.push_back(static_cast<char>((t.length >> (8 * k)) & 0xff));
            }
        }
        if (t.element) {
            out.push_back(1);
            type_key(*t.element, out);
        } else {
            out.push_back(0);
        }
        if (t.error) {
            out.push_back(1);
            type_key(*t.error, out);
        } else {
            out.push_back(0);
        }
    }
};

// Each fn's body as an arena tree. Format 8: Member / Initializer / Variant nodes carry their
// field_indices, a Call whose ref-struct type has plain borrow paths carries them (`fields`).
class BodyWriter {
  public:
    BodyWriter(ast::Arena& out, const BorrowPaths& p, TypeTables& t) : a(out), paths(p), types(t) {}

    uint32_t root(const std::vector<const Function*>& fns) {
        const uint32_t id = begin(ast::k_module, 0, Span{});
        const size_t base = pairs_scratch.size();
        for (const Function* fn : fns) {
            const uint32_t body_id = fn && fn->body ? stmt(*fn->body) : 0;
            put(CxfTag_body, body_id);
        }
        end_from(id, base);
        a.root = id;
        return id;
    }
    bool ok = true;

    // B5 slice 2 (format 8): 128 = borrow paths that are not plain (`BorrowPaths::plain`), of the
    // type or (a reference) of its referent.
    uint32_t type_bits(const Type& t, uint32_t bt) const {
        const bool carried = t.reference() && t.element && t.element->contains_borrow();
        const bool nonplain =
            bt != 0 && (!types.is_plain(bt) || (carried && !types.is_plain(types.elem_bt(bt))));
        return (t.contains_borrow() ? 1U : 0U) | (t.reference() ? 2U : 0U) |
               (t.ref_struct() ? 4U : 0U) | (t.drop_reads_loans() ? 8U : 0U) |
               (t.copyable() ? 0U : 16U) | (t.contains_obligation() ? 32U : 0U) |
               (carried ? 64U : 0U) | (nonplain ? 128U : 0U);
    }
    // B4: a call's special fields (borrowing.cpp `evaluate` Call), 0 = a plain call. B5 (format
    // 7): 256 = a `from p.field` / carried source (`borrow_field`, `borrow_carried`), bits 9 and
    // up = the borrow_source argument index.
    static uint32_t call_bits(const Expr& e) {
        const uint32_t index = e.borrow_source ? narrow(*e.borrow_source) : 0;
        return (e.borrow_source ? 1U : 0U) | (e.borrow_sources_more ? 2U : 0U) |
               (e.store_into ? 4U : 0U) | (e.store_result ? 8U : 0U) | (e.fresh_loan ? 16U : 0U) |
               (e.carried_view ? 32U : 0U) | (e.scoped_spawn ? 64U : 0U) |
               (e.result_constructor ? 128U : 0U) |
               (!e.borrow_field.empty() || e.borrow_carried ? 256U : 0U) |
               (index < (1U << 22) ? index << 9 : 0x7ffffe00U);
    }
    // B4 slice 3 (format 6): a PointerMethod's evaluate case (borrowing.cpp `evaluate`
    // default): 0 = each operand read, 1 = `as_ptr` / `as_mut_ptr` (operands inspected), 2 =
    // `meta_variant_is` (the target only); B5 (format 7) the views with their own loans: 3 =
    // `bytes_of[_mut]`, 4 = `meta_variant_field[_mut]`, 5 = `from_raw_parts[_mut]`, 6 =
    // `from_raw_parts_split`.
    static uint32_t pointer_method(std::string_view text) {
        if (text == "as_ptr" || text == "as_mut_ptr") {
            return 1;
        }
        if (text == "meta_variant_is") {
            return 2;
        }
        if (text == "bytes_of" || text == "bytes_of_mut") {
            return 3;
        }
        if (text == "meta_variant_field" || text == "meta_variant_field_mut") {
            return 4;
        }
        if (text == "from_raw_parts" || text == "from_raw_parts_mut") {
            return 5;
        }
        if (text == "from_raw_parts_split") {
            return 6;
        }
        return 0;
    }

  private:
    ast::Arena& a;
    const BorrowPaths& paths;
    TypeTables& types;
    StringIdMap link_names;
    StringIdMap str_ids;
    std::vector<uint32_t> pairs_scratch;
    std::vector<BorrowPath> path_scratch;
    std::vector<uint32_t> word_scratch;

    uint32_t text_id(std::string_view s) {
        if (s.empty()) {
            return 0;
        }
        if (const auto it = str_ids.find(s); it != str_ids.end()) {
            return it->second;
        }
        a.strings.insert(a.strings.end(), s.begin(), s.end());
        a.string_ends.push_back(offset(a.strings.size()));
        const uint32_t id = offset(a.string_ends.size());
        str_ids.emplace(s, id);
        return id;
    }

    static uint32_t word(int value) {
        return static_cast<uint32_t>(value);
    }
    void put(uint32_t tag, uint32_t value) {
        pairs_scratch.push_back(tag);
        pairs_scratch.push_back(value);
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
    void end_from(uint32_t id, size_t base) {
        a.firsts[id] = offset(a.extra.size());
        a.lens[id] = offset((pairs_scratch.size() - base) / 2);
        a.extra.insert(a.extra.end(), pairs_scratch.begin() + static_cast<ptrdiff_t>(base),
                       pairs_scratch.end());
        pairs_scratch.resize(base);
    }
    uint32_t expr_or_none(const std::unique_ptr<Expr>& e) {
        return e ? expr(*e) : 0;
    }
    uint32_t stmt_or_none(const std::unique_ptr<Stmt>& s) {
        return s ? stmt(*s) : 0;
    }
    uint32_t stmt(const Stmt& s) {
        const uint32_t id = begin(ast::k_stmt, static_cast<uint8_t>(s.kind), s.span);
        const size_t base = pairs_scratch.size();
        if (s.symbol != -1) {
            put(CxfTag_symbol, word(s.symbol));
        }
        if (s.loop_depth != -1) {
            put(CxfTag_loop_depth, word(s.loop_depth));
        }
        if (s.value_first) {
            put(CxfTag_value_first, 1);
        }
        const uint32_t bt = types.bt_id(s.type);
        if (const uint32_t bits = type_bits(s.type, bt)) {
            put(CxfTag_borrow_bits, bits);
        }
        if (bt) {
            put(CxfTag_type_, bt);
        }
        if (const uint32_t ob = types.ob_id(s.type)) {
            put(CxfTag_result_positions, ob);
        }
        if (const uint32_t depth = TypeTables::opt_depth(s.type)) {
            put(CxfTag_depth, depth);
        }
        if (s.op == "=") {
            put(CxfTag_op, 1);
        }
        if (const uint32_t bits = (s.destructure ? 1U : 0U) | (s.destructure_end ? 2U : 0U) |
                                  (s.destructure_part ? 4U : 0U) |
                                  (s.kind == Stmt::Binding && s.name.starts_with("$s") ? 8U : 0U)) {
            put(CxfTag_destructure, bits);
        }
        const auto child = [&](uint32_t tag, uint32_t value) {
            if (value) {
                put(tag, value);
            }
        };
        child(CxfTag_expr, expr_or_none(s.expr));
        child(CxfTag_condition, expr_or_none(s.condition));
        child(CxfTag_place, expr_or_none(s.place));
        for (const auto& inner : s.statements) {
            const uint32_t inner_id = stmt_or_none(inner);
            put(CxfTag_statements, inner_id);
        }
        child(CxfTag_body, stmt_or_none(s.body));
        child(CxfTag_otherwise, stmt_or_none(s.otherwise));
        child(CxfTag_init, stmt_or_none(s.init));
        child(CxfTag_increment, stmt_or_none(s.increment));
        end_from(id, base);
        return id;
    }
    uint32_t expr(const Expr& e) {
        const uint32_t id = begin(ast::k_expr, static_cast<uint8_t>(e.kind), e.span);
        const size_t base = pairs_scratch.size();
        if (e.symbol != -1) {
            put(CxfTag_symbol, word(e.symbol));
        }
        if (e.terminates) {
            put(CxfTag_terminates, 1);
        }
        if (e.operands_first) {
            put(CxfTag_operands_first, 1);
        }
        if (e.constant) {
            put(CxfTag_constant, *e.constant != 0 ? 1 : 2);
        }
        const uint32_t bt = types.bt_id(e.type);
        if (const uint32_t bits = type_bits(e.type, bt)) {
            put(CxfTag_borrow_bits, bits);
        }
        if (bt) {
            put(CxfTag_type_, bt);
        }
        if (const uint32_t ob = types.ob_id(e.type)) {
            put(CxfTag_result_positions, ob);
        }
        if (const uint32_t depth = TypeTables::opt_depth(e.type)) {
            put(CxfTag_depth, depth);
        }
        if (!e.link_name.empty()) {
            auto it = link_names.find(e.link_name);
            if (it == link_names.end()) {
                it = link_names.emplace(e.link_name, narrow(link_names.size() + 1)).first;
            }
            put(CxfTag_link_name, it->second);
        }
        if (e.kind == Expr::Integer) {
            const bool lang_text =
                (e.literal == Expr::Literal::Text || e.literal == Expr::Literal::CText ||
                 e.literal == Expr::Literal::WText) &&
                e.type.ref_struct();
            if (e.literal == Expr::Literal::Bytes || e.literal == Expr::Literal::DirEntries) {
                put(CxfTag_literal, 1);
            } else if (lang_text) {
                put(CxfTag_literal, 2);
            }
        }
        if (e.kind == Expr::Dereference && !e.args.empty() && e.args[0]) {
            if (e.args[0]->type.pointer()) {
                put(CxfTag_op, 2);
            } else if (e.args[0]->type.form == Type::Owner) {
                put(CxfTag_op, 3);
            } else if (e.is_place && e.type.interface_reference() &&
                       e.args[0]->kind == Expr::Name && e.args[0]->link_name.empty()) {
                put(CxfTag_op, 1);
            }
        }
        if (e.kind == Expr::Member && e.union_member) {
            put(CxfTag_op, 1);
        }
        if ((e.kind == Expr::Name || (e.kind == Expr::Member && !e.union_member)) &&
            !e.text.empty()) {
            a.texts[id] = text_id(e.text);
        }
        if (e.kind == Expr::Member && !e.union_member && !e.args.empty() && e.args[0]) {
            const Type& base_ty = e.args[0]->type;
            const Type& owner =
                (base_ty.reference() && base_ty.element) ? *base_ty.element : base_ty;
            const auto& progs = types.prog();
            auto found = owner.form == Type::Owner ? progs.structures->end()
                                                   : progs.structures->find(owner.name);
            if (found == progs.structures->end()) {
                put(CxfTag_struct_type, 1);
            } else if (found->second->has_destructor()) {
                put(CxfTag_destructor_target, text_id(found->second->name));
            }
        }
        if (e.kind == Expr::Move && !e.type.copyable() && borrow_cfg::may_need_cleanup(e.type)) {
            put(CxfTag_op, 1);
        }
        if (e.kind == Expr::Temporary && e.type.needs_cleanup()) {
            put(CxfTag_op, 1);
        }
        if (e.is_place) {
            put(CxfTag_is_place, 1);
        }
        if (e.mutable_place) {
            put(CxfTag_mutable_place, 1);
        }
        // B5 slice 2 (format 8): an Initializer's / Variant's field per argument too.
        if ((e.kind == Expr::Member && !e.union_member) || e.kind == Expr::Initializer ||
            e.kind == Expr::Variant) {
            for (const size_t index : e.field_indices) {
                put(CxfTag_field_indices, narrow(index));
            }
        }
        // B5 slice 2 part 2: `from p.field` call field path (tag 29).
        if (e.kind == Expr::Call && !e.borrow_field.empty()) {
            for (const size_t field : e.borrow_field) {
                put(CxfTag_borrow_field, narrow(field));
            }
        }
        // B5 slice 2 (format 8): a call's ref-struct result's borrow paths (`BorrowPaths::put`
        // words), one `fields` pair per word.
        if (e.kind == Expr::Call && e.type.ref_struct() && types.is_plain(bt)) {
            path_scratch.clear();
            paths.collect(e.type, {}, path_scratch);
            word_scratch.clear();
            paths.put(word_scratch, path_scratch);
            for (const uint32_t w : word_scratch) {
                put(CxfTag_fields, w);
            }
        }
        if (e.kind == Expr::Binary) {
            const uint32_t op = e.text == "&&"   ? 1U
                                : e.text == "||" ? 2U
                                : e.text == "??" ? 3U
                                                 : 0U;
            if (op) {
                put(CxfTag_op, op);
            }
        }
        if (e.kind == Expr::Cast && (e.type.interface_reference() || e.type.owned_closure())) {
            put(CxfTag_op, 1); // B5: the cast keeps its operand's loans (R4d d1 / d4)
        }
        if (e.kind == Expr::PointerMethod) {
            if (const uint32_t op = pointer_method(e.text)) {
                put(CxfTag_op, op);
            }
        }
        if (e.kind == Expr::Match && e.text.starts_with("if")) {
            put(CxfTag_op, 1);
        }
        if (const uint32_t bits = call_bits(e)) {
            put(CxfTag_borrow_source, bits);
        }
        if (e.kind == Expr::Call && e.borrow_sources_more) {
            for (const size_t idx : *e.borrow_sources_more) {
                put(CxfTag_borrow_from_more, narrow(idx));
            }
        }
        if (e.kind == Expr::Call && e.store_into) {
            for (const auto& entry : *e.store_into) {
                put(CxfTag_entries, narrow(entry.dest));
                const uint32_t flags =
                    (entry.whole ? 1U : 0U) | (entry.exact ? 2U : 0U) | (entry.opaque ? 4U : 0U);
                put(CxfTag_entries, flags);
                put(CxfTag_entries, narrow(entry.sources.size()));
                for (const auto& src : entry.sources) {
                    put(CxfTag_entries, narrow(src.index));
                    put(CxfTag_entries, static_cast<uint32_t>(src.kind));
                }
            }
        }
        if (e.kind != Expr::Integer) {
            for (const auto& arg : e.args) {
                const uint32_t arg_id = expr_or_none(arg);
                put(CxfTag_args, arg_id);
            }
        }
        for (const auto& arm : e.arms) {
            const uint32_t arm_id = arm ? this->arm(*arm) : 0;
            put(CxfTag_arms, arm_id);
        }
        end_from(id, base);
        return id;
    }
    uint32_t arm(const MatchArm& m) {
        const uint32_t id = begin(ast::k_arm, 0, m.span);
        const size_t base = pairs_scratch.size();
        for (const int symbol : m.symbols) {
            put(CxfTag_symbols, word(symbol));
        }
        for (const Type& type : m.types) {
            const uint32_t bt = types.bt_id(type);
            put(CxfTag_types, type_bits(type, bt));
            put(CxfTag_type_, bt);
            put(CxfTag_result_positions, types.ob_id(type));
            put(CxfTag_depth, TypeTables::opt_depth(type));
        }
        if (m.wildcard) {
            put(CxfTag_wildcard, 1);
        }
        if (m.is_struct_pattern) {
            put(CxfTag_is_struct_pattern, 1);
        }
        if (m.variant_index != 0) {
            put(CxfTag_variant_index, narrow(m.variant_index));
        }
        if (!m.field_tests.empty()) {
            put(CxfTag_test, 1);
        }
        for (const size_t idx : m.field_indices) {
            put(CxfTag_field_indices, narrow(idx));
        }
        if (!m.field_paths.empty()) {
            put(CxfTag_fields, narrow(m.field_paths.size()));
            for (const auto& path : m.field_paths) {
                put(CxfTag_fields, narrow(path.size()));
                for (const size_t step : path) {
                    put(CxfTag_fields, narrow(step & ~MatchArm::match_variant_step));
                }
            }
        }
        if (m.terminates) {
            put(CxfTag_terminates, 1);
        }
        if (m.guard) {
            const uint32_t g_id = expr(*m.guard);
            put(CxfTag_guard, g_id);
        }
        if (m.expr) {
            const uint32_t e_id = expr(*m.expr);
            put(CxfTag_expr, e_id);
        }
        if (m.body) {
            const uint32_t b_id = stmt(*m.body);
            put(CxfTag_body, b_id);
        }
        end_from(id, base);
        return id;
    }
};

struct ReturnScratch {
    struct ParamName {
        uint32_t index;
        uint32_t start;
        uint32_t end;
    };
    std::vector<uint32_t> relaxed;
    std::vector<ParamName> mut_params;
    std::string name;
    std::vector<uint32_t> symbols;
};

// B4 slice 3 (format 6): what borrowing.cpp `verify_return` reads of the fn. Words: flags (1 =
// fresh_loan or carried_view: no return check, 2 = a borrow_source, 4 = a `from p.field` source,
// 8 = further `from a, b` sources), the source parameter's symbol (UINT32_MAX = none), the
// message's input name (`p`, `p.f`, `a', 'b`), the further sources' count and their symbols.
void return_facts(const Function* fn, Facts& facts, ReturnScratch& scratch) {
    if (!fn) {
        facts.words.push_back(0);
        facts.words.push_back(UINT32_MAX);
        facts.text("");
        facts.words.push_back(0);
        facts.words.push_back(0);
        facts.words.push_back(0);
        return;
    }
    const bool source = fn->borrow_source && *fn->borrow_source < fn->parameters.size();
    const auto* more = fn->borrow_sources_more.get();
    scratch.relaxed.clear();
    if (fn->store_into) {
        for (const auto& entry : *fn->store_into) {
            if (!entry.whole) {
                continue;
            }
            for (const auto& src : entry.sources) {
                if (src.kind == StoreInto::Value) {
                    scratch.relaxed.push_back(narrow(entry.dest));
                    scratch.relaxed.push_back(narrow(src.index));
                }
            }
        }
    }
    scratch.mut_params.clear();
    for (size_t i = 0; i < fn->parameters.size(); ++i) {
        if (fn->parameters[i].type.form == Type::MutableReference) {
            const uint32_t s = narrow(facts.bytes.size());
            facts.bytes += fn->parameters[i].name;
            const uint32_t e = narrow(facts.bytes.size());
            scratch.mut_params.push_back({narrow(i), s, e});
        }
    }
    facts.words.push_back(((fn->fresh_loan || fn->carried_view) ? 1U : 0U) | (source ? 2U : 0U) |
                          (fn->borrow_field.empty() ? 0U : 4U) | (more ? 8U : 0U) |
                          (fn->linear_consumer ? 16U : 0U) | (scratch.relaxed.empty() ? 0U : 32U) |
                          (scratch.mut_params.empty() ? 0U : 64U) | (fn->scope_body ? 128U : 0U));
    scratch.name.clear();
    if (source) {
        const auto& parameter = fn->parameters[*fn->borrow_source];
        facts.words.push_back(static_cast<uint32_t>(parameter.symbol));
        scratch.name = parameter.name;
        if (!fn->borrow_field.empty()) {
            for (const auto& part : fn->borrow_from_fields) {
                scratch.name += '.';
                scratch.name += part;
            }
        }
    } else {
        facts.words.push_back(UINT32_MAX);
    }
    scratch.symbols.clear();
    if (more) {
        for (const size_t i : *more) {
            if (i < fn->parameters.size()) {
                scratch.name += "', '";
                scratch.name += fn->parameters[i].name;
                scratch.symbols.push_back(static_cast<uint32_t>(fn->parameters[i].symbol));
            }
        }
    }
    facts.text(scratch.name);
    facts.words.push_back(narrow(scratch.symbols.size()));
    facts.words.insert(facts.words.end(), scratch.symbols.begin(), scratch.symbols.end());
    facts.words.push_back(narrow(fn->span.start));
    facts.words.push_back(narrow(fn->span.end < fn->span.start ? fn->span.start : fn->span.end));
    if (!fn->borrow_field.empty()) {
        facts.words.push_back(narrow(fn->borrow_field.size()));
        for (const size_t field : fn->borrow_field) {
            facts.words.push_back(narrow(field));
        }
    }
    if (!scratch.relaxed.empty()) {
        facts.words.push_back(narrow(scratch.relaxed.size() / 2));
        facts.words.insert(facts.words.end(), scratch.relaxed.begin(), scratch.relaxed.end());
    }
    if (!scratch.mut_params.empty()) {
        facts.words.push_back(narrow(scratch.mut_params.size()));
        for (const auto& mp : scratch.mut_params) {
            facts.words.push_back(mp.index);
            facts.words.push_back(mp.start);
            facts.words.push_back(mp.end);
        }
    }
}

// B5 slice 2 (format 10): what borrowing.cpp `analyse` reads of a ref-struct (4) or
// carried-referent (64) parameter: its borrow paths, then the referent's (a 64 parameter's
// carried loans; count 0 otherwise), then the nested-carried groups (`carried_nested` for each
// inner path whose reference referent contains a borrow: group count, then per group the inner
// path index and its referent's `BorrowPaths::put` list).
void parameter_paths(const BorrowPaths& paths, const Type& type, std::vector<uint32_t>& words) {
    std::vector<BorrowPath> outer;
    paths.collect(type, {}, outer);
    paths.put(words, outer);
    if (!type.reference() || !type.element || !type.element->contains_borrow()) {
        words.push_back(0);
        words.push_back(0);
        return;
    }
    std::vector<BorrowPath> inner;
    paths.collect(*type.element, {}, inner);
    paths.put(words, inner);
    std::vector<std::pair<uint32_t, std::vector<BorrowPath>>> groups;
    for (size_t idx = 0; idx < inner.size(); ++idx) {
        const auto& path = inner[idx];
        if (path.type && path.type->reference() && path.type->element &&
            path.type->element->contains_borrow()) {
            std::vector<BorrowPath> nested;
            paths.collect(*path.type->element, {}, nested);
            groups.emplace_back(static_cast<uint32_t>(idx), std::move(nested));
        }
    }
    words.push_back(narrow(groups.size()));
    for (const auto& [idx, nested] : groups) {
        words.push_back(idx);
        paths.put(words, nested);
    }
}

// Words (compiler/src/borrow/dump.cx `run`): format, unit count, then per unit its module name,
// (format 7) its source text (E0202's loan line:col and notes), fn count and per fn its link name,
// then (B4) its parameter count and per parameter (symbol, borrow_bits) (format 8: a 4 / 64
// parameter adds its `parameter_paths`), then (format 6) its
// `return_facts`; strings as (start, end) byte ranges. The body arena has one root `body` pair per
// fn in the same order.
bool borrow_facts(const Program& program, const std::vector<BorrowFnRecord>& fns, Facts& facts) {
    const BorrowPaths paths(program);
    TypeTables types(program, facts);
    BodyWriter writer(facts.body, paths, types);
    facts.words.reserve(fns.size() * 24 + program.units.size() * 8 + 64);
    facts.words = {facts_format, narrow(program.units.size())};
    size_t source_bytes = 0;
    for (const auto& unit : program.units) {
        if (unit->source) {
            source_bytes += unit->source->text.size();
        }
    }
    facts.bytes.reserve(source_bytes + fns.size() * 32);
    const size_t est_nodes = fns.size() * 16 + 16;
    facts.body.kinds.reserve(est_nodes);
    facts.body.subs.reserve(est_nodes);
    facts.body.starts.reserve(est_nodes);
    facts.body.ends.reserve(est_nodes);
    facts.body.texts.reserve(est_nodes);
    facts.body.firsts.reserve(est_nodes);
    facts.body.lens.reserve(est_nodes);
    facts.body.extra.reserve(est_nodes * 8);
    ReturnScratch ret_scratch;
    // Per unit its fns in check order (borrow_dump.cpp y_unit); body pairs in the same order.
    std::vector<const Function*> bodies;
    bodies.reserve(fns.size());
    const auto units = borrow_dump_by_unit(program, fns);
    for (size_t i = 0; i < program.units.size(); ++i) {
        facts.text(program.units[i]->module.name);
        const Source* unit_source = program.units[i]->source;
        facts.text(unit_source ? std::string_view(unit_source->text) : std::string_view());
        facts.words.push_back(narrow(units[i].size()));
        for (const size_t k : units[i]) {
            facts.text(fns[k].name);
            const Function* fn = fns[k].function;
            facts.words.push_back(fn ? narrow(fn->parameters.size()) : 0);
            if (fn) {
                for (const auto& parameter : fn->parameters) {
                    const uint32_t bt = types.bt_id(parameter.type);
                    const uint32_t bits = writer.type_bits(parameter.type, bt);
                    facts.words.push_back(static_cast<uint32_t>(parameter.symbol));
                    facts.words.push_back(bits);
                    facts.words.push_back(bt);
                    facts.words.push_back(types.ob_id(parameter.type));
                    facts.words.push_back(TypeTables::opt_depth(parameter.type));
                    if (bits & (4U | 64U | 128U)) {
                        parameter_paths(paths, parameter.type, facts.words);
                    }
                }
            }
            return_facts(fn, facts, ret_scratch);
            bodies.push_back(fn);
        }
    }
    writer.root(bodies);
    types.write(facts.words);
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
    if (!body.strings) {
        body.strings = &no_bytes;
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
    ReturnScratch ret_scratch;
    const auto make = [&](uint8_t sub3, const std::vector<uint32_t>& pairs3,
                          const std::vector<uint32_t>& root_pairs) {
        Facts facts;
        facts.words = {facts_format, 1};
        facts.text("m");
        facts.text("");
        facts.words.push_back(2);
        facts.text("f");
        facts.words.push_back(0);
        return_facts(nullptr, facts, ret_scratch);
        facts.text("g");
        facts.words.push_back(0);
        return_facts(nullptr, facts, ret_scratch);
        facts.words.push_back(0);
        facts.words.push_back(0);
        hand_node(facts.body, ast::k_module, 0, root_pairs);
        hand_node(facts.body, ast::k_stmt, block, {CxfTag_statements, 3});
        hand_node(facts.body, ast::k_stmt, sub3, pairs3);
        facts.body.root = 1;
        return facts;
    };
    const std::vector<uint32_t> two_fns = {CxfTag_body, 2, CxfTag_body, 0};
    const Facts sample = make(ret, {}, two_fns);
    CxfBorrowed out{};
    if (borrow_words(session, sample, &out) != CxfBorrowStatus_checked || out.unsupported != 0) {
        return false;
    }
    const std::string_view want =
        "crux-borrow-1\nunits 1\nunit 0 \"m\"\n  fn \"f\"\n    forward 2 0\n"
        "      b 0 goto succ steps E0 R0\n      b 1 goto succ steps N0\n      scope 0\n"
        "    rank 0 -\n    live 3 2\n      b 0 succ 1 ins B B in\n      b 1 succ ins in\n"
        "      b 2 succ 1 ins A A in\n    addressed\n"
        "    work -\n  fn \"g\"\n    work -\n";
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
    // One tampered copy per bound: format, unit count past the words, a source text past the
    // bytes (format 7), fn count past the words, a string past the bytes, a reversed range, a
    // parameter count past the words (B4), a return name past the bytes and a further-source count
    // past the words (format 6), trailing words.
    auto tampered = [&](size_t word, uint32_t value) {
        Facts copy = sample;
        copy.words[word] = value;
        return borrow_words(session, copy, &out) == CxfBorrowStatus_invalid;
    };
    // Format 10: a ref-struct parameter (symbol 0, bits 1 | 4, bt 0, ob 0, opt 0) with one shared
    // path at field 0, no carried paths, and no nested groups; then a path count, a path length,
    // a carried count, and a nested-group count past the words.
    Facts with_paths = sample;
    with_paths.words[9] = 1;
    with_paths.words.insert(with_paths.words.begin() + 10, {0, 5, 0, 0, 0, 1, 2, 0, 0, 0});
    const auto paths_tampered = [&](size_t word, uint32_t value) {
        Facts copy = with_paths;
        copy.words[word] = value;
        return borrow_words(session, copy, &out) == CxfBorrowStatus_invalid;
    };
    if (borrow_words(session, with_paths, &out) != CxfBorrowStatus_checked ||
        !paths_tampered(15, 0x7fffffff) || !paths_tampered(16, 0x7ffffffe) ||
        !paths_tampered(18, 0x7fffffff) || !paths_tampered(19, 0x7fffffff)) {
        return false;
    }
    Facts trailing = sample;
    trailing.words.push_back(0);
    Facts empty;
    empty.words = {facts_format};
    const bool refused =
        tampered(0, 1) && tampered(1, 2) && tampered(5, 99) && tampered(6, 3) &&
        tampered(6, 0x7fffffff) && tampered(8, 99) && tampered(7, 3) && tampered(9, 7) &&
        tampered(9, 0x7fffffff) && tampered(12, 99) && tampered(14, 9) &&
        tampered(14, 0x7fffffff) &&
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
    // TypeTables & return-facts extension bounds: bt_count/ob_count past words, ob hint past
    // bytes, borrow_field/relaxed/mut_params counts past words, mut_params inverted byte range.
    const size_t n = sample.words.size();
    Facts bad_bt = sample;
    bad_bt.words[n - 2] = 0x7fffffff;
    Facts bad_ob = sample;
    bad_ob.words[n - 1] = 0x7fffffff;
    Facts bad_ob_hint = sample;
    bad_ob_hint.words[n - 1] = 1;
    bad_ob_hint.words.insert(bad_ob_hint.words.end(), {0, 99, 0, 0});
    Facts bad_ret_fields = sample;
    bad_ret_fields.words[10] = 4;
    bad_ret_fields.words.insert(bad_ret_fields.words.begin() + 17, 0x7fffffff);
    Facts bad_ret_relaxed = sample;
    bad_ret_relaxed.words[10] = 32;
    bad_ret_relaxed.words.insert(bad_ret_relaxed.words.begin() + 17, 0x7fffffff);
    Facts bad_ret_mut = sample;
    bad_ret_mut.words[10] = 64;
    bad_ret_mut.words.insert(bad_ret_mut.words.begin() + 17, {1, 0, 99, 0});
    const bool table_refused = bad_body(bad_bt) && bad_body(bad_ob) && bad_body(bad_ob_hint) &&
                               bad_body(bad_ret_fields) && bad_body(bad_ret_relaxed) &&
                               bad_body(bad_ret_mut);
    return refused && body_refused && table_refused &&
           borrow_words(session, sample, &out) == CxfBorrowStatus_checked;
}
} // namespace crux::frontend_cx
