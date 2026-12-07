// P3.6 lowering handoff (docs/architecture/frontend-crux.md): rehydrates Crux's typed tables
// (`CxfTables` from `cxf_tables`) into a C++ `Program` so `lowering::lower()` runs on Crux's
// declarations (eagerly) and Crux-checked bodies (falling back cleanly per-body for any body
// where the Crux body checker still punts).
#include "codegen/cgu.hpp"
#include "codegen/pool.hpp"
#include "crux.hpp"
#include "cxf_abi.h"
#include "frontend_cx/ast_schema.hpp"
#include "frontend_cx/bridge.hpp"
#include "frontend_cx/host.hpp"
#include "layout.hpp"
#include "summary.hpp"
#include "target.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cfloat>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace crux::frontend_cx {
namespace {

constexpr size_t max_body_tree_depth = 4096;
constexpr size_t max_unit_parsed_nodes = 1U << 22;
constexpr size_t max_total_parsed_nodes = 1U << 26;

bool fail_msg(std::string& error, std::string_view msg) {
    error = std::string(msg);
    return false;
}

std::string_view str_at(const CxfTables& t, uint32_t off, uint32_t len) {
    if (len == 0) {
        return {};
    }
    return {reinterpret_cast<const char*>(t.str_bytes) + off, len};
}

bool span_ok(uint64_t off, uint64_t len, uint64_t limit) {
    return off <= limit && len <= limit - off;
}

bool validate_tables(const CxfTables& t, size_t expected_units, std::string& error) {
    if (t.unit_count == 0 || t.unit_count != expected_units) {
        return fail_msg(error, "unit count mismatch");
    }
    if (!t.types_dump || t.types_dump_len == 0 || t.types_dump_len > UINT32_MAX) {
        return fail_msg(error, "missing or invalid types dump");
    }
    if (!t.bodies_dump || t.bodies_dump_len == 0 || t.bodies_dump_len > UINT32_MAX) {
        return fail_msg(error, "missing or invalid bodies dump");
    }
    if (t.str_bytes_len > UINT32_MAX || (t.str_bytes_len != 0 && !t.str_bytes)) {
        return fail_msg(error, "invalid string table");
    }
    if (!t.unit_name_offs || !t.unit_name_lens) {
        return fail_msg(error, "missing unit names");
    }
    for (uint32_t u = 0; u < t.unit_count; ++u) {
        if (!span_ok(t.unit_name_offs[u], t.unit_name_lens[u], t.str_bytes_len)) {
            return fail_msg(error, "unit name out of bounds");
        }
    }
    if (t.type_count > 0) {
        if (!t.type_kinds || !t.type_a || !t.type_b || !t.type_name_offs || !t.type_name_lens ||
            !t.type_flags) {
            return fail_msg(error, "missing type table columns");
        }
        for (uint32_t id = 1; id <= t.type_count; ++id) {
            const uint32_t idx = id - 1;
            const uint8_t kind = t.type_kinds[idx];
            if (kind < 1 || kind > 15) {
                return fail_msg(error, "type kind out of range");
            }
            if (!span_ok(t.type_name_offs[idx], t.type_name_lens[idx], t.str_bytes_len)) {
                return fail_msg(error, "type name out of bounds");
            }
            // Composite kinds 5..12 carry child TypeIds in `a` (and `b` for Result).
            // `conform_key` interns `(k_optional=5, a=0, b=0)` as a lookup sentinel.
            if (kind >= 5 && kind <= 12) {
                const uint32_t a = t.type_a[idx];
                if (kind == 5 && a == 0 && t.type_b[idx] == 0) {
                    continue;
                }
                if (a == 0 || a > t.type_count || a == id) {
                    return fail_msg(error, "composite type operand out of range");
                }
                if (kind == 12) {
                    const uint32_t b = t.type_b[idx];
                    if (b == 0 || b > t.type_count || b == id) {
                        return fail_msg(error, "result error type operand out of range");
                    }
                }
            }
        }
        // Verify type graph is acyclic (3-color iterative DFS).
        std::vector<uint8_t> color(t.type_count + 1, 0);
        std::vector<std::pair<uint32_t, uint8_t>> stack;
        for (uint32_t root = 1; root <= t.type_count; ++root) {
            if (color[root] != 0) {
                continue;
            }
            stack.emplace_back(root, 0);
            while (!stack.empty()) {
                const auto [cur, step] = stack.back();
                stack.pop_back();
                if (step == 0) {
                    if (color[cur] == 2) {
                        continue;
                    }
                    if (color[cur] == 1) {
                        return fail_msg(error, "cyclic type table");
                    }
                    color[cur] = 1;
                    stack.emplace_back(cur, 1);
                    const uint8_t kind = t.type_kinds[cur - 1];
                    if (kind >= 5 && kind <= 12) {
                        const uint32_t a = t.type_a[cur - 1];
                        if (a != 0) {
                            if (color[a] == 1) {
                                return fail_msg(error, "cyclic type table");
                            }
                            if (color[a] == 0) {
                                stack.emplace_back(a, 0);
                            }
                        }
                        if (kind == 12) {
                            const uint32_t b = t.type_b[cur - 1];
                            if (color[b] == 1) {
                                return fail_msg(error, "cyclic type table");
                            }
                            if (color[b] == 0) {
                                stack.emplace_back(b, 0);
                            }
                        }
                    }
                } else {
                    color[cur] = 2;
                }
            }
        }
    }
    if (t.fn_count > 0) {
        if (!t.fn_units || !t.fn_nodes || !t.fn_param_firsts || !t.fn_param_counts ||
            !t.fn_results || !t.fn_nevers || !t.fn_name_offs || !t.fn_name_lens ||
            !t.fn_tparam_firsts || !t.fn_tparam_counts) {
            return fail_msg(error, "missing function table columns");
        }
        if (t.fn_param_type_count > 0 && !t.fn_param_types) {
            return fail_msg(error, "missing function parameter type column");
        }
        if (t.tparam_count > 0 &&
            (!t.tparam_name_offs || !t.tparam_name_lens || !t.tparam_shapes)) {
            return fail_msg(error, "missing function generic parameter columns");
        }
        for (uint32_t k = 0; k < t.fn_count; ++k) {
            if (t.fn_units[k] >= t.unit_count) {
                return fail_msg(error, "function unit index out of bounds");
            }
            if (!span_ok(t.fn_name_offs[k], t.fn_name_lens[k], t.str_bytes_len)) {
                return fail_msg(error, "function name out of bounds");
            }
            if (t.fn_results[k] > t.type_count || t.fn_nevers[k] > 1) {
                return fail_msg(error, "function result type or never flag invalid");
            }
            if (!span_ok(t.fn_tparam_firsts[k], t.fn_tparam_counts[k], t.tparam_count)) {
                return fail_msg(error, "function generic parameter slice out of bounds");
            }
            for (uint32_t tp = 0; tp < t.fn_tparam_counts[k]; ++tp) {
                const uint32_t tidx = t.fn_tparam_firsts[k] + tp;
                if (!span_ok(t.tparam_name_offs[tidx], t.tparam_name_lens[tidx], t.str_bytes_len)) {
                    return fail_msg(error, "generic parameter name out of bounds");
                }
            }
            if (t.fn_param_counts[k] != UINT32_MAX) {
                if (!span_ok(t.fn_param_firsts[k], t.fn_param_counts[k], t.fn_param_type_count)) {
                    return fail_msg(error, "function parameter slice out of bounds");
                }
                for (uint32_t p = 0; p < t.fn_param_counts[k]; ++p) {
                    if (t.fn_param_types[t.fn_param_firsts[k] + p] > t.type_count) {
                        return fail_msg(error, "function parameter type out of range");
                    }
                }
            }
        }
    }
    return true;
}

bool parse_u64(std::string_view text, uint64_t& out) {
    if (text.empty() || text.size() > 20) {
        return false;
    }
    uint64_t value = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || end != text.data() + text.size()) {
        return false;
    }
    out = value;
    return true;
}

bool parse_wide(std::string_view text, Wide& out) {
    if (text.empty()) {
        return false;
    }
    bool neg = false;
    if (text.front() == '-') {
        neg = true;
        text.remove_prefix(1);
    }
    if (text.empty()) {
        return false;
    }
    int base = 10;
    if (text.size() >= 2 && text[0] == '0') {
        if (text[1] == 'x' || text[1] == 'X') {
            base = 16;
            text.remove_prefix(2);
        } else if (text[1] == 'b' || text[1] == 'B') {
            base = 2;
            text.remove_prefix(2);
        } else if (text[1] == 'o' || text[1] == 'O') {
            base = 8;
            text.remove_prefix(2);
        }
    }
    if (text.empty()) {
        return false;
    }
    Wide value = 0;
    bool any_digit = false;
    for (char ch : text) {
        if (ch == '_') {
            continue;
        }
        int digit = -1;
        if (ch >= '0' && ch <= '9') {
            digit = ch - '0';
        } else if (ch >= 'a' && ch <= 'f') {
            digit = ch - 'a' + 10;
        } else if (ch >= 'A' && ch <= 'F') {
            digit = ch - 'A' + 10;
        }
        if (digit < 0 || digit >= base) {
            return false;
        }
        value = value * static_cast<Wide>(base) + static_cast<Wide>(digit);
        any_digit = true;
    }
    if (!any_digit) {
        return false;
    }
    out = neg ? -value : value;
    return true;
}

bool parse_span(std::string_view text, Span& out) {
    const auto dots = text.find("..");
    if (dots == std::string_view::npos) {
        return false;
    }
    uint64_t start = 0, end = 0;
    if (!parse_u64(text.substr(0, dots), start) || !parse_u64(text.substr(dots + 2), end) ||
        start > end) {
        return false;
    }
    out.start = static_cast<size_t>(start);
    out.end = static_cast<size_t>(end);
    return true;
}

// Parses a `quote_text` literal (`"..."` with `\xNN` escapes) at the start of `line`, advancing
// `line` past the closing quote (and optional following space).
bool unquote_text(std::string_view& line, std::string& out) {
    out.clear();
    if (line.empty() || line[0] != '"') {
        return false;
    }
    line.remove_prefix(1);
    while (!line.empty()) {
        const char c = line[0];
        line.remove_prefix(1);
        if (c == '"') {
            if (!line.empty() && line[0] == ' ') {
                line.remove_prefix(1);
            }
            return true;
        }
        if (c == '\\') {
            if (line.size() < 3 || line[0] != 'x') {
                return false;
            }
            auto hex = [](char ch) -> int {
                if (ch >= '0' && ch <= '9') {
                    return ch - '0';
                }
                if (ch >= 'a' && ch <= 'f') {
                    return ch - 'a' + 10;
                }
                return -1;
            };
            const int hi = hex(line[1]), lo = hex(line[2]);
            if (hi < 0 || lo < 0) {
                return false;
            }
            out.push_back(static_cast<char>((hi << 4) | lo));
            line.remove_prefix(3);
        } else {
            out.push_back(c);
        }
    }
    return false;
}

// Zero-copy fast path for `unquote_text`: returns a slice into `line` when no backslash escapes
// appear; falls back to decoding into `scratch` otherwise.
bool unquote_view(std::string_view& line, std::deque<std::string>& scratch, std::string_view& out) {
    if (line.empty() || line[0] != '"') {
        return false;
    }
    const char* data = line.data() + 1;
    const size_t rem = line.size() - 1;
    for (size_t i = 0; i < rem; ++i) {
        const char c = data[i];
        if (c == '\\') {
            std::string& buf = scratch.emplace_back();
            if (!unquote_text(line, buf)) {
                scratch.pop_back();
                return false;
            }
            out = buf;
            return true;
        }
        if (c == '"') {
            out = std::string_view(data, i);
            size_t adv = 1 + i + 1;
            if (adv < line.size() && line[adv] == ' ') {
                ++adv;
            }
            line.remove_prefix(adv);
            return true;
        }
    }
    return false;
}

std::optional<std::string_view> next_word(std::string_view& line) {
    if (line.empty()) {
        return std::nullopt;
    }
    const auto space = line.find(' ');
    if (space == std::string_view::npos) {
        const auto token = line;
        line = {};
        return token;
    }
    const auto token = line.substr(0, space);
    line.remove_prefix(space + 1);
    return token;
}

std::optional<std::string_view> next_line(std::string_view& text) {
    if (text.empty()) {
        return std::nullopt;
    }
    const auto nl = text.find('\n');
    if (nl == std::string_view::npos) {
        const auto line = text;
        text = {};
        return line;
    }
    const auto line = text.substr(0, nl);
    text.remove_prefix(nl + 1);
    return line;
}

struct ParsedField {
    std::string_view name;
    std::string_view type_name;
};

struct ParsedStruct {
    std::string_view name;
    std::string_view type_name;
    bool borrows = false;
    bool linear = false;
    bool poisoned = false;
    bool placeholder = false;
    bool fields_poisoned = false;
    bool has_fields = false;
    std::vector<ParsedField> fields;
};

struct ParsedVariant {
    std::string_view name;
    std::vector<ParsedField> fields;
};

struct ParsedEnum {
    std::string_view name;
    std::string_view type_name;
    bool borrows = false;
    bool linear = false;
    bool poisoned = false;
    bool placeholder = false;
    bool fields_poisoned = false;
    bool has_fields = false;
    std::vector<ParsedVariant> variants;
};

struct ParsedFnDecl {
    std::string_view name;
    std::string_view link_name;
    bool poisoned = false;
    bool placeholder = false;
    bool sig_poisoned = false;
    bool has_sig = false;
    std::vector<ParsedField> params;
    std::string_view result_type;
    bool never = false;
};

struct ParsedStorage {
    std::string_view name;
    bool poisoned = false;
    std::string_view link_name;
    std::string_view type_name;
    bool dllimport = false;
};

struct ParsedTypesUnit {
    std::string_view module_name;
    bool unsupported = false;
    bool tailed = false;
    std::vector<ParsedStruct> structs;
    std::vector<ParsedEnum> enums;
    std::vector<ParsedFnDecl> fns;
    std::vector<ParsedStorage> storages;
};

bool parse_types_dump(std::string_view text, uint32_t expected_units,
                      std::vector<ParsedTypesUnit>& out, std::deque<std::string>& scratch,
                      std::string& error) {
    out.clear();
    const auto h = next_line(text);
    if (!h || *h != "crux-types-3") {
        return fail_msg(error, "bad crux-types-3 header");
    }
    const auto b = next_line(text);
    if (!b || !b->starts_with("budgets ")) {
        return fail_msg(error, "missing budgets line in types dump");
    }
    const auto uline = next_line(text);
    if (!uline || !uline->starts_with("units ")) {
        return fail_msg(error, "missing units line in types dump");
    }
    uint64_t unit_count = 0;
    if (!parse_u64(uline->substr(6), unit_count) || unit_count != expected_units) {
        return fail_msg(error, "types dump unit count mismatch");
    }
    out.resize(expected_units);
    ParsedTypesUnit* cur = nullptr;
    ParsedStruct* cur_field_struct = nullptr;
    ParsedEnum* cur_field_enum = nullptr;
    ParsedFnDecl* cur_sig_fn = nullptr;

    while (auto line_opt = next_line(text)) {
        std::string_view line = *line_opt;
        if (line.empty()) {
            continue;
        }
        if (line.starts_with("unit ")) {
            cur_field_struct = nullptr;
            cur_field_enum = nullptr;
            cur_sig_fn = nullptr;
            line.remove_prefix(5);
            const auto idx_tok = next_word(line);
            uint64_t idx = 0;
            if (!idx_tok || !parse_u64(*idx_tok, idx) || idx >= expected_units) {
                return fail_msg(error, "invalid unit index in types dump");
            }
            cur = &out[static_cast<size_t>(idx)];
            if (!unquote_view(line, scratch, cur->module_name)) {
                return fail_msg(error, "invalid module name in types dump");
            }
            if (line.starts_with("unsupported")) {
                cur->unsupported = true;
            }
            continue;
        }
        if (!cur || cur->unsupported) {
            continue;
        }
        if (line.starts_with("  unsupported-tail ")) {
            cur->tailed = true;
            cur_field_struct = nullptr;
            cur_field_enum = nullptr;
            cur_sig_fn = nullptr;
            continue;
        }
        if (line.starts_with("  struct ")) {
            line.remove_prefix(9);
            ParsedStruct ps;
            if (!unquote_view(line, scratch, ps.name) ||
                !unquote_view(line, scratch, ps.type_name)) {
                return fail_msg(error, "malformed struct line in types dump");
            }
            const auto bor = next_word(line);
            const auto lin = next_word(line);
            const auto pois = next_word(line);
            const auto place = next_word(line);
            if (!bor || !lin || !pois || !place) {
                return fail_msg(error, "malformed struct flags in types dump");
            }
            ps.borrows = (*bor == "1");
            ps.linear = (*lin == "1");
            ps.poisoned = (*pois == "1");
            ps.placeholder = (*place == "1");
            cur->structs.push_back(std::move(ps));
        } else if (line.starts_with("  enum ")) {
            line.remove_prefix(7);
            ParsedEnum pe;
            if (!unquote_view(line, scratch, pe.name) ||
                !unquote_view(line, scratch, pe.type_name)) {
                return fail_msg(error, "malformed enum line in types dump");
            }
            const auto bor = next_word(line);
            const auto lin = next_word(line);
            const auto pois = next_word(line);
            const auto place = next_word(line);
            if (!bor || !lin || !pois || !place) {
                return fail_msg(error, "malformed enum flags in types dump");
            }
            pe.borrows = (*bor == "1");
            pe.linear = (*lin == "1");
            pe.poisoned = (*pois == "1");
            pe.placeholder = (*place == "1");
            cur->enums.push_back(std::move(pe));
        } else if (line.starts_with("  fn ")) {
            line.remove_prefix(5);
            ParsedFnDecl pf;
            if (!unquote_view(line, scratch, pf.name) ||
                !unquote_view(line, scratch, pf.link_name)) {
                return fail_msg(error, "malformed fn line in types dump");
            }
            const auto pois = next_word(line);
            const auto place = next_word(line);
            if (!pois || !place) {
                return fail_msg(error, "malformed fn flags in types dump");
            }
            pf.poisoned = (*pois == "1");
            pf.placeholder = (*place == "1");
            cur->fns.push_back(std::move(pf));
        } else if (line.starts_with("  fields struct ")) {
            cur_field_enum = nullptr;
            cur_sig_fn = nullptr;
            line.remove_prefix(16);
            std::string_view name;
            if (!unquote_view(line, scratch, name)) {
                return fail_msg(error, "malformed fields struct line");
            }
            cur_field_struct = nullptr;
            for (auto& ps : cur->structs) {
                if (!ps.has_fields && ps.name == name) {
                    cur_field_struct = &ps;
                    break;
                }
            }
            if (cur_field_struct) {
                cur_field_struct->has_fields = true;
                cur_field_struct->fields_poisoned = (line == "1");
            }
        } else if (line.starts_with("  fields enum ")) {
            cur_field_struct = nullptr;
            cur_sig_fn = nullptr;
            line.remove_prefix(14);
            std::string_view name;
            if (!unquote_view(line, scratch, name)) {
                return fail_msg(error, "malformed fields enum line");
            }
            cur_field_enum = nullptr;
            for (auto& pe : cur->enums) {
                if (!pe.has_fields && pe.name == name) {
                    cur_field_enum = &pe;
                    break;
                }
            }
            if (cur_field_enum) {
                cur_field_enum->has_fields = true;
                cur_field_enum->fields_poisoned = (line == "1");
            }
        } else if (line.starts_with("    field ") && cur_field_struct) {
            line.remove_prefix(10);
            ParsedField f;
            if (!unquote_view(line, scratch, f.name) || !unquote_view(line, scratch, f.type_name)) {
                return fail_msg(error, "malformed struct field line");
            }
            cur_field_struct->fields.push_back(f);
        } else if (line.starts_with("    variant ") && cur_field_enum) {
            line.remove_prefix(12);
            ParsedVariant v;
            if (!unquote_view(line, scratch, v.name)) {
                return fail_msg(error, "malformed variant line");
            }
            cur_field_enum->variants.push_back(std::move(v));
        } else if (line.starts_with("      field ") && cur_field_enum &&
                   !cur_field_enum->variants.empty()) {
            line.remove_prefix(12);
            ParsedField f;
            if (!unquote_view(line, scratch, f.name) || !unquote_view(line, scratch, f.type_name)) {
                return fail_msg(error, "malformed variant field line");
            }
            cur_field_enum->variants.back().fields.push_back(f);
        } else if (line.starts_with("  sig ")) {
            cur_field_struct = nullptr;
            cur_field_enum = nullptr;
            line.remove_prefix(6);
            std::string_view name;
            if (!unquote_view(line, scratch, name)) {
                return fail_msg(error, "malformed sig line");
            }
            cur_sig_fn = nullptr;
            for (auto& pf : cur->fns) {
                if (!pf.has_sig && pf.name == name) {
                    cur_sig_fn = &pf;
                    break;
                }
            }
            if (cur_sig_fn) {
                cur_sig_fn->has_sig = true;
                cur_sig_fn->sig_poisoned = (line == "1");
            }
        } else if (line.starts_with("    param ") && cur_sig_fn) {
            line.remove_prefix(10);
            ParsedField p;
            if (!unquote_view(line, scratch, p.name) || !unquote_view(line, scratch, p.type_name)) {
                return fail_msg(error, "malformed sig param line");
            }
            cur_sig_fn->params.push_back(p);
        } else if (line.starts_with("    result ") && cur_sig_fn) {
            line.remove_prefix(11);
            if (!unquote_view(line, scratch, cur_sig_fn->result_type)) {
                return fail_msg(error, "malformed sig result line");
            }
            cur_sig_fn->never = (line == "1");
        } else if (line.starts_with("  storage ")) {
            cur_field_struct = nullptr;
            cur_field_enum = nullptr;
            cur_sig_fn = nullptr;
            line.remove_prefix(10);
            ParsedStorage st;
            if (!unquote_view(line, scratch, st.name)) {
                return fail_msg(error, "malformed storage line");
            }
            const auto pois = next_word(line);
            if (!pois) {
                return fail_msg(error, "malformed storage poison flag");
            }
            st.poisoned = (*pois == "1");
            if (!st.poisoned) {
                if (!unquote_view(line, scratch, st.link_name) ||
                    !unquote_view(line, scratch, st.type_name)) {
                    return fail_msg(error, "malformed storage link/type");
                }
                st.dllimport = (line == "1");
            }
            cur->storages.push_back(st);
        } else if (!line.starts_with("    ")) {
            cur_field_struct = nullptr;
            cur_field_enum = nullptr;
            cur_sig_fn = nullptr;
        }
    }
    return true;
}

struct FlatNode {
    bool is_stmt = false;
    uint8_t kind = 0;
    std::string_view text;
    Span span{};
    std::string_view type_name;
    uint32_t first_child = UINT32_MAX;
    uint32_t last_child = UINT32_MAX;
    uint32_t next_sibling = UINT32_MAX;
};

struct ParsedBody {
    enum class Status { Skipped, Failed, Unsupported, Checked } status = Status::Unsupported;
    std::string_view name;
    std::string_view reason;
    std::vector<uint32_t> roots;
};

struct ParsedBodiesUnit {
    bool unsupported = false;
    std::vector<ParsedBody> bodies;
    std::vector<FlatNode> nodes;
    std::deque<std::string> scratch;
};

bool split_bodies_dump_by_unit(std::string_view text, uint32_t expected_units,
                               std::vector<std::string_view>& slices, std::string& error) {
    slices.assign(expected_units, {});
    const auto nl = text.find('\n');
    const std::string_view first_line = nl == std::string_view::npos ? text : text.substr(0, nl);
    if (first_line != "crux-bodies-1") {
        return fail_msg(error, "bad crux-bodies-1 header");
    }
    if (nl == std::string_view::npos) {
        return true;
    }
    size_t pos = nl + 1;
    while (pos < text.size() && text[pos] == '\n') {
        ++pos;
    }
    while (pos < text.size()) {
        if (!text.substr(pos).starts_with("unit ")) {
            return fail_msg(error, "unexpected line before unit in bodies dump");
        }
        size_t next = text.find("\nunit ", pos + 5);
        const size_t end = next == std::string_view::npos ? text.size() : next + 1;
        const std::string_view slice = text.substr(pos, end - pos);
        const size_t line_end = slice.find('\n');
        std::string_view header =
            line_end == std::string_view::npos ? slice : slice.substr(0, line_end);
        header.remove_prefix(5);
        const auto idx_tok = next_word(header);
        uint64_t idx = 0;
        if (!idx_tok || !parse_u64(*idx_tok, idx) || idx >= expected_units) {
            return fail_msg(error, "invalid unit index in bodies dump");
        }
        slices[static_cast<size_t>(idx)] = slice;
        pos = end;
    }
    return true;
}

bool parse_bodies_unit_slice(std::string_view text, uint32_t expected_idx, ParsedBodiesUnit& unit,
                             size_t& unit_nodes, std::string& error) {
    unit_nodes = 0;
    if (text.empty()) {
        return true;
    }
    unit.nodes.reserve(text.size() / 24 + 8);
    ParsedBody* cur_body = nullptr;
    std::vector<std::pair<size_t, uint32_t>> stack;

    while (auto line_opt = next_line(text)) {
        std::string_view line = *line_opt;
        if (line.empty()) {
            continue;
        }
        if (line.starts_with("unit ")) {
            cur_body = nullptr;
            stack.clear();
            line.remove_prefix(5);
            const auto idx_tok = next_word(line);
            uint64_t idx = 0;
            if (!idx_tok || !parse_u64(*idx_tok, idx) || idx != expected_idx) {
                return fail_msg(error, "invalid unit index in bodies dump");
            }
            if (line == "unsupported") {
                unit.unsupported = true;
            } else {
                std::string_view mod;
                if (!unquote_view(line, unit.scratch, mod)) {
                    return fail_msg(error, "malformed unit line in bodies dump");
                }
                if (line == "unsupported") {
                    unit.unsupported = true;
                }
            }
            continue;
        }
        if (unit.unsupported) {
            continue;
        }
        if (line.starts_with("  body ")) {
            stack.clear();
            line.remove_prefix(7);
            ParsedBody body;
            if (!unquote_view(line, unit.scratch, body.name)) {
                return fail_msg(error, "malformed body header");
            }
            if (line == "skipped") {
                body.status = ParsedBody::Status::Skipped;
            } else if (line == "failed") {
                body.status = ParsedBody::Status::Failed;
            } else if (line.starts_with("unsupported ")) {
                body.status = ParsedBody::Status::Unsupported;
                body.reason = line.substr(12);
            } else if (line == "unsupported") {
                body.status = ParsedBody::Status::Unsupported;
            } else if (line.empty()) {
                body.status = ParsedBody::Status::Checked;
            } else {
                return fail_msg(error, "unknown body verdict in bodies dump");
            }
            unit.bodies.push_back(std::move(body));
            cur_body = &unit.bodies.back();
            continue;
        }
        if (!cur_body) {
            continue;
        }
        if (line.starts_with("  diag ") || line == "  rest") {
            continue;
        }
        if (cur_body->status != ParsedBody::Status::Checked) {
            continue;
        }
        size_t spaces = 0;
        while (spaces < line.size() && line[spaces] == ' ') {
            ++spaces;
        }
        if ((spaces % 2) != 0 || spaces < 4) {
            return fail_msg(error, "bad indentation in bodies dump");
        }
        const size_t depth = spaces / 2;
        if (depth > max_body_tree_depth || ++unit_nodes > max_unit_parsed_nodes) {
            return fail_msg(error, "body tree exceeds depth or node bound");
        }
        line.remove_prefix(spaces);
        FlatNode node;
        if (line.starts_with("s ")) {
            node.is_stmt = true;
            line.remove_prefix(2);
            const auto kind_tok = next_word(line);
            uint64_t kv = 0;
            if (!kind_tok || !parse_u64(*kind_tok, kv) || kv > 14) {
                return fail_msg(error, "invalid statement kind in bodies dump");
            }
            node.kind = static_cast<uint8_t>(kv);
            if (!unquote_view(line, unit.scratch, node.text) ||
                !unquote_view(line, unit.scratch, node.type_name)) {
                return fail_msg(error, "malformed statement node in bodies dump");
            }
        } else if (line.starts_with("e ")) {
            node.is_stmt = false;
            line.remove_prefix(2);
            const auto kind_tok = next_word(line);
            uint64_t kv = 0;
            if (!kind_tok || !parse_u64(*kind_tok, kv) || kv > 30) {
                return fail_msg(error, "invalid expression kind in bodies dump");
            }
            node.kind = static_cast<uint8_t>(kv);
            if (!unquote_view(line, unit.scratch, node.text)) {
                return fail_msg(error, "malformed expression text in bodies dump");
            }
            const auto span_tok = next_word(line);
            if (!span_tok || !parse_span(*span_tok, node.span) ||
                !unquote_view(line, unit.scratch, node.type_name)) {
                return fail_msg(error, "malformed expression span/type in bodies dump");
            }
        } else {
            return fail_msg(error, "unexpected line in bodies dump");
        }
        while (!stack.empty() && stack.back().first >= depth) {
            stack.pop_back();
        }
        const uint32_t node_idx = static_cast<uint32_t>(unit.nodes.size());
        unit.nodes.push_back(node);
        if (stack.empty()) {
            cur_body->roots.push_back(node_idx);
        } else {
            FlatNode& parent = unit.nodes[stack.back().second];
            if (parent.first_child == UINT32_MAX) {
                parent.first_child = node_idx;
            } else {
                unit.nodes[parent.last_child].next_sibling = node_idx;
            }
            parent.last_child = node_idx;
        }
        stack.emplace_back(depth, node_idx);
    }
    return true;
}

bool parse_bodies_dump(std::string_view text, uint32_t expected_units,
                       std::vector<ParsedBodiesUnit>& out, std::string& error) {
    out.clear();
    out.resize(expected_units);
    std::vector<std::string_view> slices;
    if (!split_bodies_dump_by_unit(text, expected_units, slices, error)) {
        return false;
    }
    std::vector<size_t> node_counts(expected_units, 0);
    std::vector<std::string> errors(expected_units);
    std::atomic<bool> ok{true};
    const size_t workers = expected_units >= 4 ? frontend_workers(expected_units) : 1;
    run_frontend_pool(workers, expected_units, [&](size_t u) {
        if (!parse_bodies_unit_slice(slices[u], static_cast<uint32_t>(u), out[u], node_counts[u],
                                     errors[u])) {
            ok.store(false, std::memory_order_relaxed);
        }
        return true;
    });
    if (!ok.load(std::memory_order_relaxed)) {
        for (const auto& msg : errors) {
            if (!msg.empty()) {
                error = msg;
                break;
            }
        }
        return false;
    }
    size_t total_nodes = 0;
    for (size_t c : node_counts) {
        total_nodes += c;
        if (total_nodes > max_total_parsed_nodes) {
            return fail_msg(error, "body tree exceeds depth or node bound");
        }
    }
    return true;
}

// Rehydrates `TypeId`s and type-name strings from Crux's `types::Table` and `Program` nominals.
class TypeRehydrator {
  public:
    TypeRehydrator(Program& program, const CxfTables& tables)
        : program(program), tables(tables), by_id(tables.type_count + 1) {
        if (program.structures) {
            for (const auto& [k, s] : *program.structures) {
                if (s) {
                    by_name.try_emplace(k, s->type);
                }
            }
        }
        if (program.enumerations) {
            for (const auto& [k, e] : *program.enumerations) {
                if (e) {
                    by_name.try_emplace(k, e->type);
                }
            }
        }
        for (const auto& uptr : program.units) {
            for (const auto& iface : uptr->module.interfaces) {
                Type itype;
                itype.form = Type::Interface;
                itype.name = TypeName(uptr->module.name + "." + iface.name);
                by_name.try_emplace(itype.name.str(), std::move(itype));
            }
        }
        for (uint32_t id = 1; id <= tables.type_count; ++id) {
            if (id_mentions_param(id)) {
                continue;
            }
            const Type t = rehydrate_id(id, nullptr);
            const auto name =
                str_at(tables, tables.type_name_offs[id - 1], tables.type_name_lens[id - 1]);
            if (!name.empty()) {
                by_name.try_emplace(std::string(name), t);
            }
        }
    }

    // Worker constructor sharing `parent`'s immutable tables for lock-free per-unit rehydration.
    TypeRehydrator(const TypeRehydrator& parent_cache, Program& program)
        : program(program), tables(parent_cache.tables), parent(&parent_cache), defer_tuples(true) {
    }

    const Structure* find_structure(std::string_view name) const {
        if (const auto found = deferred_structures.find(name); found != deferred_structures.end()) {
            return found->second;
        }
        if (program.structures) {
            if (const auto found = program.structures->find(name);
                found != program.structures->end()) {
                return found->second;
            }
        }
        return nullptr;
    }

    std::vector<std::unique_ptr<Structure>> take_pending_tuples() {
        return std::move(pending_tuples);
    }

    std::vector<std::unique_ptr<Enumeration>> take_pending_results() {
        return std::move(pending_results);
    }

    Type from_id(uint32_t id, const std::vector<GenericParam>* generics = nullptr) {
        if (id == 0 || id > tables.type_count) {
            return Type{};
        }
        return rehydrate_id(id, generics);
    }

    Type from_name(std::string_view name, const std::vector<GenericParam>* generics = nullptr,
                   size_t depth = 0) {
        if (name.empty() || name == "void") {
            return canonical_type("void");
        }
        if (program.target) {
            if (const char* scalar = c_scalar_type(*program.target, name)) {
                return canonical_type(scalar);
            }
        }
        if (generics) {
            if (auto resolved = resolve_generic_param(name, *generics, false)) {
                return *resolved;
            }
        }
        if (!generics) {
            if (parent) {
                if (const auto found = parent->by_name.find(name); found != parent->by_name.end()) {
                    return found->second;
                }
            }
            if (const auto found = by_name.find(name); found != by_name.end()) {
                return found->second;
            }
        }
        Type result = from_name_uncached(name, generics, depth);
        if (!generics && depth == 0) {
            by_name.try_emplace(std::string(name), result);
        }
        return result;
    }

    Type from_name_uncached(std::string_view name, const std::vector<GenericParam>* generics,
                            size_t depth) {
        if (depth > 256) {
            return Type(TypeName(std::string(name)));
        }
        name = unwrap_single_parens(name);
        if (name.empty() || name == "void") {
            return canonical_type("void");
        }
        if (program.target) {
            if (const char* scalar = c_scalar_type(*program.target, name)) {
                return canonical_type(scalar);
            }
        }
        if (generics) {
            if (auto resolved = resolve_generic_param(name, *generics, false)) {
                return *resolved;
            }
        }
        if (name.starts_with("Slice<") && matching_angle_at_end(name, 5)) {
            const auto inner = trim_ws(name.substr(6, name.size() - 7));
            return Type::compose(Type::SharedReference,
                                 Type::array(from_name(inner, generics, depth + 1), Type::unsized));
        }
        if (name.starts_with("SliceMut<") && matching_angle_at_end(name, 8)) {
            const auto inner = trim_ws(name.substr(9, name.size() - 10));
            return Type::compose(Type::MutableReference,
                                 Type::array(from_name(inner, generics, depth + 1), Type::unsized));
        }
        if (name.starts_with("Result<") && matching_angle_at_end(name, 6)) {
            const auto inner = name.substr(7, name.size() - 8);
            const auto comma = split_top_level_comma(inner);
            if (comma != std::string_view::npos) {
                auto val = from_name(trim_ws(inner.substr(0, comma)), generics, depth + 1);
                auto err = from_name(trim_ws(inner.substr(comma + 1)), generics, depth + 1);
                Type res = Type::result(std::move(val), std::move(err));
                if (!type_has_parameter(res)) {
                    ensure_result_enumeration(res);
                }
                return res;
            }
        }
        if (name.starts_with("Simd<") && matching_angle_at_end(name, 4)) {
            const auto inner = name.substr(5, name.size() - 6);
            const auto comma = split_top_level_comma(inner);
            uint64_t lanes = 0;
            if (comma != std::string_view::npos &&
                parse_u64(trim_ws(inner.substr(comma + 1)), lanes)) {
                return Type::simd_of(
                    from_name(trim_ws(inner.substr(0, comma)), generics, depth + 1), lanes);
            }
        }
        if (name.starts_with("fn(") || name.starts_with("extern ")) {
            if (auto parsed = parse_fn_pointer(name, generics, depth + 1)) {
                return *parsed;
            }
        }
        if (name.starts_with("Fn(") || name.starts_with("FnMut(") || name.starts_with("FnOnce(")) {
            if (auto parsed = parse_fn_interface(name, generics, depth + 1)) {
                return *parsed;
            }
        }
        if (name.ends_with('?')) {
            return Type::compose(Type::Optional,
                                 from_name(unwrap_single_parens(name.substr(0, name.size() - 1)),
                                           generics, depth + 1));
        }
        if (name.ends_with('*')) {
            if (name.starts_with("const ")) {
                const auto body = name.substr(6, name.size() - 7);
                const bool wrapped = body.size() >= 2 && body.front() == '(' &&
                                     find_close_paren(body, 0) == body.size() - 1;
                if (wrapped || !body.ends_with('*')) {
                    return Type::compose(Type::ConstPointer, from_name(unwrap_single_parens(body),
                                                                       generics, depth + 1));
                }
            }
            return Type::compose(Type::Pointer,
                                 from_name(unwrap_single_parens(name.substr(0, name.size() - 1)),
                                           generics, depth + 1));
        }
        if (name.ends_with("[]")) {
            return Type::array(from_name(unwrap_single_parens(name.substr(0, name.size() - 2)),
                                         generics, depth + 1),
                               Type::unsized);
        }
        if (name.ends_with(']') && name.rfind('[') != std::string_view::npos) {
            const auto lbrack = find_matching_open(name, '[', ']');
            if (lbrack != std::string_view::npos) {
                const auto len_str = name.substr(lbrack + 1, name.size() - lbrack - 2);
                uint64_t len = 0;
                if (parse_u64(len_str, len)) {
                    return Type::array(from_name(unwrap_single_parens(name.substr(0, lbrack)),
                                                 generics, depth + 1),
                                       len);
                }
                if (!len_str.empty()) {
                    Type arr = Type::array(from_name(unwrap_single_parens(name.substr(0, lbrack)),
                                                     generics, depth + 1),
                                           0);
                    arr.length_text = std::string(len_str);
                    arr.name = TypeName(std::string(name));
                    return arr;
                }
            }
        }
        // Prefix `&mut`, `&`, `own` must run AFTER suffix `?`/`*`/`[]`/`[N]` because
        // Type::make_composite prints Optional(&T) as "&(T)?" (ends with '?') rather than
        // "(&(T))?".
        if (name.starts_with("&mut ")) {
            return Type::compose(
                Type::MutableReference,
                from_name(unwrap_single_parens(name.substr(5)), generics, depth + 1));
        }
        if (name.starts_with('&')) {
            return Type::compose(
                Type::SharedReference,
                from_name(unwrap_single_parens(name.substr(1)), generics, depth + 1));
        }
        if (name.starts_with("own ")) {
            return Type::compose(
                Type::Owner, from_name(unwrap_single_parens(name.substr(4)), generics, depth + 1));
        }
        if (program.structures) {
            if (const auto found = program.structures->find(name);
                found != program.structures->end() && found->second) {
                return found->second->type;
            }
        }
        if (program.enumerations) {
            if (const auto found = program.enumerations->find(name);
                found != program.enumerations->end() && found->second) {
                return found->second->type;
            }
        }
        if (name.size() >= 2 && name.front() == '(' &&
            find_close_paren(name, 0) == name.size() - 1) {
            const auto inner = name.substr(1, name.size() - 2);
            if (split_top_level_comma(inner) != std::string_view::npos) {
                bool variadic = false;
                auto elems = parse_type_list(inner, generics, depth + 1, variadic);
                if (elems.size() >= 2) {
                    if (!std::ranges::any_of(elems, type_has_parameter)) {
                        return ensure_tuple_structure(std::move(elems));
                    }
                    return Type::tuple(std::move(elems));
                }
            }
        }
        if (parent) {
            if (const auto found = parent->by_name.find(name); found != parent->by_name.end()) {
                return found->second;
            }
        }
        if (const auto found = by_name.find(name); found != by_name.end()) {
            return found->second;
        }
        return canonical_type(TypeName(std::string(name)));
    }

  private:
    Program& program;
    const CxfTables& tables;
    const TypeRehydrator* parent = nullptr;
    bool defer_tuples = false;
    std::vector<std::optional<Type>> by_id;
    StringUnorderedMap<Type> by_name;
    StringUnorderedMap<const Structure*> deferred_structures;
    std::vector<std::unique_ptr<Structure>> pending_tuples;
    StringUnorderedMap<const Enumeration*> deferred_results;
    std::vector<std::unique_ptr<Enumeration>> pending_results;

    void ensure_result_enumeration(const Type& result_type) {
        const std::string& name = result_type.name.str();
        if (parent) {
            if (parent->deferred_results.find(name) != parent->deferred_results.end()) {
                return;
            }
        }
        if (deferred_results.find(name) != deferred_results.end()) {
            return;
        }
        if (program.enumerations &&
            program.enumerations->find(name) != program.enumerations->end()) {
            return;
        }
        auto shape = std::make_unique<Enumeration>();
        shape->name = result_type.name;
        shape->type = result_type;
        shape->public_symbol = true;
        Variant ok_var{"ok", Span{}, {}}, err_var{"err", Span{}, {}};
        if (result_type.element && result_type.element->name != "void") {
            ok_var.fields.push_back({"payload", *result_type.element, Span{}, true});
        }
        if (result_type.error) {
            err_var.fields.push_back({"payload", *result_type.error, Span{}, true});
        }
        shape->variants.push_back(std::move(ok_var));
        shape->variants.push_back(std::move(err_var));
        if (defer_tuples) {
            deferred_results.try_emplace(name, shape.get());
            pending_results.push_back(std::move(shape));
        } else {
            if (!program.enumerations) {
                program.enumerations = std::make_unique<StringUnorderedMap<Enumeration*>>();
            }
            (*program.enumerations)[name] = shape.get();
            program.result_shapes.push_back(std::move(shape));
        }
    }

    static bool type_has_parameter(const Type& t) {
        if (t.form == Type::Parameter) {
            return true;
        }
        if (t.element && type_has_parameter(*t.element)) {
            return true;
        }
        if (t.error && type_has_parameter(*t.error)) {
            return true;
        }
        if (t.params) {
            for (const auto& p : *t.params) {
                if (type_has_parameter(p)) {
                    return true;
                }
            }
        }
        return false;
    }

    static bool is_plain_ident(std::string_view s) {
        if (s.empty()) {
            return false;
        }
        for (char c : s) {
            const unsigned char uc = static_cast<unsigned char>(c);
            if (!std::isalnum(uc) && c != '_') {
                return false;
            }
        }
        return true;
    }

    static Type param_type_of(const GenericParam& gp, bool borrows_hint) {
        const bool copies = gp.copy_bound || gp.plain_bound;
        const bool borrows = gp.ref || borrows_hint;
        if (gp.type.form == Type::Parameter && gp.type.traits &&
            (!copies || gp.type.traits->copyable) && (!borrows || gp.type.traits->borrows)) {
            return gp.type;
        }
        Type t = gp.type.form == Type::Parameter ? gp.type : Type{};
        t.form = Type::Parameter;
        t.name = TypeName(gp.name);
        t.traits = gp.type.traits ? std::make_shared<TypeTraits>(*gp.type.traits)
                                  : std::make_shared<TypeTraits>();
        t.traits->copyable = t.traits->copyable || copies;
        t.traits->borrows = t.traits->borrows || borrows;
        return t;
    }

    std::optional<Type> resolve_generic_param(std::string_view name,
                                              const std::vector<GenericParam>& generics,
                                              bool borrows_hint) const {
        for (const auto& gp : generics) {
            if (!gp.const_type && gp.name == name) {
                return param_type_of(gp, borrows_hint);
            }
        }
        if (const auto dot = name.find('.'); dot != std::string_view::npos) {
            const auto head = name.substr(0, dot);
            const auto member = name.substr(dot + 1);
            if (is_plain_ident(member)) {
                for (const auto& gp : generics) {
                    if (gp.const_type || gp.name != head) {
                        continue;
                    }
                    for (const auto& proj : gp.projections) {
                        if (proj.name == name || proj.name == member) {
                            return param_type_of(proj, borrows_hint);
                        }
                    }
                    for (const auto& [owner, iface] : gp.interfaces) {
                        (void)owner;
                        if (!iface) {
                            continue;
                        }
                        for (const auto& assoc : iface->types) {
                            if (assoc.name == member) {
                                Type t{std::string(name)};
                                t.form = Type::Parameter;
                                const bool copies =
                                    !assoc.bound.empty() &&
                                    std::ranges::any_of(
                                        assoc.bound.front().bounds,
                                        [](const auto& b) { return b == "Copy" || b == "Plain"; });
                                const bool borrows = assoc.ref || borrows_hint;
                                if (borrows || copies) {
                                    t.traits = std::make_shared<TypeTraits>();
                                    t.traits->copyable = copies;
                                    t.traits->borrows = borrows;
                                    t.traits->mutable_borrows = borrows && !copies;
                                }
                                return t;
                            }
                        }
                    }
                    Type t{std::string(name)};
                    t.form = Type::Parameter;
                    if (borrows_hint) {
                        t.traits = std::make_shared<TypeTraits>();
                        t.traits->borrows = true;
                        t.traits->mutable_borrows = true;
                    }
                    return t;
                }
            }
        }
        return std::nullopt;
    }

    Type ensure_tuple_structure(std::vector<Type> elements) {
        std::string name = "(";
        for (size_t i = 0; i < elements.size(); ++i) {
            if (i != 0) {
                name += ", ";
            }
            name += elements[i].name.str();
        }
        name += ')';
        if (parent) {
            if (const auto found = parent->by_name.find(name); found != parent->by_name.end()) {
                return found->second;
            }
        }
        if (const auto found = by_name.find(name); found != by_name.end()) {
            return found->second;
        }
        if (program.structures) {
            if (const auto found = program.structures->find(name);
                found != program.structures->end() && found->second) {
                return found->second->type;
            }
        }
        auto made = std::make_unique<Structure>();
        auto& instance = *made;
        instance.name = name;
        instance.tuple = true;
        instance.fields.reserve(elements.size());
        bool borrows = false;
        bool copyable = true;
        bool cleanup = false;
        bool linear = false;
        bool interior = false;
        for (size_t i = 0; i < elements.size(); ++i) {
            borrows = borrows || elements[i].contains_borrow();
            copyable = copyable && elements[i].copyable();
            cleanup = cleanup || elements[i].needs_cleanup();
            linear = linear || elements[i].contains_linear();
            interior = interior || elements[i].contains_interior_mut();
            instance.fields.push_back(Field{std::to_string(i), elements[i], Span{}, true});
        }
        instance.type = Type{TypeName(name)};
        instance.type.params = std::make_shared<const std::vector<Type>>(std::move(elements));
        instance.type.traits = std::make_shared<TypeTraits>();
        instance.type.traits->borrows = borrows;
        instance.type.traits->copyable = copyable;
        instance.type.traits->cleanup = cleanup;
        instance.type.traits->linear = linear;
        instance.type.traits->interior = interior;
        const Type result = instance.type;
        by_name.try_emplace(name, result);
        if (defer_tuples) {
            deferred_structures.try_emplace(name, &instance);
            pending_tuples.push_back(std::move(made));
        } else {
            if (!program.structures) {
                program.structures = std::make_unique<StringUnorderedMap<Structure*>>();
            }
            (*program.structures)[name] = &instance;
            program.tuple_structures.push_back(std::move(made));
        }
        return result;
    }

    bool id_mentions_param(uint32_t id) const {
        if (id == 0 || id > tables.type_count) {
            return false;
        }
        const uint32_t idx = id - 1;
        if ((tables.type_flags[idx] & 16) != 0) {
            return true;
        }
        const uint8_t kind = tables.type_kinds[idx];
        if (kind == 3) {
            return true;
        }
        if (kind >= 5 && kind <= 12) {
            if (id_mentions_param(tables.type_a[idx])) {
                return true;
            }
            if (kind == 12 && id_mentions_param(tables.type_b[idx])) {
                return true;
            }
        }
        if (kind == 1 || kind == 2 || kind == 13 || kind == 14) {
            const auto name =
                str_at(tables, tables.type_name_offs[idx], tables.type_name_lens[idx]);
            // Generic instances/tuples/fn pointers/dyn fns can contain parameter names; skip global
            // caching if `<` or `(` is present so per-function generic bounds apply cleanly.
            if (name.find('<') != std::string_view::npos ||
                name.find('(') != std::string_view::npos) {
                return true;
            }
        }
        return false;
    }

    static std::string_view trim_ws(std::string_view s) {
        while (!s.empty() && s.front() == ' ') {
            s.remove_prefix(1);
        }
        while (!s.empty() && s.back() == ' ') {
            s.remove_suffix(1);
        }
        return s;
    }

    static std::string_view unwrap_single_parens(std::string_view s) {
        while (s.size() >= 2 && s.front() == '(' && find_close_paren(s, 0) == s.size() - 1) {
            const auto inner = s.substr(1, s.size() - 2);
            if (split_top_level_comma(inner) != std::string_view::npos) {
                break; // Tuple `(A, B, ...)`, do not unwrap.
            }
            s = inner;
        }
        return s;
    }

    static bool matching_angle_at_end(std::string_view s, size_t open_idx) {
        if (open_idx >= s.size() || s[open_idx] != '<' || s.back() != '>') {
            return false;
        }
        int angle = 0, paren = 0, brack = 0;
        for (size_t i = open_idx; i < s.size(); ++i) {
            switch (s[i]) {
            case '<':
                ++angle;
                break;
            case '>':
                --angle;
                if (angle == 0 && paren == 0 && brack == 0) {
                    return i == s.size() - 1;
                }
                break;
            case '(':
                ++paren;
                break;
            case ')':
                if (paren > 0) {
                    --paren;
                }
                break;
            case '[':
                ++brack;
                break;
            case ']':
                if (brack > 0) {
                    --brack;
                }
                break;
            default:
                break;
            }
        }
        return false;
    }

    static size_t find_matching_open(std::string_view s, char open, char close) {
        int depth = 0;
        for (size_t i = s.size(); i > 0; --i) {
            const char c = s[i - 1];
            if (c == close) {
                ++depth;
            } else if (c == open) {
                --depth;
                if (depth == 0) {
                    return i - 1;
                }
            }
        }
        return std::string_view::npos;
    }

    static size_t split_top_level_comma(std::string_view s) {
        int angle = 0, paren = 0, brack = 0;
        for (size_t i = 0; i < s.size(); ++i) {
            switch (s[i]) {
            case '<':
                ++angle;
                break;
            case '>':
                if (angle > 0) {
                    --angle;
                }
                break;
            case '(':
                ++paren;
                break;
            case ')':
                if (paren > 0) {
                    --paren;
                }
                break;
            case '[':
                ++brack;
                break;
            case ']':
                if (brack > 0) {
                    --brack;
                }
                break;
            case ',':
                if (angle == 0 && paren == 0 && brack == 0) {
                    return i;
                }
                break;
            default:
                break;
            }
        }
        return std::string_view::npos;
    }

    static size_t find_close_paren(std::string_view s, size_t open_idx) {
        int depth = 0;
        for (size_t i = open_idx; i < s.size(); ++i) {
            if (s[i] == '(') {
                ++depth;
            } else if (s[i] == ')') {
                --depth;
                if (depth == 0) {
                    return i;
                }
            }
        }
        return std::string_view::npos;
    }

    std::vector<Type> parse_type_list(std::string_view list,
                                      const std::vector<GenericParam>* generics, size_t depth,
                                      bool& variadic) {
        variadic = false;
        std::vector<Type> out;
        list = trim_ws(list);
        while (!list.empty()) {
            const auto comma = split_top_level_comma(list);
            const auto item =
                trim_ws(comma == std::string_view::npos ? list : list.substr(0, comma));
            if (item == "...") {
                variadic = true;
            } else if (!item.empty()) {
                out.push_back(from_name(item, generics, depth + 1));
            }
            if (comma == std::string_view::npos) {
                break;
            }
            list = trim_ws(list.substr(comma + 1));
        }
        return out;
    }

    std::optional<Type> parse_fn_pointer(std::string_view name,
                                         const std::vector<GenericParam>* generics, size_t depth) {
        bool c_abi = false;
        Abi abi = Abi::C;
        std::string_view rest = name;
        if (rest.starts_with("extern ")) {
            c_abi = true;
            rest.remove_prefix(7);
            const auto sp = rest.find(' ');
            if (sp == std::string_view::npos) {
                return std::nullopt;
            }
            const auto abi_str = rest.substr(0, sp);
            if (abi_str == "win64") {
                abi = Abi::Win64;
            } else if (abi_str == "sysv64") {
                abi = Abi::SysV64;
            } else if (abi_str == "efiapi") {
                abi = Abi::EfiApi;
            } else if (abi_str == "vectorcall") {
                abi = Abi::VectorCall;
            }
            rest.remove_prefix(sp + 1);
        }
        if (!rest.starts_with("fn(")) {
            return std::nullopt;
        }
        const auto close = find_close_paren(rest, 2);
        if (close == std::string_view::npos) {
            return std::nullopt;
        }
        bool variadic = false;
        auto params = parse_type_list(rest.substr(3, close - 3), generics, depth, variadic);
        Type result = canonical_type("void");
        if (close + 1 < rest.size() && rest[close + 1] == ':') {
            result = from_name(trim_ws(rest.substr(close + 2)), generics, depth + 1);
        }
        return Type::function_pointer(std::move(params), std::move(result), c_abi, variadic, abi);
    }

    std::optional<Type> parse_fn_interface(std::string_view name,
                                           const std::vector<GenericParam>* generics,
                                           size_t depth) {
        const auto open = name.find('(');
        if (open == std::string_view::npos) {
            return std::nullopt;
        }
        const auto close = find_close_paren(name, open);
        if (close == std::string_view::npos) {
            return std::nullopt;
        }
        bool variadic = false;
        auto params =
            parse_type_list(name.substr(open + 1, close - open - 1), generics, depth, variadic);
        Type result = canonical_type("void");
        if (close + 1 < name.size() && name[close + 1] == ':') {
            result = from_name(trim_ws(name.substr(close + 2)), generics, depth + 1);
        }
        return Type::fn_interface_type(std::string(name.substr(0, open)), std::move(params),
                                       std::move(result));
    }

    Type rehydrate_id(uint32_t id, const std::vector<GenericParam>* generics) {
        if (id == 0 || id > tables.type_count) {
            return Type{};
        }
        const bool cacheable = !generics && !id_mentions_param(id);
        if (cacheable) {
            if (parent && id < parent->by_id.size() && parent->by_id[id]) {
                return *parent->by_id[id];
            }
            if (id < by_id.size() && by_id[id]) {
                return *by_id[id];
            }
        }
        const uint32_t idx = id - 1;
        const uint8_t kind = tables.type_kinds[idx];
        const uint32_t a = tables.type_a[idx];
        const uint32_t b = tables.type_b[idx];
        const auto full_name =
            str_at(tables, tables.type_name_offs[idx], tables.type_name_lens[idx]);

        Type result;
        switch (kind) {
        case 1: // k_struct
        case 2: // k_enum
            if (kind == 1 && program.structures) {
                if (const auto found = program.structures->find(full_name);
                    found != program.structures->end() && found->second) {
                    result = found->second->type;
                    break;
                }
            }
            if (kind == 2 && program.enumerations) {
                if (const auto found = program.enumerations->find(full_name);
                    found != program.enumerations->end() && found->second) {
                    result = found->second->type;
                    break;
                }
            }
            result = from_name(full_name, generics, 0);
            break;
        case 3: // k_param
            if (generics) {
                if (auto resolved = resolve_generic_param(full_name, *generics, b != 0)) {
                    return *resolved;
                }
            }
            result.form = Type::Parameter;
            result.name = TypeName(std::string(full_name));
            if (b != 0) {
                result.traits = std::make_shared<TypeTraits>();
                result.traits->borrows = true;
            }
            break;
        case 4: // k_scalar
            if (full_name.starts_with("Simd<")) {
                result = from_name(full_name, generics, 0);
            } else if (program.target) {
                if (const char* scalar = c_scalar_type(*program.target, full_name)) {
                    result = canonical_type(scalar);
                } else {
                    result = canonical_type(TypeName(std::string(full_name)));
                }
            } else {
                result = canonical_type(TypeName(std::string(full_name)));
            }
            break;
        case 5:
            result = Type::compose(Type::Optional, rehydrate_id(a, generics));
            break;
        case 6:
            result = Type::compose(Type::SharedReference, rehydrate_id(a, generics));
            break;
        case 7:
            result = Type::compose(Type::MutableReference, rehydrate_id(a, generics));
            break;
        case 8:
            result = Type::compose(Type::Owner, rehydrate_id(a, generics));
            break;
        case 9:
            result = Type::compose(Type::Pointer, rehydrate_id(a, generics));
            break;
        case 10:
            result = Type::compose(Type::ConstPointer, rehydrate_id(a, generics));
            break;
        case 11:
            if (b != UINT32_MAX && b >= 0x80000000U) {
                result = Type::array(rehydrate_id(a, generics), 0);
                if (const auto lbrack = find_matching_open(full_name, '[', ']');
                    lbrack != std::string_view::npos && full_name.ends_with(']')) {
                    result.length_text =
                        std::string(full_name.substr(lbrack + 1, full_name.size() - lbrack - 2));
                }
                result.name = TypeName(std::string(full_name));
            } else {
                result = Type::array(rehydrate_id(a, generics),
                                     b == UINT32_MAX ? Type::unsized : uint64_t{b});
            }
            break;
        case 12:
            result = Type::result(rehydrate_id(a, generics), rehydrate_id(b, generics));
            if (!type_has_parameter(result)) {
                ensure_result_enumeration(result);
            }
            break;
        case 13: // k_fn
            if (auto parsed = parse_fn_pointer(full_name, generics, 0)) {
                result = *parsed;
            } else {
                result = Type(TypeName(std::string(full_name)));
            }
            break;
        case 14: // k_dyn
            if (full_name.starts_with("Fn(") || full_name.starts_with("FnMut(") ||
                full_name.starts_with("FnOnce(")) {
                if (auto parsed = parse_fn_interface(full_name, generics, 0)) {
                    result = *parsed;
                    break;
                }
            }
            result.form = Type::Interface;
            result.name = TypeName(std::string(full_name));
            break;
        default:
            result = Type(TypeName(std::string(full_name)));
            break;
        }
        if (cacheable && !by_id.empty()) {
            by_id[id] = result;
        }
        return result;
    }
};

Type preserve_type_metadata(const Type& existing, Type rehydrated) {
    if (existing.form == Type::Parameter && rehydrated.form == Type::Named &&
        existing.name == rehydrated.name) {
        return existing;
    }
    if (existing.form == Type::Parameter && rehydrated.form == Type::Parameter &&
        existing.name == rehydrated.name && existing.traits) {
        if (!rehydrated.traits) {
            rehydrated.traits = existing.traits;
        } else {
            auto merged = std::make_shared<TypeTraits>(*rehydrated.traits);
            merged->copyable = merged->copyable || existing.traits->copyable;
            merged->borrows = merged->borrows || existing.traits->borrows;
            merged->mutable_borrows = merged->mutable_borrows || existing.traits->mutable_borrows;
            rehydrated.traits = std::move(merged);
        }
    }
    if (existing.form == rehydrated.form) {
        if (existing.element && rehydrated.element) {
            rehydrated.element = std::make_shared<const Type>(
                preserve_type_metadata(*existing.element, *rehydrated.element));
        }
        if (existing.error && rehydrated.error) {
            rehydrated.error = std::make_shared<const Type>(
                preserve_type_metadata(*existing.error, *rehydrated.error));
        }
        if (existing.form == Type::Array && existing.length_expr && !rehydrated.length_expr &&
            !rehydrated.length_text.empty()) {
            rehydrated.length_expr = existing.length_expr;
        }
        if (existing.params && rehydrated.params &&
            existing.params->size() == rehydrated.params->size()) {
            std::vector<Type> params;
            params.reserve(rehydrated.params->size());
            for (size_t i = 0; i < rehydrated.params->size(); ++i) {
                params.push_back(
                    preserve_type_metadata((*existing.params)[i], (*rehydrated.params)[i]));
            }
            rehydrated.params = std::make_shared<const std::vector<Type>>(std::move(params));
        }
    }
    if (existing.name == rehydrated.name) {
        if (rehydrated.spelling.empty() && !existing.spelling.empty()) {
            rehydrated.spelling = existing.spelling;
        }
        rehydrated.self_spelled = rehydrated.self_spelled || existing.self_spelled;
        if (rehydrated.length_text.empty() && !existing.length_text.empty()) {
            rehydrated.length_text = existing.length_text;
        }
        if (!rehydrated.length_expr && existing.length_expr) {
            rehydrated.length_expr = existing.length_expr;
        }
        if (!rehydrated.args && existing.args) {
            rehydrated.args = existing.args;
        }
    }
    return rehydrated;
}

// Rehydrates `Stmt` / `Expr` types in lockstep when the C++ body tree matches Crux's checked
// tree; returns false if any structural shape differs (triggering fresh tree construction).
bool overlay_expr(Expr& expr, uint32_t node_idx, const std::vector<FlatNode>& nodes,
                  TypeRehydrator& types, const std::vector<GenericParam>* generics) {
    const FlatNode& node = nodes[node_idx];
    if (node.is_stmt || static_cast<int>(expr.kind) != static_cast<int>(node.kind)) {
        return false;
    }
    size_t child_count = 0;
    for (uint32_t ci = node.first_child; ci != UINT32_MAX; ci = nodes[ci].next_sibling) {
        ++child_count;
    }
    if (expr.args.size() != child_count) {
        return false;
    }
    expr.type = preserve_type_metadata(expr.type, types.from_name(node.type_name, generics));
    if (expr.kind == Expr::Cast) {
        expr.cast_type = preserve_type_metadata(expr.cast_type, expr.type);
    }
    uint32_t ci = node.first_child;
    for (size_t i = 0; i < expr.args.size(); ++i, ci = nodes[ci].next_sibling) {
        if (!expr.args[i] || !overlay_expr(*expr.args[i], ci, nodes, types, generics)) {
            return false;
        }
    }
    return true;
}

bool overlay_stmt(Stmt& st, uint32_t node_idx, const std::vector<FlatNode>& nodes,
                  TypeRehydrator& types, const std::vector<GenericParam>* generics) {
    const FlatNode& node = nodes[node_idx];
    if (!node.is_stmt || static_cast<int>(st.kind) != static_cast<int>(node.kind)) {
        return false;
    }
    // Match types_dump.cpp child traversal order: init, condition, place, expr, statements,
    // body, otherwise, increment.
    uint32_t ci = node.first_child;
    auto next_stmt = [&](Stmt* child) -> bool {
        if (!child) {
            return true;
        }
        if (ci == UINT32_MAX || !nodes[ci].is_stmt) {
            return false;
        }
        const uint32_t cur = ci;
        ci = nodes[ci].next_sibling;
        return overlay_stmt(*child, cur, nodes, types, generics);
    };
    auto next_expr = [&](Expr* child) -> bool {
        if (!child) {
            return true;
        }
        if (ci == UINT32_MAX || nodes[ci].is_stmt) {
            return false;
        }
        const uint32_t cur = ci;
        ci = nodes[ci].next_sibling;
        return overlay_expr(*child, cur, nodes, types, generics);
    };
    if (!next_stmt(st.init.get()) || !next_expr(st.condition.get()) || !next_expr(st.place.get()) ||
        !next_expr(st.expr.get())) {
        return false;
    }
    for (auto& child : st.statements) {
        if (!next_stmt(child.get())) {
            return false;
        }
    }
    std::vector<GenericParam> scoped_generics;
    const std::vector<GenericParam>* body_generics = generics;
    if (st.kind == Stmt::ConstFor && st.const_for && !st.const_for->bounds.empty()) {
        if (generics) {
            scoped_generics = *generics;
        }
        scoped_generics.insert(scoped_generics.end(), st.const_for->bounds.begin(),
                               st.const_for->bounds.end());
        body_generics = &scoped_generics;
    }
    auto next_body_stmt = [&](Stmt* child) -> bool {
        if (!child) {
            return true;
        }
        if (ci == UINT32_MAX || !nodes[ci].is_stmt) {
            return false;
        }
        const uint32_t cur = ci;
        ci = nodes[ci].next_sibling;
        return overlay_stmt(*child, cur, nodes, types, body_generics);
    };
    if (!next_body_stmt(st.body.get()) || !next_stmt(st.otherwise.get()) ||
        !next_stmt(st.increment.get())) {
        return false;
    }
    if (ci != UINT32_MAX) {
        return false;
    }
    if (!node.type_name.empty() && node.type_name != "void") {
        st.type = preserve_type_metadata(st.type, types.from_name(node.type_name, generics));
    } else if (st.kind == Stmt::Binding && st.expr && !st.expr->type.name.empty() &&
               st.expr->type.name != "void") {
        st.type = preserve_type_metadata(st.type, st.expr->type);
    } else if (st.type.name.empty()) {
        st.type = types.from_name(node.type_name, generics);
    }
    return true;
}

bool parse_float_text(std::string_view text, double& out, bool& overflow) {
    overflow = false;
    std::string clean;
    clean.reserve(text.size());
    for (char ch : text) {
        if (ch != '_') {
            clean.push_back(ch);
        }
    }
    if (clean.empty()) {
        return false;
    }
    errno = 0;
    char* end_ptr = nullptr;
    const double fv = std::strtod(clean.c_str(), &end_ptr);
    if (end_ptr == clean.c_str() + clean.size()) {
        overflow = (errno == ERANGE) || !std::isfinite(fv);
        out = fv;
        return true;
    }
    return false;
}

double narrow_float_for_type(double fv, const Type& type) {
    return type.name == "f32" ? static_cast<double>(static_cast<float>(fv)) : fv;
}

void seed_literal_expr(Expr& expr, const Type& expected_type) {
    expr.type = expected_type;
    if (expr.kind == Expr::Unary && expr.text == "-" && expr.args.size() == 1 && expr.args[0]) {
        seed_literal_expr(*expr.args[0], expected_type);
        if (expr.args[0]->constant) {
            expr.constant = -*expr.args[0]->constant;
        }
        if (expr.args[0]->floating_constant) {
            expr.floating_constant =
                narrow_float_for_type(-*expr.args[0]->floating_constant, expected_type);
        }
    } else if (expr.kind == Expr::Float) {
        double fv = 0.0;
        bool overflow = false;
        if (parse_float_text(expr.text, fv, overflow) && !overflow) {
            expr.floating_constant = narrow_float_for_type(fv, expected_type);
        }
    } else if (expr.kind == Expr::Integer && expected_type.floating()) {
        double fv = 0.0;
        bool overflow = false;
        if (parse_float_text(expr.text, fv, overflow) && !overflow) {
            expr.floating_constant = narrow_float_for_type(fv, expected_type);
        } else {
            Wide val = 0;
            if (parse_wide(expr.text, val)) {
                expr.floating_constant =
                    narrow_float_for_type(static_cast<double>(val), expected_type);
            }
        }
    } else if (expr.kind == Expr::Integer &&
               (expr.literal == Expr::Literal::Number || expr.literal == Expr::Literal::Char ||
                expr.literal == Expr::Literal::Byte)) {
        Wide val = 0;
        if (parse_wide(expr.text, val)) {
            expr.constant = val;
        }
    } else if (expr.kind == Expr::Boolean) {
        expr.constant = Wide(expr.text == "true" ? 1 : 0);
    }
}

struct ProgramLookup {
    StringUnorderedMap<size_t> module_to_unit;
    std::vector<StringUnorderedMap<const Function*>> unit_fns;
    std::vector<StringUnorderedMap<const Constant*>> unit_consts;
    std::vector<StringUnorderedMap<const GlobalDeclaration*>> unit_statics;
    std::vector<StringUnorderedMap<size_t>> unit_aliases;
    std::vector<StringUnorderedMap<const Function*>> unit_imported_fns;
    std::vector<StringUnorderedMap<const Constant*>> unit_imported_consts;
    std::vector<StringUnorderedMap<const GlobalDeclaration*>> unit_imported_statics;

    explicit ProgramLookup(const Program& program) {
        const size_t n = program.units.size();
        unit_fns.resize(n);
        unit_consts.resize(n);
        unit_statics.resize(n);
        unit_aliases.resize(n);
        unit_imported_fns.resize(n);
        unit_imported_consts.resize(n);
        unit_imported_statics.resize(n);
        for (size_t u = 0; u < n; ++u) {
            const auto& mod = program.units[u]->module;
            module_to_unit.try_emplace(mod.name, u);
            for (const auto& f : mod.functions) {
                if (!f.default_body_template) {
                    unit_fns[u].try_emplace(f.name, &f);
                }
            }
            for (const auto& c : mod.constants) {
                unit_consts[u].try_emplace(c.name, &c);
            }
            for (const auto& g : mod.globals) {
                if (g.is_static || g.c_extern) {
                    unit_statics[u].try_emplace(g.name, &g);
                }
            }
        }
        for (size_t u = 0; u < n; ++u) {
            const auto& unit = *program.units[u];
            for (const auto& [alias, uidx] : unit.imports) {
                if (uidx < n) {
                    unit_aliases[u].try_emplace(alias, uidx);
                }
            }
            for (const auto& [path, uidx] : unit.import_paths) {
                if (uidx < n) {
                    unit_aliases[u].try_emplace(path, uidx);
                }
            }
            for (const auto& [alias, sym] : unit.imported_symbols) {
                if (sym.unit >= n) {
                    continue;
                }
                if (sym.kind == Unit::ImportedSymbol::Function) {
                    if (const auto it = unit_fns[sym.unit].find(sym.name);
                        it != unit_fns[sym.unit].end()) {
                        unit_imported_fns[u].try_emplace(alias, it->second);
                    }
                } else if (sym.kind == Unit::ImportedSymbol::Constant) {
                    if (const auto it = unit_consts[sym.unit].find(sym.name);
                        it != unit_consts[sym.unit].end()) {
                        unit_imported_consts[u].try_emplace(alias, it->second);
                    }
                } else if (sym.kind == Unit::ImportedSymbol::Static) {
                    if (const auto it = unit_statics[sym.unit].find(sym.name);
                        it != unit_statics[sym.unit].end()) {
                        unit_imported_statics[u].try_emplace(alias, it->second);
                    }
                }
            }
        }
    }

    const Unit* target_unit(const Program& program, size_t unit_idx, std::string_view mod) const {
        if (unit_idx < unit_aliases.size()) {
            if (const auto it = unit_aliases[unit_idx].find(mod);
                it != unit_aliases[unit_idx].end()) {
                return program.units[it->second].get();
            }
        }
        if (const auto it = module_to_unit.find(mod); it != module_to_unit.end()) {
            return program.units[it->second].get();
        }
        return nullptr;
    }

    std::optional<size_t> target_unit_index(size_t unit_idx, std::string_view mod) const {
        if (unit_idx < unit_aliases.size()) {
            if (const auto it = unit_aliases[unit_idx].find(mod);
                it != unit_aliases[unit_idx].end()) {
                return it->second;
            }
        }
        if (const auto it = module_to_unit.find(mod); it != module_to_unit.end()) {
            return it->second;
        }
        return std::nullopt;
    }

    const Function* find_function(const Program& program, size_t unit_idx,
                                  std::string_view callee) const {
        if (unit_idx < unit_fns.size()) {
            if (const auto it = unit_fns[unit_idx].find(callee); it != unit_fns[unit_idx].end()) {
                return it->second;
            }
        }
        if (unit_idx < unit_imported_fns.size()) {
            if (const auto it = unit_imported_fns[unit_idx].find(callee);
                it != unit_imported_fns[unit_idx].end()) {
                return it->second;
            }
        }
        if (const auto dots = callee.find('.'); dots != std::string_view::npos) {
            const auto mod = callee.substr(0, dots);
            const auto member = callee.substr(dots + 1);
            if (const auto tu = target_unit_index(unit_idx, mod)) {
                if (const auto it = unit_fns[*tu].find(member); it != unit_fns[*tu].end()) {
                    return it->second;
                }
            }
            const auto& unit = *program.units[unit_idx];
            if (const auto sym_it = unit.imported_symbols.find(std::string(mod));
                sym_it != unit.imported_symbols.end() && sym_it->second.unit < unit_fns.size()) {
                const std::string qfn = sym_it->second.name + "." + std::string(member);
                if (const auto it = unit_fns[sym_it->second.unit].find(qfn);
                    it != unit_fns[sym_it->second.unit].end()) {
                    return it->second;
                }
            }
        }
        return nullptr;
    }
};

// Standalone body builder from Crux's checked `FlatNode` tree (used when C++ `check()` did not
// run on the function, or when `overlay_stmt` falls back on shape differences).
struct BodyBuilder {
    const Program& program;
    const Unit& unit;
    size_t unit_idx = 0;
    const ProgramLookup& lookup_tables;
    TypeRehydrator& types;
    const std::vector<GenericParam>* generics = nullptr;
    Type fn_result{};
    Function* active_fn = nullptr;
    struct BindingEntry {
        std::string_view name;
        int symbol = -1;
        bool is_mutable = false;
        Type type{};
    };
    std::vector<BindingEntry> bindings;
    std::vector<size_t> scope_marks;
    std::vector<bool> sym_mutable;
    int next_symbol = 0;
    std::vector<const Expr*> parsed_exprs;
    std::vector<std::string> loop_labels;

    int resolve_loop_depth(std::string_view label) const {
        if (label.empty()) {
            return -1;
        }
        for (size_t i = loop_labels.size(); i > 0; --i) {
            if (loop_labels[i - 1] == label) {
                return static_cast<int>(i - 1);
            }
        }
        return -1;
    }

    void index_parsed_expr(const Expr* e) {
        if (!e) {
            return;
        }
        parsed_exprs.push_back(e);
        for (const auto& a : e->args) {
            index_parsed_expr(a.get());
        }
        for (const auto& arm : e->arms) {
            if (arm) {
                index_parsed_expr(arm->guard.get());
                index_parsed_expr(arm->expr.get());
                index_parsed_stmt(arm->body.get());
            }
        }
    }

    void index_parsed_stmt(const Stmt* s) {
        if (!s) {
            return;
        }
        index_parsed_stmt(s->init.get());
        index_parsed_expr(s->condition.get());
        index_parsed_expr(s->place.get());
        index_parsed_expr(s->expr.get());
        for (const auto& ch : s->statements) {
            index_parsed_stmt(ch.get());
        }
        index_parsed_stmt(s->body.get());
        index_parsed_stmt(s->otherwise.get());
        index_parsed_stmt(s->increment.get());
    }

    void sort_parsed_exprs() {
        std::sort(parsed_exprs.begin(), parsed_exprs.end(), [](const Expr* a, const Expr* b) {
            if (a->span.start != b->span.start) {
                return a->span.start < b->span.start;
            }
            if (a->span.end != b->span.end) {
                return a->span.end < b->span.end;
            }
            return static_cast<int>(a->kind) < static_cast<int>(b->kind);
        });
    }

    const Expr* find_parsed_expr(Expr::Kind kind, Span span) const {
        auto it =
            std::lower_bound(parsed_exprs.begin(), parsed_exprs.end(), span.start,
                             [](const Expr* e, size_t start) { return e->span.start < start; });
        for (; it != parsed_exprs.end() && (*it)->span.start == span.start; ++it) {
            if ((*it)->kind == kind && (*it)->span.end == span.end) {
                return *it;
            }
        }
        return nullptr;
    }

    static std::string_view strip_generic_args(std::string_view name) {
        const auto angle = name.find('<');
        return angle == std::string_view::npos ? name : name.substr(0, angle);
    }

    static E clone_expr(const Expr* src) {
        if (!src) {
            return nullptr;
        }
        auto e = make_expr();
        e->kind = src->kind;
        e->text = src->text;
        e->span = src->span;
        e->type = src->type;
        e->cast_type = src->cast_type;
        e->literal = src->literal;
        e->constant = src->constant;
        e->floating_constant = src->floating_constant;
        e->symbol = src->symbol;
        e->is_place = src->is_place;
        e->mutable_place = src->mutable_place;
        e->field_names = src->field_names;
        e->field_indices = src->field_indices;
        e->link_name = src->link_name;
        e->count = src->count;
        e->result_constructor = src->result_constructor;
        e->statement_match = src->statement_match;
        e->terminates = src->terminates;
        for (const auto& a : src->args) {
            e->args.push_back(clone_expr(a.get()));
        }
        return e;
    }

    E rebuild_expr(const Expr* src, const Type& hint) {
        if (!src) {
            return nullptr;
        }
        auto e = clone_expr(src);
        if ((e->type.name.empty() || e->type.name == "void") && !hint.name.empty() &&
            hint.name != "void") {
            e->type = hint;
        } else if (!e->type.name.empty() && e->type.name != "void") {
            e->type = types.from_name(e->type.name.str(), generics);
        }
        if (e->kind == Expr::Call && (e->text == "ok" || e->text == "err") &&
            e->type.form == Type::Result) {
            e->kind = Expr::Variant;
            e->text = (e->text == "ok") ? ".ok" : ".err";
        }
        if (e->kind == Expr::Name && (e->type.name.empty() || e->type.name == "void")) {
            if (const auto* fn = find_function(e->text)) {
                e->type = fn->result;
            }
        }
        if (e->kind == Expr::Name && lookup(e->text) < 0 && !find_function(e->text)) {
            if (e->text.starts_with('.') && e->type.form == Type::Named && program.enumerations) {
                const auto base_name = strip_generic_args(e->type.name.str());
                if (program.enumerations->find(base_name) != program.enumerations->end()) {
                    e->kind = Expr::Variant;
                }
            }
        }
        const Function* call_callee = (e->kind == Expr::Call) ? find_function(e->text) : nullptr;
        if (e->kind == Expr::Call && call_callee &&
            (e->type.name.empty() || e->type.name == "void")) {
            e->type = call_callee->result;
        }
        for (size_t i = 0; i < e->args.size(); ++i) {
            if (e->kind == Expr::Integer && e->literal == Expr::Literal::DirEntries) {
                continue;
            }
            Type child_hint;
            if ((e->kind == Expr::Unary && e->text == "-") ||
                (e->kind == Expr::Binary && e->text != "==" && e->text != "!=" && e->text != "<" &&
                 e->text != "<=" && e->text != ">" && e->text != ">=" && e->text != "&&" &&
                 e->text != "||")) {
                child_hint = e->type;
            } else if (e->kind == Expr::Variant && e->type.form == Type::Result && i == 0) {
                if (e->text == ".ok" && e->type.element) {
                    child_hint = *e->type.element;
                } else if (e->text == ".err" && e->type.error) {
                    child_hint = *e->type.error;
                }
            } else if (call_callee && i < call_callee->parameters.size()) {
                child_hint = call_callee->parameters[i].type;
            }
            e->args[i] = rebuild_expr(src->args[i].get(), child_hint);
        }
        if (e->kind == Expr::Binary && e->args.size() == 2 && e->args[0] && e->args[1]) {
            const bool has0 = !e->args[0]->type.name.empty() && e->args[0]->type.name != "void";
            const bool has1 = !e->args[1]->type.name.empty() && e->args[1]->type.name != "void";
            if (has0 && !has1 && src->args[1]) {
                e->args[1] = rebuild_expr(src->args[1].get(), e->args[0]->type);
            } else if (!has0 && has1 && src->args[0]) {
                e->args[0] = rebuild_expr(src->args[0].get(), e->args[1]->type);
            }
        }
        if ((e->type.name.empty() || e->type.name == "void") && !e->args.empty() &&
            !e->args[0]->type.name.empty() && e->args[0]->type.name != "void") {
            if ((e->kind == Expr::Dereference || e->kind == Expr::PlaceValue ||
                 (e->kind == Expr::Unary && e->text == "*")) &&
                e->args[0]->type.element) {
                e->type = *e->args[0]->type.element;
            } else if (e->kind == Expr::Borrow) {
                const bool mut_ref =
                    (src && (src->mutable_place || src->text == "&mut")) || e->text == "&mut";
                e->type = Type::compose(mut_ref ? Type::MutableReference : Type::SharedReference,
                                        e->args[0]->type);
            } else if (e->kind == Expr::Unary && e->text == "-") {
                e->type = e->args[0]->type;
            } else if (e->kind == Expr::Binary) {
                if (e->text == "==" || e->text == "!=" || e->text == "<" || e->text == "<=" ||
                    e->text == ">" || e->text == ">=" || e->text == "&&" || e->text == "||") {
                    e->type = canonical_type("bool");
                } else {
                    e->type = e->args[0]->type;
                }
            }
        }
        finalize_expr(*e, src);
        return e;
    }

    S rebuild_stmt(const Stmt* src, const Type& expected_expr_type = Type{}) {
        if (!src) {
            return nullptr;
        }
        auto st = make_stmt();
        st->kind = src->kind;
        st->name = src->name;
        st->op = src->op;
        st->label = src->label;
        st->mutable_binding = src->mutable_binding;
        st->value_first = src->value_first;
        st->unsafe_block = src->unsafe_block;
        st->if_let_pattern = src->if_let_pattern;
        st->range_for = src->range_for;
        st->for_in = src->for_in;
        st->for_exclusive = src->for_exclusive;
        st->for_enumerate = src->for_enumerate;
        st->destructure_part = src->destructure_part;
        st->destructure_end = src->destructure_end;
        st->destructure = src->destructure;
        st->loop_depth = src->loop_depth;
        st->span = src->span;
        st->annotation = src->annotation;
        st->type = types.from_name(src->type.name.str(), generics);
        switch (st->kind) {
        case Stmt::Block:
            push_scope();
            for (size_t i = 0; i < src->statements.size(); ++i) {
                const bool last = (i + 1 == src->statements.size());
                st->statements.push_back(
                    rebuild_stmt(src->statements[i].get(), last ? expected_expr_type : Type{}));
            }
            pop_scope();
            break;
        case Stmt::Binding:
            st->expr = rebuild_expr(src->expr.get(), st->type);
            if ((st->type.name == "void" || st->type.name.empty()) && st->expr &&
                !st->expr->type.name.empty() && st->expr->type.name != "void") {
                st->type = st->expr->type;
            }
            st->symbol = declare(st->name, st->mutable_binding, st->type);
            break;
        case Stmt::Return:
            st->expr = rebuild_expr(src->expr.get(), fn_result);
            break;
        case Stmt::Expression:
        case Stmt::Discard:
        case Stmt::Match:
            st->expr = rebuild_expr(src->expr.get(), expected_expr_type);
            break;
        case Stmt::Assign:
            st->place = rebuild_expr(src->place.get(), Type{});
            if (st->place && !st->place->type.name.empty() && st->place->type.name != "void") {
                st->type = st->place->type;
            }
            st->expr = rebuild_expr(src->expr.get(), st->type);
            if (!st->op.empty() && st->op != "=" && st->expr &&
                !(st->expr->kind == Expr::Binary && st->expr->args.size() == 2 &&
                  st->expr->args[0] && st->expr->args[0]->kind == Expr::PlaceValue)) {
                auto bin = make_expr();
                bin->kind = Expr::Binary;
                bin->text = st->op.substr(0, st->op.size() - 1);
                bin->span = st->span;
                bin->type = st->type;
                auto pv = make_expr();
                pv->kind = Expr::PlaceValue;
                pv->type = st->type;
                pv->span = st->span;
                bin->args.push_back(std::move(pv));
                bin->args.push_back(std::move(st->expr));
                st->expr = std::move(bin);
            }
            break;
        case Stmt::If:
            st->condition = rebuild_expr(src->condition.get(), canonical_type("bool"));
            st->body = rebuild_stmt(src->body.get(), expected_expr_type);
            st->otherwise = rebuild_stmt(src->otherwise.get(), expected_expr_type);
            break;
        case Stmt::IfLet:
            st->condition = rebuild_expr(src->condition.get(), Type{});
            if ((st->type.name == "void" || st->type.name.empty()) && st->condition &&
                st->condition->type.form == Type::Optional && st->condition->type.element) {
                st->type = *st->condition->type.element;
            }
            push_scope();
            st->symbol = declare(st->name, st->mutable_binding, st->type);
            st->body = rebuild_stmt(src->body.get());
            pop_scope();
            st->otherwise = rebuild_stmt(src->otherwise.get());
            break;
        case Stmt::While:
            st->condition = rebuild_expr(src->condition.get(), canonical_type("bool"));
            loop_labels.push_back(st->label);
            st->body = rebuild_stmt(src->body.get());
            loop_labels.pop_back();
            break;
        case Stmt::Defer:
            st->body = rebuild_stmt(src->body.get());
            if (!st->body) {
                st->expr = rebuild_expr(src->expr.get(), Type{});
            }
            break;
        case Stmt::Break:
        case Stmt::Continue:
            st->expr = rebuild_expr(src->expr.get(), Type{});
            if (!st->label.empty()) {
                st->loop_depth = resolve_loop_depth(st->label);
            }
            break;
        case Stmt::For:
            push_scope();
            st->init = rebuild_stmt(src->init.get());
            st->condition = rebuild_expr(src->condition.get(), canonical_type("bool"));
            loop_labels.push_back(st->label);
            st->body = rebuild_stmt(src->body.get());
            loop_labels.pop_back();
            st->increment = rebuild_stmt(src->increment.get());
            pop_scope();
            break;
        default:
            break;
        }
        return st;
    }

    void push_scope() {
        scope_marks.push_back(bindings.size());
    }
    void pop_scope() {
        if (!scope_marks.empty()) {
            bindings.resize(scope_marks.back());
            scope_marks.pop_back();
        }
    }
    int declare(std::string_view name, bool is_mutable = false, const Type& type = Type{}) {
        const int sym = next_symbol++;
        sym_mutable.push_back(is_mutable);
        if (!scope_marks.empty() && !name.empty()) {
            bindings.push_back({name, sym, is_mutable, type});
        }
        return sym;
    }
    int lookup(std::string_view name, bool* mut_out = nullptr, Type* type_out = nullptr) const {
        for (size_t i = bindings.size(); i > 0; --i) {
            if (bindings[i - 1].name == name) {
                if (mut_out) {
                    *mut_out = bindings[i - 1].is_mutable;
                }
                if (type_out) {
                    *type_out = bindings[i - 1].type;
                }
                return bindings[i - 1].symbol;
            }
        }
        if (mut_out) {
            *mut_out = false;
        }
        if (type_out) {
            *type_out = Type{};
        }
        return -1;
    }

    const Unit* target_unit(std::string_view mod) const {
        return lookup_tables.target_unit(program, unit_idx, mod);
    }

    const Function* find_function(std::string_view callee) const {
        return lookup_tables.find_function(program, unit_idx, callee);
    }

    bool find_static_or_const(std::string_view name, InternedString& link_out, bool& place_out,
                              bool& mut_out, Type* type_out = nullptr,
                              WideConstant* const_out = nullptr,
                              std::optional<double>* fconst_out = nullptr) const {
        auto copy_const = [&](const Constant& c) {
            link_out = c.link_name;
            place_out = false;
            mut_out = false;
            if (type_out) {
                *type_out = c.type;
            }
            if (c.expr) {
                if (const_out && c.expr->constant) {
                    *const_out = c.expr->constant;
                }
                if (fconst_out && c.expr->floating_constant) {
                    *fconst_out = c.expr->floating_constant;
                }
            }
        };
        auto check_u = [&](size_t uid, std::string_view item) -> bool {
            if (uid < lookup_tables.unit_consts.size()) {
                if (const auto it = lookup_tables.unit_consts[uid].find(item);
                    it != lookup_tables.unit_consts[uid].end()) {
                    copy_const(*it->second);
                    return true;
                }
                if (const auto it = lookup_tables.unit_statics[uid].find(item);
                    it != lookup_tables.unit_statics[uid].end()) {
                    link_out = it->second->link_name;
                    place_out = true;
                    mut_out = it->second->mutable_binding;
                    if (type_out) {
                        *type_out = it->second->type;
                    }
                    return true;
                }
            }
            return false;
        };
        if (check_u(unit_idx, name)) {
            return true;
        }
        if (unit_idx < lookup_tables.unit_imported_consts.size()) {
            if (const auto it = lookup_tables.unit_imported_consts[unit_idx].find(name);
                it != lookup_tables.unit_imported_consts[unit_idx].end()) {
                copy_const(*it->second);
                return true;
            }
        }
        if (unit_idx < lookup_tables.unit_imported_statics.size()) {
            if (const auto it = lookup_tables.unit_imported_statics[unit_idx].find(name);
                it != lookup_tables.unit_imported_statics[unit_idx].end()) {
                link_out = it->second->link_name;
                place_out = true;
                mut_out = it->second->mutable_binding;
                if (type_out) {
                    *type_out = it->second->type;
                }
                return true;
            }
        }
        if (const auto dots = name.find('.'); dots != std::string_view::npos) {
            if (const auto tu = lookup_tables.target_unit_index(unit_idx, name.substr(0, dots))) {
                return check_u(*tu, name.substr(dots + 1));
            }
        }
        for (const auto& [alias, uidx] : unit.imports) {
            (void)alias;
            if (uidx < program.units.size() && check_u(uidx, name)) {
                return true;
            }
        }
        return false;
    }

    void populate_match_arms(Expr& e, const Expr* orig) {
        if (!orig || orig->arms.empty() || e.args.empty()) {
            return;
        }
        const Type scrutinee_raw = e.args[0]->type;
        const bool borrowed_scrutinee = scrutinee_raw.reference() && scrutinee_raw.element;
        const Type scrutinee = borrowed_scrutinee ? *scrutinee_raw.element : scrutinee_raw;
        auto wrap_binding = [&](const Type& field_ty) -> Type {
            return borrowed_scrutinee ? Type::compose(scrutinee_raw.form, field_ty) : field_ty;
        };
        const Enumeration* scrutinee_enum = nullptr;
        if (scrutinee.form == Type::Named && program.enumerations) {
            const std::string_view base_name = strip_generic_args(scrutinee.name.str());
            if (const auto found = program.enumerations->find(base_name);
                found != program.enumerations->end()) {
                scrutinee_enum = found->second;
            }
        }
        e.arms.reserve(orig->arms.size());
        for (const auto& src_arm : orig->arms) {
            if (!src_arm) {
                continue;
            }
            auto arm = make_match_arm();
            arm->span = src_arm->span;
            arm->variant = src_arm->variant;
            arm->fields = src_arm->fields;
            arm->bindings = src_arm->bindings;
            arm->wildcard = src_arm->wildcard;
            arm->terminates = src_arm->terminates;
            arm->positional = src_arm->positional;
            arm->is_struct_pattern = src_arm->is_struct_pattern;
            arm->pattern = src_arm->pattern;
            arm->payload_patterns = src_arm->payload_patterns;
            arm->target_conditions = src_arm->target_conditions;
            for (const auto& vp : src_arm->values) {
                MatchValuePattern copied{clone_expr(vp.low.get()), clone_expr(vp.high.get()),
                                         vp.span, vp.exclusive};
                if (copied.low) {
                    seed_literal_expr(*copied.low, scrutinee);
                }
                if (copied.high) {
                    seed_literal_expr(*copied.high, scrutinee);
                }
                arm->values.push_back(std::move(copied));
            }
            if (e.text == "if" && e.arms.empty() && !arm->wildcard && arm->values.empty()) {
                MatchArm::ValuePattern truth;
                truth.span = arm->span;
                truth.low = make_expr();
                truth.low->kind = Expr::Integer;
                truth.low->text = "1";
                truth.low->span = arm->span;
                truth.low->type = canonical_type("bool");
                truth.low->constant = Wide{1};
                arm->values.push_back(std::move(truth));
            }
            std::string_view vname = arm->variant;
            if (const auto dot = vname.rfind('.'); dot != std::string_view::npos) {
                vname = vname.substr(dot + 1);
            }
            if (scrutinee.form == Type::Optional && !arm->wildcard) {
                arm->variant_index = (vname == "some") ? 1 : 0;
                if (arm->variant_index == 1 && !arm->bindings.empty() && scrutinee.element) {
                    arm->types.push_back(wrap_binding(*scrutinee.element));
                    arm->field_indices.push_back(0);
                }
            } else if (scrutinee.form == Type::Result && !arm->wildcard) {
                arm->variant_index = (vname == "err") ? 1 : 0;
                if (!arm->bindings.empty()) {
                    const Type& payload =
                        arm->variant_index == 0
                            ? (scrutinee.element ? *scrutinee.element : canonical_type("void"))
                            : (scrutinee.error ? *scrutinee.error : canonical_type("void"));
                    arm->types.push_back(wrap_binding(payload));
                    arm->field_indices.push_back(0);
                }
            } else if (scrutinee_enum && !arm->wildcard) {
                for (size_t vi = 0; vi < scrutinee_enum->variants.size(); ++vi) {
                    if (scrutinee_enum->variants[vi].name == vname) {
                        arm->variant_index = vi;
                        const auto& vfields = scrutinee_enum->variants[vi].fields;
                        for (size_t bi = 0; bi < arm->bindings.size(); ++bi) {
                            size_t fi = bi;
                            if (bi < arm->fields.size() && !arm->fields[bi].empty()) {
                                for (size_t k = 0; k < vfields.size(); ++k) {
                                    if (vfields[k].name == arm->fields[bi]) {
                                        fi = k;
                                        break;
                                    }
                                }
                            }
                            arm->field_indices.push_back(fi);
                            if (fi < vfields.size()) {
                                arm->types.push_back(wrap_binding(vfields[fi].type));
                            }
                        }
                        break;
                    }
                }
            }
            push_scope();
            for (size_t bi = 0; bi < arm->bindings.size(); ++bi) {
                const Type btype = bi < arm->types.size() ? arm->types[bi] : Type{};
                arm->symbols.push_back(declare(arm->bindings[bi], false, btype));
            }
            arm->guard = rebuild_expr(src_arm->guard.get(), canonical_type("bool"));
            if (src_arm->body && src_arm->body->kind == Stmt::Block) {
                auto block = make_stmt();
                block->kind = src_arm->body->kind;
                block->name = src_arm->body->name;
                block->op = src_arm->body->op;
                block->label = src_arm->body->label;
                block->unsafe_block = src_arm->body->unsafe_block;
                block->loop_depth = src_arm->body->loop_depth;
                block->span = src_arm->body->span;
                block->annotation = src_arm->body->annotation;
                block->type = types.from_name(src_arm->body->type.name.str(), generics);
                push_scope();
                for (size_t si = 0; si < src_arm->body->statements.size(); ++si) {
                    const bool last =
                        (si + 1 == src_arm->body->statements.size()) && !src_arm->expr;
                    block->statements.push_back(
                        rebuild_stmt(src_arm->body->statements[si].get(), last ? e.type : Type{}));
                }
                arm->body = std::move(block);
                arm->expr = rebuild_expr(src_arm->expr.get(), e.type);
                pop_scope();
            } else {
                arm->body = rebuild_stmt(src_arm->body.get(), src_arm->expr ? Type{} : e.type);
                arm->expr = rebuild_expr(src_arm->expr.get(), e.type);
            }
            pop_scope();
            e.arms.push_back(std::move(arm));
        }
    }

    void finalize_expr(Expr& e, const Expr* orig) {
        if (orig) {
            e.literal = orig->literal;
            e.statement_match = orig->statement_match;
        }
        if (e.kind == Expr::Cast) {
            e.cast_type = e.type;
        } else if (e.kind == Expr::Integer) {
            if (e.type.string_view()) {
                e.literal = Expr::Literal::Text;
            } else if (e.type.floating()) {
                if (orig && orig->floating_constant) {
                    e.floating_constant = narrow_float_for_type(*orig->floating_constant, e.type);
                } else {
                    double fv = 0.0;
                    bool overflow = false;
                    if (parse_float_text(e.text, fv, overflow) && !overflow) {
                        e.floating_constant = narrow_float_for_type(fv, e.type);
                    } else {
                        Wide val = 0;
                        if (parse_wide(e.text, val)) {
                            e.floating_constant =
                                narrow_float_for_type(static_cast<double>(val), e.type);
                        }
                    }
                }
            } else if (!orig || orig->literal == Expr::Literal::Number ||
                       orig->literal == Expr::Literal::Char ||
                       orig->literal == Expr::Literal::Byte) {
                if (orig && orig->constant) {
                    e.constant = orig->constant;
                } else {
                    Wide val = 0;
                    if (parse_wide(e.text, val)) {
                        e.constant = val;
                    }
                }
            }
        } else if (e.kind == Expr::Float) {
            if (orig && orig->floating_constant) {
                e.floating_constant = narrow_float_for_type(*orig->floating_constant, e.type);
            } else {
                double fv = 0.0;
                bool overflow = false;
                if (parse_float_text(e.text, fv, overflow)) {
                    e.floating_constant = narrow_float_for_type(fv, e.type);
                }
            }
        } else if (e.kind == Expr::Boolean) {
            e.constant = Wide(e.text == "true" ? 1 : 0);
        } else if (e.kind == Expr::Name) {
            bool mut_flag = false;
            Type sym_type;
            e.symbol = lookup(e.text, &mut_flag, &sym_type);
            if (e.symbol >= 0) {
                e.is_place = true;
                e.mutable_place = mut_flag;
                if ((e.type.name.empty() || e.type.name == "void") && !sym_type.name.empty() &&
                    sym_type.name != "void") {
                    e.type = sym_type;
                }
            } else if (find_static_or_const(e.text, e.link_name, e.is_place, e.mutable_place,
                                            &sym_type, &e.constant, &e.floating_constant)) {
                if ((e.type.name.empty() || e.type.name == "void") && !sym_type.name.empty() &&
                    sym_type.name != "void") {
                    e.type = sym_type;
                }
            } else if (const auto* fn = find_function(e.text)) {
                e.link_name = fn->link_name;
            }
        } else if (e.kind == Expr::Index) {
            e.is_place = !e.args.empty() && (e.args[0]->is_place || e.args[0]->type.reference());
            e.mutable_place =
                !e.args.empty() &&
                (e.args[0]->type.reference() ? (e.args[0]->type.form == Type::MutableReference)
                                             : e.args[0]->mutable_place);
        } else if (e.kind == Expr::Dereference || e.kind == Expr::PlaceValue) {
            e.is_place = true;
            e.mutable_place = !e.args.empty() &&
                              (e.args[0]->type.form == Type::MutableReference ||
                               (e.args[0]->type.form == Type::Owner && e.args[0]->mutable_place) ||
                               e.args[0]->type.form == Type::Pointer);
        } else if (e.kind == Expr::Unary) {
            if (e.text == "*") {
                e.is_place = true;
                e.mutable_place =
                    !e.args.empty() &&
                    (e.args[0]->type.form == Type::MutableReference ||
                     (e.args[0]->type.form == Type::Owner && e.args[0]->mutable_place) ||
                     e.args[0]->type.form == Type::Pointer);
            } else if (e.args.size() == 1 && e.args[0]) {
                if (e.args[0]->floating_constant) {
                    if (e.text == "-") {
                        e.floating_constant =
                            narrow_float_for_type(-*e.args[0]->floating_constant, e.type);
                    } else if (e.text == "+") {
                        e.floating_constant = *e.args[0]->floating_constant;
                    }
                } else if (e.args[0]->constant) {
                    if (e.text == "-" && e.type.integer() &&
                        ((e.args[0]->kind == Expr::Integer &&
                          e.args[0]->literal == Expr::Literal::Number) ||
                         (e.type.signed_int() && e.type.bits() > 0 &&
                          *e.args[0]->constant != -(Wide(1) << (e.type.bits() - 1))))) {
                        e.constant = -*e.args[0]->constant;
                    } else if (e.text == "+" && e.type.integer()) {
                        e.constant = *e.args[0]->constant;
                    } else if (e.text == "!" && e.type.name == "bool") {
                        e.constant = Wide(*e.args[0]->constant == 0 ? 1 : 0);
                    }
                }
            }
        } else if (e.kind == Expr::Borrow) {
            e.mutable_place = orig ? orig->mutable_place : (e.type.form == Type::MutableReference);
        } else if (e.kind == Expr::RawAddress && !e.args.empty() && e.args[0] && active_fn) {
            const Expr* root = e.args[0].get();
            while ((root->kind == Expr::Member || root->kind == Expr::Index) &&
                   !root->args.empty() && root->args[0] && !root->args[0]->type.reference()) {
                root = root->args[0].get();
            }
            if (root->kind == Expr::Name && root->link_name.empty()) {
                for (auto& p : active_fn->parameters) {
                    p.raw_address = p.raw_address || p.symbol == root->symbol;
                }
            }
        } else if (e.kind == Expr::ArrayRepeat) {
            if (orig && orig->count) {
                e.count = orig->count;
            }
        } else if (e.kind == Expr::Call) {
            if (const auto* fn = find_function(e.text)) {
                e.link_name = fn->link_name;
                e.terminates = fn->never_result;
            }
        } else if (e.kind == Expr::Initializer) {
            const Structure* st = nullptr;
            if (e.type.form == Type::Named) {
                const std::string_view base_name = strip_generic_args(e.type.name.str());
                st = types.find_structure(base_name);
            }
            if (orig && !orig->field_names.empty() && orig->field_names.size() <= e.args.size()) {
                e.field_names = orig->field_names;
                if (st && e.field_names.size() < e.args.size()) {
                    for (const auto& f : st->fields) {
                        if (std::find(orig->field_names.begin(), orig->field_names.end(), f.name) ==
                            orig->field_names.end()) {
                            e.field_names.push_back(f.name);
                            if (e.field_names.size() == e.args.size()) {
                                break;
                            }
                        }
                    }
                }
            }
            e.field_indices.clear();
            for (size_t fi = 0; fi < e.args.size(); ++fi) {
                size_t mapped = fi;
                if (st && fi < e.field_names.size() && !e.field_names[fi].empty()) {
                    for (size_t k = 0; k < st->fields.size(); ++k) {
                        if (st->fields[k].name == e.field_names[fi]) {
                            mapped = k;
                            break;
                        }
                    }
                }
                e.field_indices.push_back(mapped);
            }
        } else if (e.kind == Expr::Variant) {
            if (orig && !orig->field_names.empty()) {
                e.field_names = orig->field_names;
            }
            std::string_view vname = e.text;
            if (const auto dot = vname.rfind('.'); dot != std::string_view::npos) {
                vname = vname.substr(dot + 1);
            }
            if (e.type.form == Type::Named && program.enumerations) {
                const std::string_view base_name = strip_generic_args(e.type.name.str());
                if (const auto found = program.enumerations->find(base_name);
                    found != program.enumerations->end() && found->second) {
                    const auto* en = found->second;
                    for (size_t vi = 0; vi < en->variants.size(); ++vi) {
                        if (en->variants[vi].name == vname) {
                            e.symbol = static_cast<int>(vi);
                            e.field_indices.clear();
                            const auto& vfields = en->variants[vi].fields;
                            for (size_t fi = 0; fi < e.args.size(); ++fi) {
                                size_t mapped = fi;
                                if (fi < e.field_names.size() && !e.field_names[fi].empty()) {
                                    for (size_t k = 0; k < vfields.size(); ++k) {
                                        if (vfields[k].name == e.field_names[fi]) {
                                            mapped = k;
                                            break;
                                        }
                                    }
                                }
                                e.field_indices.push_back(mapped);
                            }
                            break;
                        }
                    }
                }
            } else if (e.type.form == Type::Result) {
                e.result_constructor = true;
                e.symbol = (vname == "err") ? 1 : 0;
                e.field_indices.assign(e.args.size(), 0);
            }
            if (e.field_indices.size() < e.args.size()) {
                for (size_t fi = e.field_indices.size(); fi < e.args.size(); ++fi) {
                    e.field_indices.push_back(fi);
                }
            }
        } else if (e.kind == Expr::Member && !e.args.empty()) {
            Type base = e.args[0]->type;
            while (base.reference() && base.element) {
                base = *base.element;
            }
            if (base.form == Type::Named) {
                const std::string_view base_name = strip_generic_args(base.name.str());
                if (const Structure* st = types.find_structure(base_name)) {
                    for (size_t fi = 0; fi < st->fields.size(); ++fi) {
                        if (st->fields[fi].name == e.text) {
                            e.field_indices.push_back(fi);
                            break;
                        }
                    }
                }
                if (e.field_indices.empty() && base_name.starts_with('(')) {
                    uint64_t fi = 0;
                    if (parse_u64(e.text, fi)) {
                        e.field_indices.push_back(static_cast<size_t>(fi));
                    }
                }
            }
            e.is_place = e.args[0]->is_place || e.args[0]->type.reference();
            e.mutable_place = e.args[0]->type.reference()
                                  ? (e.args[0]->type.form == Type::MutableReference)
                                  : e.args[0]->mutable_place;
        } else if (e.kind == Expr::MethodCall && !e.args.empty()) {
            Type base = e.args[0]->type;
            while (base.reference() && base.element) {
                base = *base.element;
            }
            if (base.form == Type::Named) {
                const std::string_view base_name = strip_generic_args(base.name.str());
                std::string_view owner_mod, owner_name;
                if (const Structure* st = types.find_structure(base_name)) {
                    owner_mod = st->module_name;
                    owner_name = st->name;
                }
                if (owner_name.empty() && program.enumerations) {
                    if (const auto found = program.enumerations->find(base_name);
                        found != program.enumerations->end() && found->second) {
                        owner_mod = found->second->module_name;
                        owner_name = found->second->name;
                    }
                }
                if (!owner_name.empty()) {
                    if (const auto mod_it = lookup_tables.module_to_unit.find(owner_mod);
                        mod_it != lookup_tables.module_to_unit.end()) {
                        const std::string mname = std::string(owner_name) + "." + e.text;
                        if (const auto fn_it = lookup_tables.unit_fns[mod_it->second].find(mname);
                            fn_it != lookup_tables.unit_fns[mod_it->second].end()) {
                            e.link_name = fn_it->second->link_name;
                            e.terminates = fn_it->second->never_result;
                        }
                    }
                }
            }
        } else if (e.kind == Expr::Temporary) {
            if ((e.type.name.empty() || e.type.name == "void") && !e.args.empty() && e.args[0]) {
                e.type = e.args[0]->type;
            }
            e.symbol = declare("", false, e.type);
            e.is_place = true;
            e.mutable_place = true;
        } else if (e.kind == Expr::Match) {
            populate_match_arms(e, orig);
        }
    }

    static void wrap_missing_presents(E& e) {
        if (!e || e->kind != Expr::Present || e->args.size() != 1 || !e->args[0]) {
            return;
        }
        const Type* inner_target = e->type.element.get();
        if (!inner_target || inner_target->form != Type::Optional) {
            return;
        }
        const std::string_view arg_name = e->args[0]->type.name.str();
        if (arg_name.empty() || arg_name == inner_target->name.str()) {
            return;
        }
        std::vector<Type> layers;
        const Type* cur = inner_target;
        while (cur && cur->form == Type::Optional && cur->element && cur->name.str() != arg_name) {
            layers.push_back(*cur);
            cur = cur->element.get();
        }
        if (!cur || cur->name.str() != arg_name) {
            return;
        }
        E wrapped = std::move(e->args[0]);
        for (size_t li = layers.size(); li > 0; --li) {
            auto inner = make_expr();
            inner->kind = Expr::Present;
            inner->span = e->span;
            inner->type = layers[li - 1];
            inner->args.push_back(std::move(wrapped));
            wrapped = std::move(inner);
        }
        e->args[0] = std::move(wrapped);
    }

    E build_expr(uint32_t node_idx, const std::vector<FlatNode>& nodes,
                 const Expr* orig = nullptr) {
        const FlatNode& node = nodes[node_idx];
        auto e = make_expr();
        e->kind = static_cast<Expr::Kind>(node.kind);
        e->text = std::string(node.text);
        e->span = node.span;
        e->type = types.from_name(node.type_name, generics);
        if (!orig || (orig->kind != e->kind &&
                      !(e->kind == Expr::Variant && orig->kind == Expr::Initializer))) {
            orig = find_parsed_expr(e->kind, e->span);
            if (!orig && e->kind == Expr::Variant) {
                orig = find_parsed_expr(Expr::Initializer, e->span);
            }
        }
        size_t expr_child = 0;
        for (uint32_t ci = node.first_child; ci != UINT32_MAX; ci = nodes[ci].next_sibling) {
            if (!nodes[ci].is_stmt) {
                const Expr* orig_child = (orig && expr_child < orig->args.size())
                                             ? orig->args[expr_child].get()
                                             : nullptr;
                e->args.push_back(build_expr(ci, nodes, orig_child));
                ++expr_child;
            }
        }
        finalize_expr(*e, orig);
        if (e->kind == Expr::Integer && e->literal == Expr::Literal::DirEntries &&
            e->args.empty() && orig) {
            e->args.reserve(orig->args.size());
            for (const auto& arg : orig->args) {
                e->args.push_back(clone_expr(arg.get()));
            }
        }
        wrap_missing_presents(e);
        return e;
    }

    S build_stmt(uint32_t node_idx, const std::vector<FlatNode>& nodes,
                 const Stmt* orig = nullptr) {
        const FlatNode& node = nodes[node_idx];
        auto st = make_stmt();
        st->kind = static_cast<Stmt::Kind>(node.kind);
        st->name = std::string(node.text);
        st->type = types.from_name(node.type_name, generics);
        const Stmt* matched = (orig && orig->kind == st->kind) ? orig : nullptr;
        if (matched) {
            st->op = matched->op;
            st->label = matched->label;
            st->mutable_binding = matched->mutable_binding;
            st->value_first = matched->value_first;
            st->unsafe_block = matched->unsafe_block;
            st->if_let_pattern = matched->if_let_pattern;
            st->range_for = matched->range_for;
            st->for_in = matched->for_in;
            st->for_exclusive = matched->for_exclusive;
            st->for_enumerate = matched->for_enumerate;
            st->destructure_part = matched->destructure_part;
            st->destructure_end = matched->destructure_end;
            st->destructure = matched->destructure;
            st->loop_depth = matched->loop_depth;
            st->span = matched->span;
            st->annotation = matched->annotation;
        }
        uint32_t ci = node.first_child;
        const auto take_stmt = [&](const Stmt* child_orig = nullptr) -> S {
            if (ci != UINT32_MAX && nodes[ci].is_stmt) {
                const uint32_t cur = ci;
                ci = nodes[ci].next_sibling;
                return build_stmt(cur, nodes, child_orig);
            }
            return nullptr;
        };
        const auto take_expr = [&](const Expr* child_orig = nullptr) -> E {
            if (ci != UINT32_MAX && !nodes[ci].is_stmt) {
                const uint32_t cur = ci;
                ci = nodes[ci].next_sibling;
                return build_expr(cur, nodes, child_orig);
            }
            return nullptr;
        };
        switch (st->kind) {
        case Stmt::Block:
            push_scope();
            while (ci != UINT32_MAX) {
                const Stmt* child_orig =
                    (matched && st->statements.size() < matched->statements.size())
                        ? matched->statements[st->statements.size()].get()
                        : nullptr;
                if (auto child = take_stmt(child_orig)) {
                    st->statements.push_back(std::move(child));
                } else {
                    break;
                }
            }
            pop_scope();
            break;
        case Stmt::Binding:
            st->expr = take_expr(matched ? matched->expr.get() : nullptr);
            if ((st->type.name == "void" || st->type.name.empty()) && st->expr &&
                !st->expr->type.name.empty() && st->expr->type.name != "void") {
                st->type = st->expr->type;
            }
            st->symbol = declare(st->name, st->mutable_binding, st->type);
            break;
        case Stmt::Expression:
        case Stmt::Return:
        case Stmt::Discard:
        case Stmt::Match:
            st->expr = take_expr(matched ? matched->expr.get() : nullptr);
            break;
        case Stmt::Assign:
            st->place = take_expr(matched ? matched->place.get() : nullptr);
            st->expr = take_expr(matched ? matched->expr.get() : nullptr);
            break;
        case Stmt::If:
            st->condition = take_expr(matched ? matched->condition.get() : nullptr);
            st->body = take_stmt(matched ? matched->body.get() : nullptr);
            st->otherwise = take_stmt(matched ? matched->otherwise.get() : nullptr);
            break;
        case Stmt::IfLet:
            st->condition = take_expr(matched ? matched->condition.get() : nullptr);
            if ((st->type.name == "void" || st->type.name.empty()) && st->condition &&
                st->condition->type.form == Type::Optional && st->condition->type.element) {
                st->type = *st->condition->type.element;
            }
            push_scope();
            st->symbol = declare(st->name, st->mutable_binding, st->type);
            st->body = take_stmt(matched ? matched->body.get() : nullptr);
            pop_scope();
            st->otherwise = take_stmt(matched ? matched->otherwise.get() : nullptr);
            break;
        case Stmt::While:
            st->condition = take_expr(matched ? matched->condition.get() : nullptr);
            loop_labels.push_back(st->label);
            st->body = take_stmt(matched ? matched->body.get() : nullptr);
            loop_labels.pop_back();
            break;
        case Stmt::Defer:
            st->body = take_stmt(matched ? matched->body.get() : nullptr);
            if (!st->body) {
                st->expr = take_expr(matched ? matched->expr.get() : nullptr);
            }
            break;
        case Stmt::Break:
        case Stmt::Continue:
            st->expr = take_expr(matched ? matched->expr.get() : nullptr);
            if (!st->label.empty()) {
                st->loop_depth = resolve_loop_depth(st->label);
            }
            break;
        case Stmt::For:
            push_scope();
            if (matched) {
                if (matched->init) {
                    st->init = take_stmt(matched->init.get());
                }
                if (matched->condition) {
                    st->condition = take_expr(matched->condition.get());
                }
                loop_labels.push_back(st->label);
                if (matched->body) {
                    st->body = take_stmt(matched->body.get());
                }
                loop_labels.pop_back();
                if (matched->increment) {
                    st->increment = take_stmt(matched->increment.get());
                }
            } else {
                st->init = take_stmt(nullptr);
                st->condition = take_expr(nullptr);
                loop_labels.push_back(st->label);
                st->body = take_stmt(nullptr);
                loop_labels.pop_back();
                st->increment = take_stmt(nullptr);
            }
            pop_scope();
            break;
        default:
            while (ci != UINT32_MAX) {
                const uint32_t cur = ci;
                ci = nodes[ci].next_sibling;
                if (nodes[cur].is_stmt) {
                    st->statements.push_back(build_stmt(cur, nodes));
                } else if (!st->expr) {
                    st->expr = build_expr(cur, nodes);
                }
            }
            break;
        }
        return st;
    }
};

void ensure_nominal_maps(Program& program) {
    if (!program.structures) {
        program.structures = std::make_unique<StringUnorderedMap<Structure*>>();
    }
    if (!program.enumerations) {
        program.enumerations = std::make_unique<StringUnorderedMap<Enumeration*>>();
    }
    if (!program.nominal_layouts) {
        program.nominal_layouts = std::make_unique<StringUnorderedMap<StorageLayout>>();
    }
    if (!program.nominal_contains_array) {
        program.nominal_contains_array = std::make_unique<StringUnorderedMap<bool>>();
    }
    if (!program.nominal_depths) {
        program.nominal_depths = std::make_unique<StringUnorderedMap<size_t>>();
    }
}

bool is_memory_module(std::string_view mod) {
    return mod == "std.memory" || mod.starts_with("std.memory.");
}

bool drop_fn_releases_field(const TypeTraits& traits, const Type& field) {
    return traits.destructor && !traits.enumeration && field.form == Type::Optional;
}

template <typename Fields>
void settle_nominal_traits(TypeTraits& traits, const Fields& each_field) {
    traits.copyable = !traits.destructor && !traits.linear_root;
    traits.cleanup = traits.destructor;
    traits.results = false;
    traits.linear = traits.linear_root;
    traits.released_linear = false;
    traits.interior = traits.interior_root;
    traits.mutable_borrows = false;
    traits.loan_drop = false;
    each_field([&](const Type& t) {
        traits.mutable_borrows = traits.mutable_borrows || t.contains_mutable_borrow();
        traits.loan_drop = traits.loan_drop || (!traits.never_drops && t.drop_reads_loans());
        traits.copyable = traits.copyable && t.copyable();
        traits.cleanup = traits.cleanup || (!traits.never_drops && t.needs_cleanup());
        traits.results = traits.results || t.contains_result();
        traits.linear = traits.linear || (!traits.never_drops && t.contains_linear() &&
                                          !drop_fn_releases_field(traits, t));
        traits.released_linear =
            traits.released_linear ||
            (!traits.never_drops && ((t.contains_linear() && drop_fn_releases_field(traits, t)) ||
                                     t.contains_released_linear()));
        traits.interior = traits.interior || t.contains_interior_mut();
    });
}

void ensure_traits(Structure& s, bool borrows, bool linear, bool preserve_settled) {
    const bool fresh = !s.type.traits;
    if (fresh) {
        s.type.traits = std::make_shared<TypeTraits>();
    }
    s.type.traits->enumeration = false;
    s.type.traits->borrows = borrows || s.ref_struct;
    s.type.traits->linear_root = linear || s.linear;
    s.type.traits->destructor = (s.destructor != nullptr);
    s.type.traits->never_drops = is_memory_module(s.module_name) && s.name == "Uninit";
    s.type.traits->interior_root = is_memory_module(s.module_name) && s.name == "InteriorMut";
    if (fresh || !preserve_settled) {
        s.type.traits->linear = s.type.traits->linear_root;
        s.type.traits->cleanup = s.type.traits->destructor;
        s.type.traits->interior = s.type.traits->interior_root;
        s.type.traits->copyable = !s.type.traits->linear_root && !s.type.traits->destructor;
    }
}

void ensure_traits(Enumeration& e, bool borrows, bool linear, bool preserve_settled) {
    const bool fresh = !e.type.traits;
    if (fresh) {
        e.type.traits = std::make_shared<TypeTraits>();
    }
    e.type.traits->enumeration = true;
    e.type.traits->borrows = borrows || e.ref_enum;
    e.type.traits->linear_root = linear || e.linear;
    e.type.traits->destructor = (e.destructor != nullptr);
    if (fresh || !preserve_settled) {
        e.type.traits->linear = e.type.traits->linear_root;
        e.type.traits->cleanup = e.type.traits->destructor;
        e.type.traits->copyable = !e.type.traits->linear_root && !e.type.traits->destructor;
    }
}

void settle_program_traits(Program& program) {
    bool changed = false;
    do {
        changed = false;
        for (const auto& uptr : program.units) {
            for (auto& s : uptr->module.structures) {
                if (s.poisoned || !s.type.traits) {
                    continue;
                }
                const auto before = *s.type.traits;
                settle_nominal_traits(*s.type.traits, [&](const auto& visit) {
                    for (const auto& f : s.fields) {
                        visit(f.type);
                    }
                });
                if (s.closure_once) {
                    s.type.traits->copyable = false;
                }
                if (s.async_fn) {
                    s.type.traits->copyable = false;
                    s.type.traits->cleanup = true;
                }
                const auto& after = *s.type.traits;
                changed = changed || before.copyable != after.copyable ||
                          before.cleanup != after.cleanup || before.results != after.results ||
                          before.interior != after.interior ||
                          before.mutable_borrows != after.mutable_borrows ||
                          before.loan_drop != after.loan_drop || before.linear != after.linear ||
                          before.released_linear != after.released_linear;
            }
            for (auto& e : uptr->module.enumerations) {
                if (e.poisoned || !e.type.traits) {
                    continue;
                }
                const auto before = *e.type.traits;
                settle_nominal_traits(*e.type.traits, [&](const auto& visit) {
                    for (const auto& v : e.variants) {
                        for (const auto& f : v.fields) {
                            visit(f.type);
                        }
                    }
                });
                e.type.traits->enumeration = true;
                const auto& after = *e.type.traits;
                changed = changed || before.copyable != after.copyable ||
                          before.cleanup != after.cleanup || before.results != after.results ||
                          before.interior != after.interior ||
                          before.mutable_borrows != after.mutable_borrows ||
                          before.loan_drop != after.loan_drop || before.linear != after.linear ||
                          before.released_linear != after.released_linear;
            }
        }
        for (auto& inst : program.structure_instances) {
            if (inst->poisoned || !inst->type.traits) {
                continue;
            }
            const auto before = *inst->type.traits;
            settle_nominal_traits(*inst->type.traits, [&](const auto& visit) {
                for (const auto& f : inst->fields) {
                    visit(f.type);
                }
            });
            if (inst->closure_once) {
                inst->type.traits->copyable = false;
            }
            if (inst->async_fn) {
                inst->type.traits->copyable = false;
                inst->type.traits->cleanup = true;
            }
            const auto& after = *inst->type.traits;
            changed = changed || before.copyable != after.copyable ||
                      before.cleanup != after.cleanup || before.results != after.results ||
                      before.interior != after.interior ||
                      before.mutable_borrows != after.mutable_borrows ||
                      before.loan_drop != after.loan_drop || before.linear != after.linear ||
                      before.released_linear != after.released_linear;
        }
        for (auto& inst : program.enumeration_instances) {
            if (inst->poisoned || !inst->type.traits) {
                continue;
            }
            const auto before = *inst->type.traits;
            settle_nominal_traits(*inst->type.traits, [&](const auto& visit) {
                for (const auto& v : inst->variants) {
                    for (const auto& f : v.fields) {
                        visit(f.type);
                    }
                }
            });
            inst->type.traits->enumeration = true;
            const auto& after = *inst->type.traits;
            changed = changed || before.copyable != after.copyable ||
                      before.cleanup != after.cleanup || before.results != after.results ||
                      before.interior != after.interior ||
                      before.mutable_borrows != after.mutable_borrows ||
                      before.loan_drop != after.loan_drop || before.linear != after.linear ||
                      before.released_linear != after.released_linear;
        }
        for (auto& tuple : program.tuple_structures) {
            if (!tuple->type.traits) {
                continue;
            }
            const auto before = *tuple->type.traits;
            settle_nominal_traits(*tuple->type.traits, [&](const auto& visit) {
                for (const auto& f : tuple->fields) {
                    visit(f.type);
                }
            });
            const auto& after = *tuple->type.traits;
            changed = changed || before.copyable != after.copyable ||
                      before.cleanup != after.cleanup || before.results != after.results ||
                      before.interior != after.interior ||
                      before.mutable_borrows != after.mutable_borrows ||
                      before.loan_drop != after.loan_drop || before.linear != after.linear ||
                      before.released_linear != after.released_linear;
        }
    } while (changed);
}

void init_generic_params(std::vector<GenericParam>& generics) {
    for (auto& gp : generics) {
        if (gp.const_type) {
            continue;
        }
        for (const auto& b : gp.bounds) {
            if (b == "Copy") {
                gp.copy_bound = true;
            } else if (b == "Plain") {
                gp.plain_bound = true;
            } else if (b == "Share") {
                gp.share_bound = true;
            } else if (b == "Transfer") {
                gp.transfer_bound = true;
            }
        }
        if (gp.type.form == Type::Parameter && gp.type.traits) {
            gp.type.traits->copyable = gp.type.traits->copyable || gp.copy_bound || gp.plain_bound;
            gp.type.traits->borrows = gp.type.traits->borrows || gp.ref;
            continue;
        }
        gp.type.form = Type::Parameter;
        gp.type.name = TypeName(gp.name);
        gp.type.traits = std::make_shared<TypeTraits>();
        gp.type.traits->copyable = gp.copy_bound || gp.plain_bound;
        gp.type.traits->borrows = gp.ref;
    }
}

constexpr uint64_t saturated_storage = storage_limit + 1;

uint64_t append_layout_field(StorageLayout& record, StorageLayout field) {
    const uint64_t align = std::max<uint64_t>(field.align, 1);
    const uint64_t offset = (record.size + align - 1) / align * align;
    record.size = std::min(saturated_storage, offset + field.size);
    record.align = std::max(record.align, align);
    return offset;
}

StorageLayout finish_layout_record(StorageLayout record) {
    const uint64_t align = std::max<uint64_t>(record.align, 1);
    record.size = (record.size + align - 1) / align * align;
    record.align = align;
    return record;
}

bool measure_standalone_type(const Program& program, std::unordered_set<std::string_view>& active,
                             const Type& type, StorageLayout& out_layout, size_t& out_depth) {
    if (type.form == Type::Optional && !type.null_niche()) {
        if (!type.element) {
            return false;
        }
        StorageLayout inner{};
        size_t inner_depth = 0;
        if (!measure_standalone_type(program, active, *type.element, inner, inner_depth)) {
            return false;
        }
        StorageLayout rec{1, 1};
        append_layout_field(rec, inner);
        out_layout = finish_layout_record(rec);
        out_depth = inner_depth + 1;
        return out_layout.size <= storage_limit && out_depth <= 64;
    }
    if (type.form == Type::Result) {
        if (!type.element || !type.error) {
            return false;
        }
        StorageLayout el{}, err{};
        size_t d1 = 0, d2 = 0;
        if (!measure_standalone_type(program, active, *type.element, el, d1) ||
            !measure_standalone_type(program, active, *type.error, err, d2)) {
            return false;
        }
        StorageLayout rec{4, 4};
        append_layout_field(rec, el);
        append_layout_field(rec, err);
        out_layout = finish_layout_record(rec);
        out_depth = std::max(d1, d2) + 1;
        return out_layout.size <= storage_limit && out_depth <= 64;
    }
    if (type.slice() || type.interface_reference() || type.owned_closure()) {
        out_layout = {16, 8};
        out_depth = 0;
        return true;
    }
    if (type.reference() || type.form == Type::Owner || type.pointer() || type.fn_pointer() ||
        type.null_niche()) {
        out_layout = {8, 8};
        out_depth = 0;
        return true;
    }
    if (type.form == Type::Array) {
        if (type.length == Type::unsized || !type.element) {
            out_layout = {};
            out_depth = 0;
            return true;
        }
        StorageLayout inner{};
        size_t inner_depth = 0;
        if (!measure_standalone_type(program, active, *type.element, inner, inner_depth)) {
            return false;
        }
        const uint64_t size = (inner.size != 0 && type.length > saturated_storage / inner.size)
                                  ? saturated_storage
                                  : inner.size * type.length;
        out_layout = {size, inner.align};
        out_depth = inner_depth + 1;
        return out_layout.size <= storage_limit && out_depth <= 64;
    }
    if (type.name == "void" || type.form == Type::Parameter || type.form == Type::Interface) {
        out_layout = {0, 1};
        out_depth = 0;
        return true;
    }
    if (const auto bits = static_cast<uint64_t>(type.bits())) {
        const uint64_t bytes = (bits + 7) / 8;
        out_layout = {bytes, bytes};
        out_depth = 0;
        return true;
    }
    if (type.simd()) {
        out_layout = simd_layout(type);
        out_depth = 0;
        return true;
    }
    const std::string_view tname = type.name.str();
    if (const auto found = program.nominal_layouts->find(tname);
        found != program.nominal_layouts->end()) {
        out_layout = found->second;
        const auto d_it = program.nominal_depths->find(tname);
        out_depth = d_it != program.nominal_depths->end() ? d_it->second : 0;
        return true;
    }
    if (active.contains(tname)) {
        return false;
    }
    active.insert(tname);
    size_t depth = 1;
    auto measure_record = [&](const std::vector<Field>& fields, const Structure* owner,
                              StorageLayout& rec_out) -> bool {
        StorageLayout rec{};
        std::vector<StorageLayout> own;
        own.reserve(fields.size());
        for (const auto& field : fields) {
            StorageLayout inner{};
            size_t field_depth = 0;
            if (!measure_standalone_type(program, active, field.type, inner, field_depth)) {
                return false;
            }
            StorageLayout aligned =
                (owner && program.target)
                    ? layout::field_layout(inner, *owner, field, *program.target)
                    : layout::field_aligned(inner, layout::record_alignment(field.annotations));
            own.push_back(aligned);
            append_layout_field(rec, aligned);
            depth = std::max(depth, field_depth + 1);
            if (rec.size > storage_limit || depth > 64) {
                return false;
            }
        }
        if (owner && program.target && layout::has_bitfields(*owner)) {
            rec_out = layout::c_struct_places(*owner, own, *program.target).whole;
        } else {
            rec_out = finish_layout_record(rec);
        }
        return true;
    };
    StorageLayout result{};
    if (type.traits && type.traits->enumeration) {
        const auto eit = program.enumerations ? program.enumerations->find(tname)
                                              : StringUnorderedMap<Enumeration*>::const_iterator{};
        if (!program.enumerations || eit == program.enumerations->end() || !eit->second ||
            eit->second->poisoned) {
            active.erase(tname);
            return false;
        }
        if (eit->second->repr_type) {
            StorageLayout inner{};
            size_t inner_depth = 0;
            if (!measure_standalone_type(program, active, *eit->second->repr_type, inner,
                                         inner_depth)) {
                active.erase(tname);
                return false;
            }
            result = inner;
            depth = std::max(depth, inner_depth + 1);
        } else {
            result = {4, 4};
            for (const auto& variant : eit->second->variants) {
                StorageLayout vlayout{};
                if (!measure_record(variant.fields, nullptr, vlayout)) {
                    active.erase(tname);
                    return false;
                }
                append_layout_field(result, vlayout);
                if (result.size > storage_limit) {
                    active.erase(tname);
                    return false;
                }
            }
            result = finish_layout_record(result);
        }
    } else {
        const auto sit = program.structures ? program.structures->find(tname)
                                            : StringUnorderedMap<Structure*>::const_iterator{};
        if (!program.structures || sit == program.structures->end() || !sit->second ||
            sit->second->poisoned) {
            active.erase(tname);
            return false;
        }
        const auto& structure = *sit->second;
        StorageLayout natural{};
        if (structure.c_union) {
            std::vector<StorageLayout> members;
            members.reserve(structure.fields.size());
            for (const auto& field : structure.fields) {
                StorageLayout inner{};
                size_t field_depth = 0;
                if (!measure_standalone_type(program, active, field.type, inner, field_depth)) {
                    active.erase(tname);
                    return false;
                }
                members.push_back(
                    layout::field_aligned(inner, layout::record_alignment(field.annotations)));
                depth = std::max(depth, field_depth + 1);
            }
            natural = layout::union_of(members);
        } else if (!measure_record(structure.fields, &structure, natural)) {
            active.erase(tname);
            return false;
        }
        result = layout::aligned(natural, layout::record_alignment(structure.annotations));
    }
    active.erase(tname);
    if (result.size > storage_limit || depth > 64) {
        return false;
    }
    (*program.nominal_layouts)[std::string(tname)] = result;
    (*program.nominal_depths)[std::string(tname)] = depth;
    out_layout = result;
    out_depth = depth;
    return true;
}

bool compute_nominal_layouts(Program& program) {
    std::unordered_set<std::string_view> active;
    StorageLayout unused{};
    size_t unused_depth = 0;
    for (const auto& uptr : program.units) {
        for (const auto& s : uptr->module.structures) {
            if (!s.generics.empty() || s.poisoned) {
                continue;
            }
            if (!measure_standalone_type(program, active, s.type, unused, unused_depth)) {
                return false;
            }
        }
        for (const auto& e : uptr->module.enumerations) {
            if (!e.generics.empty() || e.poisoned) {
                continue;
            }
            if (!measure_standalone_type(program, active, e.type, unused, unused_depth)) {
                return false;
            }
        }
    }
    for (const auto& tuple : program.tuple_structures) {
        if (!tuple->generics.empty() && !tuple->type.name.empty()) {
            continue;
        }
        if (!measure_standalone_type(program, active, tuple->type, unused, unused_depth)) {
            return false;
        }
    }
    for (const auto& shape : program.result_shapes) {
        if (!shape->type.name.empty() &&
            !measure_standalone_type(program, active, shape->type, unused, unused_depth)) {
            return false;
        }
    }
    return true;
}

bool is_simple_type_name(std::string_view name) {
    if (name == "<err>") {
        return false;
    }
    size_t pos = 0;
    while ((pos = name.find('<', pos)) != std::string_view::npos) {
        const auto is_prefix = [&](std::string_view kw) {
            if (pos < kw.size() || name.substr(pos - kw.size(), kw.size()) != kw) {
                return false;
            }
            if (pos == kw.size()) {
                return true;
            }
            const unsigned char prev = static_cast<unsigned char>(name[pos - kw.size() - 1]);
            return !std::isalnum(prev) && prev != '_';
        };
        if (!is_prefix("Slice") && !is_prefix("SliceMut") && !is_prefix("Result") &&
            !is_prefix("Simd")) {
            return false;
        }
        ++pos;
    }
    // Guard oversized static arrays (> storage_limit bytes) by delegating to C++ layout checks.
    size_t lbrack = 0;
    while ((lbrack = name.find('[', lbrack)) != std::string_view::npos) {
        const size_t rbrack = name.find(']', lbrack + 1);
        if (rbrack == std::string_view::npos) {
            break;
        }
        const std::string_view len_str = name.substr(lbrack + 1, rbrack - lbrack - 1);
        if (!len_str.empty()) {
            uint64_t len = 0;
            if (!parse_u64(len_str, len) || len > 65536) {
                return false;
            }
        }
        lbrack = rbrack + 1;
    }
    return true;
}

bool contains_borrow_type_text(std::string_view name) {
    return name.find('&') != std::string_view::npos ||
           name.find("Slice<") != std::string_view::npos ||
           name.find("SliceMut<") != std::string_view::npos ||
           name.find("StringView") != std::string_view::npos;
}

bool match_arm_expr_is_simple(const Expr* e) {
    if (!e) {
        return true;
    }
    switch (e->kind) {
    case Expr::Integer:
    case Expr::Boolean:
        return true;
    case Expr::Float: {
        double fv = 0.0;
        bool overflow = false;
        return !parse_float_text(e->text, fv, overflow) || !overflow;
    }
    case Expr::Name:
        return e->text.find('.') == std::string::npos && !e->text.starts_with('.');
    case Expr::Unary:
        return e->args.size() == 1 && match_arm_expr_is_simple(e->args[0].get());
    case Expr::Binary:
        return e->args.size() == 2 && match_arm_expr_is_simple(e->args[0].get()) &&
               match_arm_expr_is_simple(e->args[1].get());
    default:
        return false;
    }
}

bool match_arm_stmt_is_simple(const Stmt* s) {
    if (!s) {
        return true;
    }
    switch (s->kind) {
    case Stmt::Block:
        return std::all_of(s->statements.begin(), s->statements.end(),
                           [](const S& ch) { return match_arm_stmt_is_simple(ch.get()); });
    case Stmt::Return:
    case Stmt::Expression:
        return match_arm_expr_is_simple(s->expr.get());
    default:
        return false;
    }
}

bool is_simple_const_expr(const Expr* e) {
    if (!e) {
        return true;
    }
    if (e->kind == Expr::Integer) {
        return e->literal != Expr::Literal::DirEntries;
    }
    if (e->kind == Expr::Float || e->kind == Expr::Boolean) {
        return true;
    }
    if (e->kind == Expr::Unary && e->text == "-" && e->args.size() == 1 && e->args[0]) {
        return e->args[0]->kind == Expr::Integer || e->args[0]->kind == Expr::Float;
    }
    return false;
}

bool parsed_stmt_is_standalone_safe(const Stmt* s);

bool parsed_expr_is_standalone_safe(const Expr* e) {
    if (!e) {
        return true;
    }
    if (e->kind == Expr::Try || e->kind == Expr::Await) {
        return false;
    }
    if (e->kind == Expr::Float) {
        double fv = 0.0;
        bool overflow = false;
        if (parse_float_text(e->text, fv, overflow) && overflow) {
            return false;
        }
    }
    if (e->kind == Expr::Cast && e->cast_type->name == "f32" && !e->args.empty() && e->args[0]) {
        const Expr* inner = e->args[0].get();
        if (inner->kind == Expr::Unary && inner->text == "-" && !inner->args.empty()) {
            inner = inner->args[0].get();
        }
        if (inner && inner->kind == Expr::Float) {
            double fv = 0.0;
            bool overflow = false;
            if (parse_float_text(inner->text, fv, overflow) &&
                (overflow || std::fabs(fv) > static_cast<double>(FLT_MAX))) {
                return false;
            }
        }
    }
    if (e->kind == Expr::Move && !e->args.empty() && e->args[0] &&
        (e->args[0]->kind != Expr::Name || e->args[0]->text.find('.') != std::string::npos)) {
        return false;
    }
    for (const auto& a : e->args) {
        if (!parsed_expr_is_standalone_safe(a.get())) {
            return false;
        }
    }
    for (const auto& arm : e->arms) {
        if (!arm) {
            continue;
        }
        if (arm->guard || !arm->payload_patterns.empty() || arm->is_struct_pattern) {
            return false;
        }
        if (e->text != "if" && (!match_arm_expr_is_simple(arm->expr.get()) ||
                                !match_arm_stmt_is_simple(arm->body.get()))) {
            return false;
        }
        if (!parsed_expr_is_standalone_safe(arm->guard.get()) ||
            !parsed_expr_is_standalone_safe(arm->expr.get()) ||
            !parsed_stmt_is_standalone_safe(arm->body.get())) {
            return false;
        }
    }
    return true;
}

bool parsed_stmt_is_standalone_safe(const Stmt* s) {
    if (!s) {
        return true;
    }
    if (s->for_in || s->kind == Stmt::ConstFor || s->const_for) {
        return false;
    }
    if (!parsed_stmt_is_standalone_safe(s->init.get()) ||
        !parsed_expr_is_standalone_safe(s->condition.get()) ||
        !parsed_expr_is_standalone_safe(s->place.get()) ||
        !parsed_expr_is_standalone_safe(s->expr.get()) ||
        !parsed_stmt_is_standalone_safe(s->body.get()) ||
        !parsed_stmt_is_standalone_safe(s->otherwise.get()) ||
        !parsed_stmt_is_standalone_safe(s->increment.get())) {
        return false;
    }
    for (const auto& ch : s->statements) {
        if (!parsed_stmt_is_standalone_safe(ch.get())) {
            return false;
        }
    }
    return true;
}

bool is_primitive_scalar_name(std::string_view name) {
    return name == "bool" || name == "char" || name == "i8" || name == "i16" || name == "i32" ||
           name == "i64" || name == "i128" || name == "isize" || name == "u8" || name == "u16" ||
           name == "u32" || name == "u64" || name == "u128" || name == "usize" || name == "f32" ||
           name == "f64";
}

bool is_simple_primitive_alias(const TypeAlias& alias) {
    return alias.generics.empty() && !alias.placeholder && !alias.poisoned &&
           alias.target.form == Type::Named && !alias.target.args &&
           is_primitive_scalar_name(alias.target.name.str());
}

bool decl_type_needs_cross_unit_alias(const Program& program, const Unit& unit, const Type& t) {
    if (t.element && decl_type_needs_cross_unit_alias(program, unit, *t.element)) {
        return true;
    }
    if (t.error && decl_type_needs_cross_unit_alias(program, unit, *t.error)) {
        return true;
    }
    if (t.params) {
        for (const auto& p : *t.params) {
            if (decl_type_needs_cross_unit_alias(program, unit, p)) {
                return true;
            }
        }
    }
    if (t.args) {
        for (const auto& a : *t.args) {
            if (decl_type_needs_cross_unit_alias(program, unit, a.type)) {
                return true;
            }
        }
    }
    if (t.form != Type::Named) {
        return false;
    }
    const std::string_view name = t.name.str();
    if (const auto sym = unit.imported_symbols.find(std::string(name));
        sym != unit.imported_symbols.end() && sym->second.kind == Unit::ImportedSymbol::Alias) {
        return true;
    }
    if (const auto dot = name.rfind('.'); dot != std::string_view::npos) {
        const std::string_view prefix = name.substr(0, dot);
        const std::string_view member = name.substr(dot + 1);
        size_t target_unit = SIZE_MAX;
        if (const auto imp = unit.imports.find(std::string(prefix)); imp != unit.imports.end()) {
            target_unit = imp->second;
        } else if (const auto path = unit.import_paths.find(std::string(prefix));
                   path != unit.import_paths.end()) {
            target_unit = path->second;
        }
        if (target_unit < program.units.size()) {
            const auto& target = *program.units[target_unit];
            for (const auto& a : target.module.aliases) {
                if (a.name == member) {
                    return true;
                }
            }
            if (const auto re = target.imported_symbols.find(std::string(member));
                re != target.imported_symbols.end() && re->second.reexported &&
                re->second.kind == Unit::ImportedSymbol::Alias) {
                return true;
            }
        }
    }
    return false;
}

bool is_valid_standalone_const(const Module& mod, const Constant& c) {
    if (!c.expr || !is_simple_const_expr(c.expr.get()) || c.type.form != Type::Named ||
        c.type.args) {
        return false;
    }
    std::string_view target_name = c.type.name.str();
    if (!is_primitive_scalar_name(target_name)) {
        bool found = false;
        for (const auto& a : mod.aliases) {
            if (a.name == target_name && is_simple_primitive_alias(a)) {
                target_name = a.target.name.str();
                found = true;
                break;
            }
        }
        if (!found) {
            return false;
        }
    }
    const Expr* inner = c.expr.get();
    bool neg = false;
    if (inner->kind == Expr::Unary && inner->text == "-" && inner->args.size() == 1 &&
        inner->args[0]) {
        neg = true;
        inner = inner->args[0].get();
    }
    if (target_name == "bool") {
        return !neg && inner->kind == Expr::Boolean;
    }
    if (target_name == "char") {
        if (neg || inner->kind != Expr::Integer || inner->literal != Expr::Literal::Char) {
            return false;
        }
        Wide val = 0;
        return parse_wide(inner->text, val) && val >= Wide{0} && val <= Wide{0x10FFFF} &&
               !(val >= Wide{0xD800} && val <= Wide{0xDFFF});
    }
    if (target_name == "f32" || target_name == "f64") {
        if (inner->kind != Expr::Float) {
            return false;
        }
        double fv = 0.0;
        bool overflow = false;
        if (!parse_float_text(inner->text, fv, overflow) || overflow) {
            return false;
        }
        if (target_name == "f32" && std::fabs(fv) > static_cast<double>(FLT_MAX)) {
            return false;
        }
        return true;
    }
    if (inner->kind != Expr::Integer) {
        return false;
    }
    if (inner->literal != Expr::Literal::Number &&
        !(inner->literal == Expr::Literal::Byte && !neg && target_name == "u8")) {
        return false;
    }
    Wide val = 0;
    if (!parse_wide(inner->text, val)) {
        return false;
    }
    if (neg) {
        val = -val;
    }
    const Type resolved{TypeName(target_name)};
    return resolved.integer() && val >= minimum(resolved) && val <= maximum(resolved);
}

bool can_rehydrate_standalone(const Program& program, const CxfTables& tables,
                              const std::vector<ParsedTypesUnit>& types_units,
                              const std::vector<ParsedBodiesUnit>& bodies_units,
                              const ProgramLookup& lookup_tables) {
    if (tables.unsupported_units != 0 || tables.unsupported_bodies != 0 || tables.diag_count != 0) {
        return false;
    }
    for (size_t u = 0; u < program.units.size(); ++u) {
        const auto& unit = *program.units[u];
        const auto& pt = types_units[u];
        const auto& pb = bodies_units[u];
        if (pt.unsupported || pt.tailed || pb.unsupported) {
            return false;
        }
        if (!unit.module.interfaces.empty() || !unit.module.conformances.empty() ||
            !unit.module.associated_definitions.empty()) {
            return false;
        }
        for (const auto& a : unit.module.aliases) {
            if (!is_simple_primitive_alias(a)) {
                return false;
            }
        }
        if (pt.structs.size() != unit.module.structures.size() ||
            pt.enums.size() != unit.module.enumerations.size()) {
            return false;
        }
        for (size_t i = 0; i < pt.structs.size(); ++i) {
            const auto& ps = pt.structs[i];
            const auto& s = unit.module.structures[i];
            if (s.c_enum || ps.borrows || ps.poisoned || ps.placeholder || ps.fields_poisoned ||
                !ps.has_fields || ps.name != s.name || ps.fields.size() != s.fields.size()) {
                return false;
            }
            if (!program.target &&
                (s.c_union || layout::packed_cap(s.annotations) != 0 || layout::has_bitfields(s))) {
                return false;
            }
            for (const auto& pf : ps.fields) {
                if (!is_simple_type_name(pf.type_name)) {
                    return false;
                }
            }
        }
        for (size_t i = 0; i < pt.enums.size(); ++i) {
            const auto& pe = pt.enums[i];
            const auto& e = unit.module.enumerations[i];
            if (e.has_backing_int() || pe.borrows || pe.poisoned || pe.placeholder ||
                pe.fields_poisoned || !pe.has_fields || pe.name != e.name ||
                pe.variants.size() != e.variants.size()) {
                return false;
            }
            for (size_t vi = 0; vi < pe.variants.size(); ++vi) {
                if (e.variants[vi].inactive || !e.variants[vi].target_conditions.empty()) {
                    return false;
                }
                for (const auto& pf : pe.variants[vi].fields) {
                    if (!is_simple_type_name(pf.type_name)) {
                        return false;
                    }
                }
            }
        }
        for (const auto& pf : pt.fns) {
            if (pf.poisoned || pf.placeholder || pf.sig_poisoned || !pf.has_sig) {
                return false;
            }
            size_t borrowed_params = 0;
            for (const auto& p : pf.params) {
                if (!is_simple_type_name(p.type_name)) {
                    return false;
                }
                if (contains_borrow_type_text(p.type_name)) {
                    ++borrowed_params;
                }
            }
            if (!is_simple_type_name(pf.result_type) ||
                pf.result_type.find('&') != std::string_view::npos) {
                return false;
            }
            if (contains_borrow_type_text(pf.result_type)) {
                if (borrowed_params > 1) {
                    return false;
                }
                if (borrowed_params == 0 && pf.result_type != "StringView" &&
                    pf.result_type != "std.string.view.StringView") {
                    return false;
                }
            }
        }
        for (const auto& pst : pt.storages) {
            if (pst.poisoned || !is_simple_type_name(pst.type_name)) {
                return false;
            }
        }
        for (const auto& c : unit.module.constants) {
            if (!is_simple_type_name(c.type.name.str()) ||
                !is_valid_standalone_const(unit.module, c) ||
                decl_type_needs_cross_unit_alias(program, unit, c.type)) {
                return false;
            }
        }
        for (const auto& g : unit.module.globals) {
            if (g.is_static || (g.c_extern && !is_simple_const_expr(g.initializer.get())) ||
                decl_type_needs_cross_unit_alias(program, unit, g.type)) {
                return false;
            }
        }
        size_t bi = 0;
        for (const auto& f : unit.module.functions) {
            if (f.async_function || f.const_fn || f.test || f.bench || f.default_body_template ||
                f.builtin || f.closure || !f.borrow_from.empty() || !f.borrow_from_more.empty()) {
                return false;
            }
            for (const auto& p : f.parameters) {
                if (p.params) {
                    return false;
                }
            }
            while (bi < pb.bodies.size() && pb.bodies[bi].name != f.name) {
                ++bi;
            }
            if (bi >= pb.bodies.size()) {
                return false;
            }
            const auto& body = pb.bodies[bi++];
            if (f.summary_skipped || f.lazy_body.end != 0) {
                continue;
            }
            if (body.status != ParsedBody::Status::Checked || body.roots.size() != 1) {
                return false;
            }
            if (!parsed_stmt_is_standalone_safe(f.body.get())) {
                return false;
            }
        }
        for (const auto& node : pb.nodes) {
            if (!is_simple_type_name(node.type_name)) {
                return false;
            }
            if (!node.is_stmt) {
                if (node.kind == Expr::Try || node.kind == Expr::Await ||
                    node.kind == Expr::MethodCall || node.kind == Expr::PointerMethod) {
                    return false;
                }
                if ((node.kind == Expr::Float || node.kind == Expr::Integer) &&
                    (node.type_name == "f16" || node.type_name == "bf16")) {
                    return false;
                }
                if (node.kind == Expr::Float && node.type_name == "f32") {
                    double fv = 0.0;
                    bool overflow = false;
                    if (parse_float_text(node.text, fv, overflow) &&
                        (overflow || std::fabs(fv) > static_cast<double>(FLT_MAX))) {
                        return false;
                    }
                }
                if (node.kind == Expr::Match &&
                    (node.type_name.ends_with('?') || node.type_name.starts_with("Result<"))) {
                    return false;
                }
                if (node.kind == Expr::Call) {
                    if (const auto* callee = lookup_tables.find_function(program, u, node.text)) {
                        if (!callee->generics.empty()) {
                            return false;
                        }
                    } else {
                        return false;
                    }
                }
            }
        }
        // Guard exponential nested Result<...> expansion (D-C295) by letting C++ check() enforce
        // charge_nominal_results / charge_value_results budgets when nested result count is high.
        bool any_result = false;
        for (const auto& ps : pt.structs) {
            for (const auto& pf : ps.fields) {
                if (pf.type_name.find("Result<") != std::string_view::npos) {
                    any_result = true;
                    break;
                }
            }
        }
        for (const auto& pe : pt.enums) {
            for (const auto& pv : pe.variants) {
                for (const auto& pf : pv.fields) {
                    if (pf.type_name.find("Result<") != std::string_view::npos) {
                        any_result = true;
                        break;
                    }
                }
            }
        }
        if (any_result) {
            std::unordered_map<std::string_view, uint64_t> res_counts;
            auto lookup_count = [&](std::string_view type_name) -> uint64_t {
                uint64_t c = type_name.find("Result<") != std::string_view::npos ? 1ULL : 0ULL;
                if (const auto dot = type_name.rfind('.'); dot != std::string_view::npos) {
                    type_name = type_name.substr(dot + 1);
                }
                if (const auto it = res_counts.find(type_name); it != res_counts.end()) {
                    c += it->second;
                }
                return c;
            };
            for (int pass = 0; pass < 32; ++pass) {
                bool changed = false;
                for (const auto& ps : pt.structs) {
                    uint64_t total = 0;
                    for (const auto& pf : ps.fields) {
                        total += lookup_count(pf.type_name);
                        if (total > 4096) {
                            return false;
                        }
                    }
                    auto& slot = res_counts[ps.name];
                    if (total > slot) {
                        slot = total;
                        changed = true;
                    }
                }
                for (const auto& pe : pt.enums) {
                    uint64_t total = 0;
                    for (const auto& pv : pe.variants) {
                        for (const auto& pf : pv.fields) {
                            total += lookup_count(pf.type_name);
                            if (total > 4096) {
                                return false;
                            }
                        }
                    }
                    auto& slot = res_counts[pe.name];
                    if (total > slot) {
                        slot = total;
                        changed = true;
                    }
                }
                if (!changed) {
                    break;
                }
            }
        }
    }
    return true;
}

void clear_seeded_literal(Expr& expr) {
    expr.type = Type{};
    expr.constant.reset();
    expr.floating_constant.reset();
    if (expr.kind == Expr::Unary && expr.text == "-" && expr.args.size() == 1 && expr.args[0]) {
        clear_seeded_literal(*expr.args[0]);
    }
}

struct StandaloneDeclSnapshot {
    struct StructSave {
        std::string module_name;
        Type type;
        std::vector<GenericParam> generics;
        Function* destructor = nullptr;
        std::vector<Type> field_types;
    };
    struct EnumSave {
        std::string module_name;
        Type type;
        std::vector<GenericParam> generics;
        Function* destructor = nullptr;
        std::vector<std::vector<Type>> variant_field_types;
    };
    struct ConstSave {
        std::string link_name;
        Type type;
    };
    struct GlobalSave {
        std::string link_name;
        Type type;
        size_t unit = 0;
        bool dllimport = false;
    };
    struct FnSave {
        std::string link_name;
        std::vector<GenericParam> generics;
        std::vector<Type> param_types;
        Type result;
        std::optional<size_t> borrow_source;
        bool never_result = false;
        bool receiver = false;
    };
    struct UnitSave {
        std::vector<StructSave> structs;
        std::vector<EnumSave> enums;
        std::vector<ConstSave> consts;
        std::vector<GlobalSave> globals;
        std::vector<FnSave> fns;
    };

    std::vector<UnitSave> units;
    size_t tuple_count = 0;
    size_t result_count = 0;
    bool active = false;
    bool had_structures = false;
    bool had_enumerations = false;
    bool had_layouts = false;
    bool had_contains_array = false;
    bool had_depths = false;
    bool traits_final = false;

    void capture(const Program& program) {
        active = true;
        had_structures = (program.structures != nullptr);
        had_enumerations = (program.enumerations != nullptr);
        had_layouts = (program.nominal_layouts != nullptr);
        had_contains_array = (program.nominal_contains_array != nullptr);
        had_depths = (program.nominal_depths != nullptr);
        traits_final = program.traits_final;
        tuple_count = program.tuple_structures.size();
        result_count = program.result_shapes.size();
        units.resize(program.units.size());
        for (size_t u = 0; u < program.units.size(); ++u) {
            const auto& m = program.units[u]->module;
            auto& us = units[u];
            us.structs.reserve(m.structures.size());
            for (const auto& s : m.structures) {
                StructSave ss{s.module_name, s.type, s.generics, s.destructor, {}};
                ss.field_types.reserve(s.fields.size());
                for (const auto& f : s.fields) {
                    ss.field_types.push_back(f.type);
                }
                us.structs.push_back(std::move(ss));
            }
            us.enums.reserve(m.enumerations.size());
            for (const auto& e : m.enumerations) {
                EnumSave es{e.module_name, e.type, e.generics, e.destructor, {}};
                es.variant_field_types.reserve(e.variants.size());
                for (const auto& v : e.variants) {
                    std::vector<Type> ftypes;
                    ftypes.reserve(v.fields.size());
                    for (const auto& f : v.fields) {
                        ftypes.push_back(f.type);
                    }
                    es.variant_field_types.push_back(std::move(ftypes));
                }
                us.enums.push_back(std::move(es));
            }
            us.consts.reserve(m.constants.size());
            for (const auto& c : m.constants) {
                us.consts.push_back({c.link_name, c.type});
            }
            us.globals.reserve(m.globals.size());
            for (const auto& g : m.globals) {
                us.globals.push_back({g.link_name, g.type, g.unit, g.dllimport});
            }
            us.fns.reserve(m.functions.size());
            for (const auto& f : m.functions) {
                FnSave fs{f.link_name,     f.generics,     {},        f.result,
                          f.borrow_source, f.never_result, f.receiver};
                fs.param_types.reserve(f.parameters.size());
                for (const auto& p : f.parameters) {
                    fs.param_types.push_back(p.type);
                }
                us.fns.push_back(std::move(fs));
            }
        }
    }

    void restore(Program& program) {
        if (!active) {
            return;
        }
        for (size_t u = 0; u < program.units.size() && u < units.size(); ++u) {
            auto& m = program.units[u]->module;
            auto& us = units[u];
            for (size_t i = 0; i < m.structures.size() && i < us.structs.size(); ++i) {
                auto& s = m.structures[i];
                auto& ss = us.structs[i];
                s.module_name = std::move(ss.module_name);
                s.type = std::move(ss.type);
                s.generics = std::move(ss.generics);
                s.destructor = ss.destructor;
                for (size_t fi = 0; fi < s.fields.size() && fi < ss.field_types.size(); ++fi) {
                    s.fields[fi].type = std::move(ss.field_types[fi]);
                }
            }
            for (size_t i = 0; i < m.enumerations.size() && i < us.enums.size(); ++i) {
                auto& e = m.enumerations[i];
                auto& es = us.enums[i];
                e.module_name = std::move(es.module_name);
                e.type = std::move(es.type);
                e.generics = std::move(es.generics);
                e.destructor = es.destructor;
                for (size_t vi = 0; vi < e.variants.size() && vi < es.variant_field_types.size();
                     ++vi) {
                    auto& v = e.variants[vi];
                    auto& vf = es.variant_field_types[vi];
                    for (size_t fi = 0; fi < v.fields.size() && fi < vf.size(); ++fi) {
                        v.fields[fi].type = std::move(vf[fi]);
                    }
                }
            }
            for (size_t i = 0; i < m.constants.size() && i < us.consts.size(); ++i) {
                m.constants[i].link_name = std::move(us.consts[i].link_name);
                m.constants[i].type = std::move(us.consts[i].type);
                if (m.constants[i].expr) {
                    clear_seeded_literal(*m.constants[i].expr);
                }
            }
            for (size_t i = 0; i < m.globals.size() && i < us.globals.size(); ++i) {
                m.globals[i].link_name = std::move(us.globals[i].link_name);
                m.globals[i].type = std::move(us.globals[i].type);
                m.globals[i].unit = us.globals[i].unit;
                m.globals[i].dllimport = us.globals[i].dllimport;
                if (m.globals[i].initializer) {
                    clear_seeded_literal(*m.globals[i].initializer);
                }
            }
            for (size_t i = 0; i < m.aliases.size(); ++i) {
                m.aliases[i].resolved.reset();
            }
            m.alias_index.reset();
            for (size_t i = 0; i < m.functions.size() && i < us.fns.size(); ++i) {
                auto& f = m.functions[i];
                auto& fs = us.fns[i];
                f.link_name = std::move(fs.link_name);
                f.generics = std::move(fs.generics);
                for (size_t pi = 0; pi < f.parameters.size() && pi < fs.param_types.size(); ++pi) {
                    f.parameters[pi].type = std::move(fs.param_types[pi]);
                }
                f.result = std::move(fs.result);
                f.borrow_source = fs.borrow_source;
                f.never_result = fs.never_result;
                f.receiver = fs.receiver;
            }
        }
        if (!had_structures) {
            program.structures.reset();
        }
        if (!had_enumerations) {
            program.enumerations.reset();
        }
        if (!had_layouts) {
            program.nominal_layouts.reset();
        }
        if (!had_contains_array) {
            program.nominal_contains_array.reset();
        }
        if (!had_depths) {
            program.nominal_depths.reset();
        }
        program.interface_surfaces.reset();
        program.deep_interface_hashes.reset();
        if (program.tuple_structures.size() > tuple_count) {
            program.tuple_structures.resize(tuple_count);
        }
        if (program.result_shapes.size() > result_count) {
            program.result_shapes.resize(result_count);
        }
        program.traits_final = traits_final;
        program.phases_complete = false;
    }
};

} // namespace

// Pre-check aligned with `can_rehydrate_standalone()`: non-standalone `--frontend=crux` builds
// use this to skip the redundant `cx.check` + `cx.import` round-trip when C++ `check()` owns the
// program, unless `CRUX_INTERNAL_FORCE_CX_TABLES=1` explicitly exercises the overlay path.
bool can_potentially_rehydrate_standalone(const Program& program) {
    for (const auto& uptr : program.units) {
        if (!uptr) {
            return false;
        }
        const auto& mod = uptr->module;
        if (!mod.interfaces.empty() || !mod.conformances.empty() ||
            !mod.associated_definitions.empty()) {
            return false;
        }
        for (const auto& a : mod.aliases) {
            if (!is_simple_primitive_alias(a)) {
                return false;
            }
        }
        for (const auto& s : mod.structures) {
            if (s.c_enum || !s.generics.empty()) {
                return false;
            }
            if (!program.target &&
                (s.c_union || layout::packed_cap(s.annotations) != 0 || layout::has_bitfields(s))) {
                return false;
            }
        }
        for (const auto& e : mod.enumerations) {
            if (e.has_backing_int() || !e.generics.empty()) {
                return false;
            }
            for (const auto& v : e.variants) {
                if (v.inactive || !v.target_conditions.empty()) {
                    return false;
                }
            }
        }
        for (const auto& c : mod.constants) {
            if (!is_simple_type_name(c.type.name.str()) || !is_valid_standalone_const(mod, c) ||
                decl_type_needs_cross_unit_alias(program, *uptr, c.type)) {
                return false;
            }
        }
        for (const auto& g : mod.globals) {
            if (g.is_static || (g.c_extern && !is_simple_const_expr(g.initializer.get())) ||
                decl_type_needs_cross_unit_alias(program, *uptr, g.type)) {
                return false;
            }
        }
        for (const auto& f : mod.functions) {
            if (!f.generics.empty() || f.async_function || f.generator || f.const_fn || f.test ||
                f.bench || f.default_body_template || f.builtin || f.closure ||
                !f.borrow_from.empty() || !f.borrow_from_more.empty()) {
                return false;
            }
            for (const auto& p : f.parameters) {
                if (p.params) {
                    return false;
                }
            }
            if (!f.summary_skipped && f.lazy_body.end == 0 &&
                !parsed_stmt_is_standalone_safe(f.body.get())) {
                return false;
            }
        }
    }
    return true;
}

bool import_program_from_tables(Program& program, const CxfTables& tables, std::string& error) {
    if (!validate_tables(tables, program.units.size(), error)) {
        return false;
    }
    const bool had_phases = program.phases_complete;
    std::vector<ParsedTypesUnit> types_units;
    std::deque<std::string> types_scratch;
    const std::string_view types_dump(reinterpret_cast<const char*>(tables.types_dump),
                                      static_cast<size_t>(tables.types_dump_len));
    if (!parse_types_dump(types_dump, tables.unit_count, types_units, types_scratch, error)) {
        return false;
    }
    std::vector<ParsedBodiesUnit> bodies_units;
    const std::string_view bodies_dump(reinterpret_cast<const char*>(tables.bodies_dump),
                                       static_cast<size_t>(tables.bodies_dump_len));
    if (!parse_bodies_dump(bodies_dump, tables.unit_count, bodies_units, error)) {
        return false;
    }

    ProgramLookup lookup_tables(program);
    if (!had_phases &&
        !can_rehydrate_standalone(program, tables, types_units, bodies_units, lookup_tables)) {
        // Standalone Crux build cannot cover this program cleanly yet (generics/interfaces/traits
        // /diagnostics/unsupported construct): leave Program unmutated so C++ check() runs clean.
        return true;
    }

    StandaloneDeclSnapshot decl_snapshot;
    if (!had_phases) {
        decl_snapshot.capture(program);
    }

    ensure_nominal_maps(program);
    // Register existing nominals under canonical `module.Name` so TypeRehydrator sees them before
    // resolving fields/signatures (standalone mode without C++ check()).
    for (const auto& uptr : program.units) {
        for (auto& s : uptr->module.structures) {
            if (s.module_name.empty()) {
                s.module_name = uptr->module.name;
            }
            if (s.type.name == "void" || s.type.name.empty()) {
                s.type.form = Type::Named;
                s.type.name = TypeName(s.module_name + "." + s.name);
            }
            init_generic_params(s.generics);
            program.structures->try_emplace(s.type.name.str(), &s);
        }
        for (auto& e : uptr->module.enumerations) {
            if (e.module_name.empty()) {
                e.module_name = uptr->module.name;
            }
            if (e.type.name == "void" || e.type.name.empty()) {
                e.type.form = Type::Named;
                e.type.name = TypeName(e.module_name + "." + e.name);
            }
            init_generic_params(e.generics);
            program.enumerations->try_emplace(e.type.name.str(), &e);
        }
        if (!had_phases) {
            for (auto& f : uptr->module.functions) {
                init_generic_params(f.generics);
                if (!f.destructor_target.empty()) {
                    const std::string qname = uptr->module.name + "." + f.destructor_target;
                    if (const auto sf = program.structures->find(qname);
                        sf != program.structures->end() && sf->second && !sf->second->destructor) {
                        sf->second->destructor = &f;
                    } else if (const auto ef = program.enumerations->find(qname);
                               ef != program.enumerations->end() && ef->second &&
                               !ef->second->destructor) {
                        ef->second->destructor = &f;
                    }
                }
                if (f.link_name.empty()) {
                    if (f.c_abi != Function::CAbi::None && f.c_abi != Function::CAbi::Local) {
                        f.link_name = f.name;
                    } else {
                        f.link_name = "crux_fn_" + uptr->module.name + '$' + f.name;
                    }
                }
            }
        }
    }

    TypeRehydrator types(program, tables);

    if (!had_phases) {
        for (const auto& uptr : program.units) {
            if (!uptr->module.aliases.empty()) {
                uptr->module.alias_index = std::make_unique<StringUnorderedMap<size_t>>();
                uptr->module.alias_index->reserve(uptr->module.aliases.size());
                for (size_t ai = 0; ai < uptr->module.aliases.size(); ++ai) {
                    auto& alias = uptr->module.aliases[ai];
                    (*uptr->module.alias_index)[alias.name] = ai;
                    if (is_simple_primitive_alias(alias)) {
                        alias.resolved = types.from_name(alias.target.name.str());
                    }
                }
            }
            const auto resolve_decl_type = [&](const Type& parsed) -> Type {
                std::string_view tname = parsed.name.str();
                if (parsed.form == Type::Named && uptr->module.alias_index) {
                    if (const auto ait = uptr->module.alias_index->find(tname);
                        ait != uptr->module.alias_index->end()) {
                        const auto& alias = uptr->module.aliases[ait->second];
                        if (alias.resolved) {
                            Type out = *alias.resolved;
                            out.spelling = alias.name;
                            return out;
                        }
                    }
                }
                return preserve_type_metadata(parsed, types.from_name(tname));
            };
            for (auto& c : uptr->module.constants) {
                if (c.link_name.empty()) {
                    c.link_name = "crux_const_" + uptr->module.name + '$' + c.name;
                }
                c.type = resolve_decl_type(c.type);
                if (c.expr) {
                    seed_literal_expr(*c.expr, c.type);
                }
            }
            for (auto& g : uptr->module.globals) {
                if (g.is_static && g.link_name.empty()) {
                    g.link_name = "crux_static_" + uptr->module.name + '$' + g.name;
                }
                g.type = resolve_decl_type(g.type);
                if (g.initializer) {
                    seed_literal_expr(*g.initializer, g.type);
                }
            }
        }
    }

    // 1. Eager declaration rehydration (structs, enums, fields, variants, functions, globals).
    for (size_t u = 0; u < program.units.size(); ++u) {
        auto& unit = *program.units[u];
        const auto& pt = types_units[u];
        if (!pt.unsupported) {
            // Structures
            for (size_t i = 0; i < unit.module.structures.size() && i < pt.structs.size(); ++i) {
                auto& s = unit.module.structures[i];
                const auto& ps = pt.structs[i];
                if (s.name != ps.name || ps.placeholder || ps.poisoned) {
                    continue;
                }
                s.module_name = unit.module.name;
                s.type.form = Type::Named;
                s.type.name = TypeName(std::string(ps.type_name));
                ensure_traits(s, ps.borrows, ps.linear, had_phases);
                (*program.structures)[std::string(ps.type_name)] = &s;
                if (ps.has_fields && !ps.fields_poisoned && ps.fields.size() == s.fields.size()) {
                    for (size_t fi = 0; fi < s.fields.size(); ++fi) {
                        if (s.fields[fi].name == ps.fields[fi].name) {
                            s.fields[fi].type = preserve_type_metadata(
                                s.fields[fi].type,
                                types.from_name(ps.fields[fi].type_name, &s.generics));
                        }
                    }
                }
            }
            // Enumerations
            for (size_t i = 0; i < unit.module.enumerations.size() && i < pt.enums.size(); ++i) {
                auto& e = unit.module.enumerations[i];
                const auto& pe = pt.enums[i];
                if (e.name != pe.name || pe.placeholder || pe.poisoned) {
                    continue;
                }
                e.module_name = unit.module.name;
                e.type.form = Type::Named;
                e.type.name = TypeName(std::string(pe.type_name));
                ensure_traits(e, pe.borrows, pe.linear, had_phases);
                (*program.enumerations)[std::string(pe.type_name)] = &e;
                if (pe.has_fields && !pe.fields_poisoned &&
                    pe.variants.size() == e.variants.size()) {
                    for (size_t vi = 0; vi < e.variants.size(); ++vi) {
                        auto& v = e.variants[vi];
                        const auto& pv = pe.variants[vi];
                        if (v.name == pv.name && v.fields.size() == pv.fields.size()) {
                            for (size_t fi = 0; fi < v.fields.size(); ++fi) {
                                if (v.fields[fi].name == pv.fields[fi].name) {
                                    v.fields[fi].type = preserve_type_metadata(
                                        v.fields[fi].type,
                                        types.from_name(pv.fields[fi].type_name, &e.generics));
                                }
                            }
                        }
                    }
                }
            }
            // Globals (extern C / static)
            size_t st_idx = 0;
            for (auto& g : unit.module.globals) {
                if (!g.c_extern && !g.is_static) {
                    continue;
                }
                if (st_idx >= pt.storages.size()) {
                    break;
                }
                const auto& ps = pt.storages[st_idx++];
                if (ps.name == g.name && !ps.poisoned) {
                    g.link_name = std::string(ps.link_name);
                    g.type = preserve_type_metadata(g.type, types.from_name(ps.type_name));
                    g.dllimport = ps.dllimport;
                    g.unit = u;
                }
            }
            // Functions (link names & signatures from crux-types-3)
            size_t fn_idx = 0;
            for (auto& f : unit.module.functions) {
                if (f.default_body_template) {
                    continue;
                }
                if (fn_idx >= pt.fns.size()) {
                    break;
                }
                const auto& pf = pt.fns[fn_idx++];
                if (pf.name != f.name || pf.placeholder || pf.poisoned) {
                    continue;
                }
                if (!pf.link_name.empty()) {
                    f.link_name = std::string(pf.link_name);
                }
                if (pf.has_sig && !pf.sig_poisoned && pf.params.size() == f.parameters.size()) {
                    for (size_t pi = 0; pi < f.parameters.size(); ++pi) {
                        if (f.parameters[pi].name == pf.params[pi].name) {
                            f.parameters[pi].type = preserve_type_metadata(
                                f.parameters[pi].type,
                                types.from_name(pf.params[pi].type_name, &f.generics));
                        }
                    }
                    f.result = preserve_type_metadata(f.result,
                                                      types.from_name(pf.result_type, &f.generics));
                    f.never_result = pf.never;
                }
            }
        }
    }

    // Also overlay exact TypeIds from `CxfTables` structured function records (`fn_param_types` /
    // `fn_results`), which preserve full `types::Table` structure without string re-parsing.
    std::vector<size_t> unit_fn_cursor(program.units.size(), 0);
    for (uint32_t k = 0; k < tables.fn_count; ++k) {
        const uint32_t u = tables.fn_units[k];
        const auto fname = str_at(tables, tables.fn_name_offs[k], tables.fn_name_lens[k]);
        auto& fns = program.units[u]->module.functions;
        size_t& cur = unit_fn_cursor[u];
        while (cur < fns.size() && (fns[cur].default_body_template || fns[cur].name != fname)) {
            ++cur;
        }
        if (cur >= fns.size()) {
            continue;
        }
        auto& f = fns[cur++];
        const uint32_t tp_first = tables.fn_tparam_firsts[k];
        const uint32_t tp_count = tables.fn_tparam_counts[k];
        if (tp_count > 0 && (f.generics.empty() || f.generics.size() == tp_count)) {
            if (f.generics.empty()) {
                f.generics.resize(tp_count);
            }
            for (uint32_t ti = 0; ti < tp_count; ++ti) {
                auto& gp = f.generics[ti];
                const uint32_t tidx = tp_first + ti;
                const auto tp_name =
                    str_at(tables, tables.tparam_name_offs[tidx], tables.tparam_name_lens[tidx]);
                const uint32_t shape = tables.tparam_shapes[tidx];
                if (gp.name.empty()) {
                    gp.name = std::string(tp_name);
                }
                gp.ref = (shape & 1u) != 0;
                if ((shape & 2u) != 0 && !gp.const_type) {
                    gp.const_type = canonical_type("usize");
                }
                gp.linear = (shape & 4u) != 0;
                const uint32_t marks = (shape >> 8) & 0xffu;
                gp.copy_bound = gp.copy_bound || ((marks & 1u) != 0);
                gp.plain_bound = gp.plain_bound || ((marks & 2u) != 0);
                gp.share_bound = gp.share_bound || ((marks & 4u) != 0);
                gp.transfer_bound = gp.transfer_bound || ((marks & 8u) != 0);
                if (!gp.const_type) {
                    if (!had_phases || gp.type.form != Type::Parameter || !gp.type.traits) {
                        gp.type.form = Type::Parameter;
                        gp.type.name = TypeName(gp.name);
                        gp.type.traits = std::make_shared<TypeTraits>();
                    }
                    gp.type.traits->copyable =
                        gp.type.traits->copyable || gp.copy_bound || gp.plain_bound;
                    gp.type.traits->borrows = gp.type.traits->borrows || gp.ref;
                }
            }
        }
        if (tables.fn_param_counts[k] != UINT32_MAX &&
            tables.fn_param_counts[k] == f.parameters.size()) {
            const uint32_t first = tables.fn_param_firsts[k];
            for (uint32_t pi = 0; pi < tables.fn_param_counts[k]; ++pi) {
                const Type pt = types.from_id(tables.fn_param_types[first + pi], &f.generics);
                if (!pt.name.empty()) {
                    f.parameters[pi].type = preserve_type_metadata(f.parameters[pi].type, pt);
                }
            }
            if (tables.fn_results[k] != 0) {
                f.result = preserve_type_metadata(f.result,
                                                  types.from_id(tables.fn_results[k], &f.generics));
            }
            f.never_result = (tables.fn_nevers[k] != 0);
        }
    }

    if (!had_phases) {
        settle_program_traits(program);
        for (const auto& uptr : program.units) {
            for (auto& f : uptr->module.functions) {
                if (f.name.find('.') != std::string::npos) {
                    f.receiver = !f.parameters.empty() && f.parameters[0].name == "self";
                }
                if (!f.borrow_source && f.borrow_from.empty() && f.borrow_from_more.empty() &&
                    f.result.contains_borrow()) {
                    if (f.receiver && !f.parameters.empty() &&
                        f.parameters[0].type.contains_borrow()) {
                        f.borrow_source = 0;
                    } else {
                        for (size_t pi = 0; pi < f.parameters.size(); ++pi) {
                            if (f.parameters[pi].type.contains_borrow()) {
                                f.borrow_source = pi;
                                break;
                            }
                        }
                    }
                }
            }
        }
        if (!compute_nominal_layouts(program)) {
            decl_snapshot.restore(program);
            return true;
        }
    }
    for (const auto& uptr : program.units) {
        for (auto& f : uptr->module.functions) {
            if (!f.default_body_template && f.receiver_view_written && !f.placeholder &&
                !f.poisoned) {
                try {
                    resolve_receiver_view(*uptr->source, program, f);
                } catch (const Stop&) {
                    f.poisoned = true;
                }
            }
        }
    }
    if (!had_phases) {
        // P2 b4 / P3.7: evaluate incremental unit summaries once declarations + layouts are
        // rehydrated, skipping unchanged units' bodies cleanly. If any downstream stale unit had
        // lazy bodies parsed on demand (`lazy_parsed > 0`), restore pre-check declarations so
        // `rehydrate_hook` can re-run Crux checking on those newly parsed bodies cleanly.
        if (program.body_summaries && !program.body_summaries->used.empty()) {
            for (const size_t idx : program.order) {
                program.body_summaries->enter_unit(program, idx);
            }
            if (program.body_summaries->lazy_parsed > 0) {
                decl_snapshot.restore(program);
                return true;
            }
        }
    }

    // 2. Parallel per-unit body rehydration where Crux body checker succeeded; clean per-body
    // fallback for any punted body when `had_phases` is true.
    const size_t unit_count = program.units.size();
    for (size_t u = 0; u < unit_count; ++u) {
        ensure_arena(program.units[u]->module);
    }
    std::vector<std::vector<std::unique_ptr<Structure>>> worker_tuples(unit_count);
    std::vector<std::vector<std::unique_ptr<Enumeration>>> worker_results(unit_count);
    const size_t workers = unit_count >= 4 ? frontend_workers(unit_count) : 1;
    run_frontend_pool(workers, unit_count, [&](size_t u) {
        AstArenaScope arena_scope(program.units[u]->module.arena.get());
        const auto& pb = bodies_units[u];
        if (pb.unsupported) {
            return true;
        }
        TypeRehydrator unit_types(types, program);
        auto& fns = program.units[u]->module.functions;
        size_t bi = 0;
        for (auto& f : fns) {
            while (bi < pb.bodies.size() && pb.bodies[bi].name != f.name) {
                ++bi;
            }
            if (bi >= pb.bodies.size()) {
                break;
            }
            const auto& body = pb.bodies[bi++];
            if (f.summary_skipped || f.lazy_body.end != 0) {
                continue;
            }
            if (body.status != ParsedBody::Status::Checked || body.roots.size() != 1) {
                continue;
            }
            if (had_phases && f.body &&
                overlay_stmt(*f.body, body.roots[0], pb.nodes, unit_types, &f.generics)) {
                continue;
            }
            if (had_phases) {
                continue;
            }
            // Standalone rebuild from Crux's checked body tree (pre-check Program).
            const S saved_body = std::move(f.body);
            BodyBuilder builder{program,    *program.units[u],
                                u,          lookup_tables,
                                unit_types, &f.generics,
                                f.result,   &f,
                                {},         {},
                                {},         0,
                                {},         {}};
            builder.index_parsed_stmt(saved_body.get());
            builder.sort_parsed_exprs();
            builder.push_scope();
            for (auto& p : f.parameters) {
                p.symbol = builder.declare(p.name, p.mutable_binding, p.type);
            }
            f.body = builder.build_stmt(body.roots[0], pb.nodes, saved_body.get());
            builder.pop_scope();
        }
        worker_tuples[u] = unit_types.take_pending_tuples();
        worker_results[u] = unit_types.take_pending_results();
        return true;
    });

    bool added_nominals = false;
    for (auto& vec : worker_tuples) {
        for (auto& made : vec) {
            if (!made) {
                continue;
            }
            const std::string& name = made->name;
            if (const auto found = program.structures->find(name);
                found == program.structures->end()) {
                (*program.structures)[name] = made.get();
                program.tuple_structures.push_back(std::move(made));
                added_nominals = true;
            }
        }
    }
    for (auto& vec : worker_results) {
        for (auto& shape : vec) {
            if (!shape) {
                continue;
            }
            const std::string& name = shape->name;
            if (!program.enumerations) {
                program.enumerations = std::make_unique<StringUnorderedMap<Enumeration*>>();
            }
            if (const auto found = program.enumerations->find(name);
                found == program.enumerations->end()) {
                (*program.enumerations)[name] = shape.get();
                program.result_shapes.push_back(std::move(shape));
                added_nominals = true;
            }
        }
    }
    if (!had_phases && added_nominals) {
        settle_program_traits(program);
        if (!compute_nominal_layouts(program)) {
            decl_snapshot.restore(program);
            return true;
        }
    }

    program.traits_final = true;
    program.phases_complete = true;
    return true;
}

bool tables_selftest(bool (*prepare)(const Program&, std::string&)) {
    CxfSession* session = thread_session();
    if (!session || !prepare) {
        return false;
    }
    // 1. Standalone multi-module rehydration + lowering without C++ check():
    //    covers structs, tuples, constants, destructors, generic params, and binary expressions.
    Program program;
    auto u_app = std::make_unique<Unit>();
    auto src_app = std::make_unique<Source>();
    src_app->path = "app.cx";
    src_app->text = "module app;\nimport math;\nfn main(): i32 {\n"
                    "    return math::make_sum(19, 23) + math::classify(0);\n}\n";
    u_app->source = src_app.get();
    u_app->storage = std::move(src_app);
    {
        auto tokens = lex(*u_app->source);
        u_app->module = parse(*u_app->source, tokens);
    }

    auto u_math = std::make_unique<Unit>();
    auto src_math = std::make_unique<Source>();
    src_math->path = "math.cx";
    src_math->text = "module math;\n"
                     "pub const BIAS: i32 = 1;\n"
                     "pub struct Pair { pub x: i32; pub y: i32; }\n"
                     "pub struct Guard { pub v: i32; }\n"
                     "drop fn Guard(self: &mut Guard) { self.v = 0; }\n"
                     "pub fn id<T: Copy>(x: T): T { return x; }\n"
                     "pub fn classify(n: i32): i32 {\n"
                     "    match n {\n"
                     "        0 => { return 1; },\n"
                     "        _ => { return 2; },\n"
                     "    }\n"
                     "}\n"
                     "pub fn make_sum(a: i32, b: i32): i32 {\n"
                     "    let p = Pair { x: a, y: b };\n"
                     "    let t: (i32, i32) = (p.x, p.y);\n"
                     "    return t.0 + t.1 + BIAS;\n}\n";
    u_math->source = src_math.get();
    u_math->storage = std::move(src_math);
    {
        auto tokens = lex(*u_math->source);
        u_math->module = parse(*u_math->source, tokens);
    }

    u_app->imports["math"] = 1;
    u_app->import_paths["math"] = 1;

    program.units.push_back(std::move(u_app));
    program.units.push_back(std::move(u_math));
    program.order = {1, 0};

    std::string err;
    if (!prepare(program, err)) {
        return false;
    }
    CxfTables tables{};
    if (cxf_tables(session, &tables) != CxfTablesStatus_ok) {
        return false;
    }
    if (tables.checked_bodies < 4 || tables.unsupported_bodies != 0) {
        return false;
    }
    if (!import_program_from_tables(program, tables, err)) {
        return false;
    }
    // Verify generic params, tuple structures, and destructor traits were populated standalone.
    if (!program.structures ||
        program.structures->find("(i32, i32)") == program.structures->end()) {
        return false;
    }
    const auto guard_it = program.structures->find("math.Guard");
    if (guard_it == program.structures->end() || !guard_it->second ||
        !guard_it->second->type.traits || !guard_it->second->type.traits->destructor ||
        !guard_it->second->type.traits->cleanup) {
        return false;
    }
    bool verified_generic = false;
    for (const auto& f : program.units[1]->module.functions) {
        if (f.name == "id") {
            verified_generic = f.generics.size() == 1 && f.generics[0].copy_bound &&
                               f.generics[0].type.form == Type::Parameter &&
                               f.generics[0].type.copyable() && f.parameters.size() == 1 &&
                               f.parameters[0].type.copyable() && f.result.copyable();
        }
    }
    if (!verified_generic) {
        return false;
    }
#ifndef CRUX_FRONTEND_NO_CODEGEN
    settle_lowering_memos(program);
    const auto cgus = partition(program, false);
    if (cgus.cgus.size() < 2) {
        return false;
    }
    const auto ir0 = llvm_ir(program, cgus, 0, LoweringOptions{});
    const auto ir1 = llvm_ir(program, cgus, 1, LoweringOptions{});
    const std::string combined = ir0 + "\n" + ir1;
    if (ir0.find("define") == std::string::npos || ir1.find("define") == std::string::npos ||
        combined.find("crux_fn_app$main") == std::string::npos ||
        combined.find("crux_fn_math$make_sum") == std::string::npos ||
        combined.find("crux_fn_math$classify") == std::string::npos) {
        return false;
    }
#endif

    // 2. Boundary checks on `CxfTables` (every bad input must return false, never crash).
    auto must_reject = [&](const char*, auto mutate) {
        CxfTables bad = tables;
        mutate(bad);
        std::string msg;
        return !import_program_from_tables(program, bad, msg);
    };
    const uint32_t bad_uoff = UINT32_MAX;
    const uint8_t bad_kind = 99;
    const uint32_t bad_a = tables.type_count + 5;
    const uint32_t self_a = 1;
    const uint32_t bad_fn_unit = tables.unit_count;
    const uint32_t bad_fn_res = tables.type_count + 1;
    const std::string bad_types_dump = "crux-types-2\n";
    const std::string bad_bodies_dump = "crux-bodies-0\n";
    return must_reject("unit_count=0", [](CxfTables& t) { t.unit_count = 0; }) &&
           must_reject("types_dump=null", [](CxfTables& t) { t.types_dump = nullptr; }) &&
           must_reject("bodies_dump=null", [](CxfTables& t) { t.bodies_dump = nullptr; }) &&
           must_reject("unit_name_offs", [&](CxfTables& t) { t.unit_name_offs = &bad_uoff; }) &&
           must_reject("type_flags=null",
                       [](CxfTables& t) {
                           if (t.type_count > 0) {
                               t.type_flags = nullptr;
                           } else {
                               t.unit_count = 99;
                           }
                       }) &&
           must_reject("fn_tparam_firsts=null",
                       [](CxfTables& t) {
                           if (t.fn_count > 0) {
                               t.fn_tparam_firsts = nullptr;
                           } else {
                               t.unit_count = 99;
                           }
                       }) &&
           must_reject("tparam_shapes=null",
                       [](CxfTables& t) {
                           if (t.tparam_count > 0) {
                               t.tparam_shapes = nullptr;
                           } else {
                               t.unit_count = 99;
                           }
                       }) &&
           must_reject("type_kinds",
                       [&](CxfTables& t) {
                           if (t.type_count > 0) {
                               t.type_kinds = &bad_kind;
                           } else {
                               t.unit_count = 99;
                           }
                       }) &&
           must_reject("type_a",
                       [&](CxfTables& t) {
                           static std::vector<uint8_t> k;
                           static std::vector<uint32_t> a;
                           k.assign(t.type_kinds, t.type_kinds + t.type_count);
                           a.assign(t.type_a, t.type_a + t.type_count);
                           k[0] = 5;
                           a[0] = bad_a;
                           t.type_kinds = k.data();
                           t.type_a = a.data();
                       }) &&
           must_reject("type_cycle",
                       [&](CxfTables& t) {
                           static std::vector<uint8_t> k;
                           static std::vector<uint32_t> a;
                           k.assign(t.type_kinds, t.type_kinds + t.type_count);
                           a.assign(t.type_a, t.type_a + t.type_count);
                           k[0] = 5;
                           a[0] = self_a;
                           t.type_kinds = k.data();
                           t.type_a = a.data();
                       }) &&
           must_reject("fn_units",
                       [&](CxfTables& t) {
                           if (t.fn_count > 0) {
                               t.fn_units = &bad_fn_unit;
                           } else {
                               t.unit_count = 99;
                           }
                       }) &&
           must_reject("fn_results",
                       [&](CxfTables& t) {
                           if (t.fn_count > 0) {
                               t.fn_results = &bad_fn_res;
                           } else {
                               t.unit_count = 99;
                           }
                       }) &&
           must_reject("bad_types_dump",
                       [&](CxfTables& t) {
                           t.types_dump = reinterpret_cast<const uint8_t*>(bad_types_dump.data());
                           t.types_dump_len = bad_types_dump.size();
                       }) &&
           must_reject("bad_bodies_dump",
                       [&](CxfTables& t) {
                           t.bodies_dump = reinterpret_cast<const uint8_t*>(bad_bodies_dump.data());
                           t.bodies_dump_len = bad_bodies_dump.size();
                       }) &&
           cxf_tables(nullptr, &tables) == CxfTablesStatus_invalid &&
           cxf_tables(session, nullptr) == CxfTablesStatus_invalid;
}
} // namespace crux::frontend_cx
