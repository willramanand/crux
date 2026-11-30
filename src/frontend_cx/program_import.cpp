// P3.6 lowering handoff (docs/architecture/frontend-crux.md): rehydrates Crux's typed tables
// (`CxfTables` from `cxf_tables`) into a C++ `Program` so `lowering::lower()` runs on Crux's
// declarations (eagerly) and Crux-checked bodies (falling back cleanly per-body for any body
// where the Crux body checker still punts).
#include "codegen/cgu.hpp"
#include "crux.hpp"
#include "cxf_abi.h"
#include "frontend_cx/ast_schema.hpp"
#include "frontend_cx/host.hpp"
#include "summary.hpp"

#include <charconv>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace crux::frontend_cx {
namespace {

constexpr size_t max_body_tree_depth = 4096;
constexpr size_t max_parsed_nodes = 1U << 22;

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
            if (kind < 1 || kind > 14) {
                return fail_msg(error, "type kind out of range");
            }
            if (!span_ok(t.type_name_offs[idx], t.type_name_lens[idx], t.str_bytes_len)) {
                return fail_msg(error, "type name out of bounds");
            }
            // Composite kinds 5..12 carry child TypeIds in `a` (and `b` for Result).
            if (kind >= 5 && kind <= 12) {
                const uint32_t a = t.type_a[idx];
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
                        if (color[a] == 1) {
                            return fail_msg(error, "cyclic type table");
                        }
                        if (color[a] == 0) {
                            stack.emplace_back(a, 0);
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
        if (t.tparam_count > 0 && (!t.tparam_name_offs || !t.tparam_name_lens || !t.tparam_shapes)) {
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
    std::string name;
    std::string type_name;
};

struct ParsedStruct {
    std::string name;
    std::string type_name;
    bool borrows = false;
    bool linear = false;
    bool poisoned = false;
    bool placeholder = false;
    bool fields_poisoned = false;
    bool has_fields = false;
    std::vector<ParsedField> fields;
};

struct ParsedVariant {
    std::string name;
    std::vector<ParsedField> fields;
};

struct ParsedEnum {
    std::string name;
    std::string type_name;
    bool borrows = false;
    bool linear = false;
    bool poisoned = false;
    bool placeholder = false;
    bool fields_poisoned = false;
    bool has_fields = false;
    std::vector<ParsedVariant> variants;
};

struct ParsedFnDecl {
    std::string name;
    std::string link_name;
    bool poisoned = false;
    bool placeholder = false;
    bool sig_poisoned = false;
    bool has_sig = false;
    std::vector<ParsedField> params;
    std::string result_type;
    bool never = false;
};

struct ParsedStorage {
    std::string name;
    bool poisoned = false;
    std::string link_name;
    std::string type_name;
    bool dllimport = false;
};

struct ParsedTypesUnit {
    std::string module_name;
    bool unsupported = false;
    bool tailed = false;
    std::vector<ParsedStruct> structs;
    std::vector<ParsedEnum> enums;
    std::vector<ParsedFnDecl> fns;
    std::vector<ParsedStorage> storages;
};

bool parse_types_dump(std::string_view text, uint32_t expected_units,
                      std::vector<ParsedTypesUnit>& out, std::string& error) {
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
            if (!unquote_text(line, cur->module_name)) {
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
            if (!unquote_text(line, ps.name) || !unquote_text(line, ps.type_name)) {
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
            if (!unquote_text(line, pe.name) || !unquote_text(line, pe.type_name)) {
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
            if (!unquote_text(line, pf.name) || !unquote_text(line, pf.link_name)) {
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
            std::string name;
            if (!unquote_text(line, name)) {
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
            std::string name;
            if (!unquote_text(line, name)) {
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
            if (!unquote_text(line, f.name) || !unquote_text(line, f.type_name)) {
                return fail_msg(error, "malformed struct field line");
            }
            cur_field_struct->fields.push_back(std::move(f));
        } else if (line.starts_with("    variant ") && cur_field_enum) {
            line.remove_prefix(12);
            ParsedVariant v;
            if (!unquote_text(line, v.name)) {
                return fail_msg(error, "malformed variant line");
            }
            cur_field_enum->variants.push_back(std::move(v));
        } else if (line.starts_with("      field ") && cur_field_enum &&
                   !cur_field_enum->variants.empty()) {
            line.remove_prefix(12);
            ParsedField f;
            if (!unquote_text(line, f.name) || !unquote_text(line, f.type_name)) {
                return fail_msg(error, "malformed variant field line");
            }
            cur_field_enum->variants.back().fields.push_back(std::move(f));
        } else if (line.starts_with("  sig ")) {
            cur_field_struct = nullptr;
            cur_field_enum = nullptr;
            line.remove_prefix(6);
            std::string name;
            if (!unquote_text(line, name)) {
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
            if (!unquote_text(line, p.name) || !unquote_text(line, p.type_name)) {
                return fail_msg(error, "malformed sig param line");
            }
            cur_sig_fn->params.push_back(std::move(p));
        } else if (line.starts_with("    result ") && cur_sig_fn) {
            line.remove_prefix(11);
            if (!unquote_text(line, cur_sig_fn->result_type)) {
                return fail_msg(error, "malformed sig result line");
            }
            cur_sig_fn->never = (line == "1");
        } else if (line.starts_with("  storage ")) {
            cur_field_struct = nullptr;
            cur_field_enum = nullptr;
            cur_sig_fn = nullptr;
            line.remove_prefix(10);
            ParsedStorage st;
            if (!unquote_text(line, st.name)) {
                return fail_msg(error, "malformed storage line");
            }
            const auto pois = next_word(line);
            if (!pois) {
                return fail_msg(error, "malformed storage poison flag");
            }
            st.poisoned = (*pois == "1");
            if (!st.poisoned) {
                if (!unquote_text(line, st.link_name) || !unquote_text(line, st.type_name)) {
                    return fail_msg(error, "malformed storage link/type");
                }
                st.dllimport = (line == "1");
            }
            cur->storages.push_back(std::move(st));
        } else if (!line.starts_with("    ")) {
            cur_field_struct = nullptr;
            cur_field_enum = nullptr;
            cur_sig_fn = nullptr;
        }
    }
    return true;
}

struct ParsedNode {
    bool is_stmt = false;
    uint8_t kind = 0;
    std::string text;
    Span span{};
    std::string type_name;
    std::vector<ParsedNode> children;
};

struct ParsedBody {
    enum class Status { Skipped, Failed, Unsupported, Checked } status = Status::Unsupported;
    std::string name;
    std::string reason;
    std::vector<ParsedNode> roots;
};

struct ParsedBodiesUnit {
    bool unsupported = false;
    std::vector<ParsedBody> bodies;
};

bool parse_bodies_dump(std::string_view text, uint32_t expected_units,
                       std::vector<ParsedBodiesUnit>& out, std::string& error) {
    out.clear();
    out.resize(expected_units);
    const auto h = next_line(text);
    if (!h || *h != "crux-bodies-1") {
        return fail_msg(error, "bad crux-bodies-1 header");
    }
    ParsedBodiesUnit* cur_unit = nullptr;
    ParsedBody* cur_body = nullptr;
    std::vector<std::pair<size_t, ParsedNode*>> stack;
    size_t total_nodes = 0;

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
            if (!idx_tok || !parse_u64(*idx_tok, idx) || idx >= expected_units) {
                return fail_msg(error, "invalid unit index in bodies dump");
            }
            cur_unit = &out[static_cast<size_t>(idx)];
            if (line == "unsupported") {
                cur_unit->unsupported = true;
            } else {
                std::string mod;
                if (!unquote_text(line, mod)) {
                    return fail_msg(error, "malformed unit line in bodies dump");
                }
                if (line == "unsupported") {
                    cur_unit->unsupported = true;
                }
            }
            continue;
        }
        if (!cur_unit || cur_unit->unsupported) {
            continue;
        }
        if (line.starts_with("  body ")) {
            stack.clear();
            line.remove_prefix(7);
            ParsedBody body;
            if (!unquote_text(line, body.name)) {
                return fail_msg(error, "malformed body header");
            }
            if (line == "skipped") {
                body.status = ParsedBody::Status::Skipped;
            } else if (line == "failed") {
                body.status = ParsedBody::Status::Failed;
            } else if (line.starts_with("unsupported ")) {
                body.status = ParsedBody::Status::Unsupported;
                body.reason = std::string(line.substr(12));
            } else if (line == "unsupported") {
                body.status = ParsedBody::Status::Unsupported;
            } else if (line.empty()) {
                body.status = ParsedBody::Status::Checked;
            } else {
                return fail_msg(error, "unknown body verdict in bodies dump");
            }
            cur_unit->bodies.push_back(std::move(body));
            cur_body = &cur_unit->bodies.back();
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
        if (depth > max_body_tree_depth || ++total_nodes > max_parsed_nodes) {
            return fail_msg(error, "body tree exceeds depth or node bound");
        }
        line.remove_prefix(spaces);
        ParsedNode node;
        if (line.starts_with("s ")) {
            node.is_stmt = true;
            line.remove_prefix(2);
            const auto kind_tok = next_word(line);
            uint64_t kv = 0;
            if (!kind_tok || !parse_u64(*kind_tok, kv) || kv > 14) {
                return fail_msg(error, "invalid statement kind in bodies dump");
            }
            node.kind = static_cast<uint8_t>(kv);
            if (!unquote_text(line, node.text) || !unquote_text(line, node.type_name)) {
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
            if (!unquote_text(line, node.text)) {
                return fail_msg(error, "malformed expression text in bodies dump");
            }
            const auto span_tok = next_word(line);
            if (!span_tok || !parse_span(*span_tok, node.span) ||
                !unquote_text(line, node.type_name)) {
                return fail_msg(error, "malformed expression span/type in bodies dump");
            }
        } else {
            return fail_msg(error, "unexpected line in bodies dump");
        }
        while (!stack.empty() && stack.back().first >= depth) {
            stack.pop_back();
        }
        if (stack.empty()) {
            cur_body->roots.push_back(std::move(node));
            stack.emplace_back(depth, &cur_body->roots.back());
        } else {
            auto* parent = stack.back().second;
            parent->children.push_back(std::move(node));
            stack.emplace_back(depth, &parent->children.back());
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
        if (generics) {
            if (auto resolved = resolve_generic_param(name, *generics, false)) {
                return *resolved;
            }
        }
        if (!generics) {
            if (const auto found = by_name.find(std::string(name)); found != by_name.end()) {
                return found->second;
            }
        }
        if (depth > 256) {
            return Type(TypeName(std::string(name)));
        }
        name = unwrap_single_parens(name);
        if (name.empty() || name == "void") {
            return canonical_type("void");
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
                return Type::result(std::move(val), std::move(err));
            }
        }
        if (name.starts_with("Simd<") && matching_angle_at_end(name, 4)) {
            const auto inner = name.substr(5, name.size() - 6);
            const auto comma = split_top_level_comma(inner);
            uint64_t lanes = 0;
            if (comma != std::string_view::npos &&
                parse_u64(trim_ws(inner.substr(comma + 1)), lanes)) {
                return Type::simd_of(from_name(trim_ws(inner.substr(0, comma)), generics, depth + 1),
                                     lanes);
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
        if (name.ends_with("?")) {
            return Type::compose(Type::Optional,
                                 from_name(unwrap_single_parens(name.substr(0, name.size() - 1)),
                                           generics, depth + 1));
        }
        if (name.ends_with("*")) {
            if (name.starts_with("const ")) {
                const auto body = name.substr(6, name.size() - 7);
                const bool wrapped = body.size() >= 2 && body.front() == '(' &&
                                     find_close_paren(body, 0) == body.size() - 1;
                if (wrapped || !body.ends_with("*")) {
                    return Type::compose(Type::ConstPointer,
                                         from_name(unwrap_single_parens(body), generics, depth + 1));
                }
            }
            return Type::compose(Type::Pointer,
                                 from_name(unwrap_single_parens(name.substr(0, name.size() - 1)),
                                           generics, depth + 1));
        }
        if (name.ends_with("[]")) {
            return Type::array(
                from_name(unwrap_single_parens(name.substr(0, name.size() - 2)), generics, depth + 1),
                Type::unsized);
        }
        if (name.ends_with("]") && name.rfind('[') != std::string_view::npos) {
            const auto lbrack = find_matching_open(name, '[', ']');
            if (lbrack != std::string_view::npos) {
                uint64_t len = 0;
                if (parse_u64(name.substr(lbrack + 1, name.size() - lbrack - 2), len)) {
                    return Type::array(
                        from_name(unwrap_single_parens(name.substr(0, lbrack)), generics, depth + 1),
                        len);
                }
            }
        }
        // Prefix `&mut`, `&`, `own` must run AFTER suffix `?`/`*`/`[]`/`[N]` because
        // Type::make_composite prints Optional(&T) as "&(T)?" (ends with '?') rather than
        // "(&(T))?".
        if (name.starts_with("&mut ")) {
            return Type::compose(Type::MutableReference,
                                 from_name(unwrap_single_parens(name.substr(5)), generics, depth + 1));
        }
        if (name.starts_with("&")) {
            return Type::compose(Type::SharedReference,
                                 from_name(unwrap_single_parens(name.substr(1)), generics, depth + 1));
        }
        if (name.starts_with("own ")) {
            return Type::compose(Type::Owner,
                                 from_name(unwrap_single_parens(name.substr(4)), generics, depth + 1));
        }
        if (program.structures) {
            if (const auto found = program.structures->find(std::string(name));
                found != program.structures->end() && found->second) {
                return found->second->type;
            }
        }
        if (program.enumerations) {
            if (const auto found = program.enumerations->find(std::string(name));
                found != program.enumerations->end() && found->second) {
                return found->second->type;
            }
        }
        if (name.size() >= 2 && name.front() == '(' && find_close_paren(name, 0) == name.size() - 1) {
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
        if (const auto found = by_name.find(std::string(name)); found != by_name.end()) {
            return found->second;
        }
        return canonical_type(TypeName(std::string(name)));
    }

  private:
    Program& program;
    const CxfTables& tables;
    std::vector<std::optional<Type>> by_id;
    std::unordered_map<std::string, Type> by_name;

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
                                    std::ranges::any_of(assoc.bound.front().bounds, [](const auto& b) {
                                        return b == "Copy" || b == "Plain";
                                    });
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
        if (program.structures) {
            if (const auto found = program.structures->find(name);
                found != program.structures->end() && found->second) {
                return found->second->type;
            }
        }
        auto made = std::make_unique<Structure>();
        auto& instance = *made;
        instance.name = name;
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
        if (!program.structures) {
            program.structures = std::make_unique<StringUnorderedMap<Structure*>>();
        }
        (*program.structures)[name] = &instance;
        program.tuple_structures.push_back(std::move(made));
        return instance.type;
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
                if (paren > 0) --paren;
                break;
            case '[':
                ++brack;
                break;
            case ']':
                if (brack > 0) --brack;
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
                if (angle > 0) --angle;
                break;
            case '(':
                ++paren;
                break;
            case ')':
                if (paren > 0) --paren;
                break;
            case '[':
                ++brack;
                break;
            case ']':
                if (brack > 0) --brack;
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
        if (cacheable && by_id[id]) {
            return *by_id[id];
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
                if (const auto found = program.structures->find(std::string(full_name));
                    found != program.structures->end() && found->second) {
                    result = found->second->type;
                    break;
                }
            }
            if (kind == 2 && program.enumerations) {
                if (const auto found = program.enumerations->find(std::string(full_name));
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
            result = Type::array(rehydrate_id(a, generics),
                                 b == UINT32_MAX ? Type::unsized : uint64_t{b});
            break;
        case 12:
            result = Type::result(rehydrate_id(a, generics), rehydrate_id(b, generics));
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
        if (cacheable) {
            by_id[id] = result;
        }
        return result;
    }
};

Type preserve_type_metadata(const Type& existing, Type rehydrated) {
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
bool overlay_expr(Expr& expr, const ParsedNode& node, TypeRehydrator& types,
                  const std::vector<GenericParam>* generics) {
    if (node.is_stmt || static_cast<int>(expr.kind) != static_cast<int>(node.kind) ||
        expr.args.size() != node.children.size()) {
        return false;
    }
    expr.type = preserve_type_metadata(expr.type, types.from_name(node.type_name, generics));
    if (expr.kind == Expr::Cast) {
        expr.cast_type = preserve_type_metadata(expr.cast_type, expr.type);
    }
    for (size_t i = 0; i < expr.args.size(); ++i) {
        if (!expr.args[i] || !overlay_expr(*expr.args[i], node.children[i], types, generics)) {
            return false;
        }
    }
    return true;
}

bool overlay_stmt(Stmt& st, const ParsedNode& node, TypeRehydrator& types,
                  const std::vector<GenericParam>* generics) {
    if (!node.is_stmt || static_cast<int>(st.kind) != static_cast<int>(node.kind)) {
        return false;
    }
    // Match types_dump.cpp child traversal order: init, condition, place, expr, statements,
    // body, otherwise, increment.
    size_t idx = 0;
    auto next_stmt = [&](Stmt* child) -> bool {
        if (!child) {
            return true;
        }
        if (idx >= node.children.size() || !node.children[idx].is_stmt) {
            return false;
        }
        return overlay_stmt(*child, node.children[idx++], types, generics);
    };
    auto next_expr = [&](Expr* child) -> bool {
        if (!child) {
            return true;
        }
        if (idx >= node.children.size() || node.children[idx].is_stmt) {
            return false;
        }
        return overlay_expr(*child, node.children[idx++], types, generics);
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
    if (!next_stmt(st.body.get()) || !next_stmt(st.otherwise.get()) ||
        !next_stmt(st.increment.get())) {
        return false;
    }
    if (idx != node.children.size()) {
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

void seed_literal_expr(Expr& expr, const Type& expected_type) {
    expr.type = expected_type;
    if (expr.kind == Expr::Integer) {
        uint64_t val = 0;
        if (parse_u64(expr.text, val)) {
            expr.constant = static_cast<Wide>(val);
        }
    } else if (expr.kind == Expr::Boolean) {
        expr.constant = Wide(expr.text == "true" ? 1 : 0);
    }
}

// Standalone body builder from Crux's checked `ParsedNode` tree (used when C++ `check()` did not
// run on the function, e.g. standalone Crux-only lowering tests).
struct BodyBuilder {
    const Program& program;
    const Unit& unit;
    TypeRehydrator& types;
    const std::vector<GenericParam>* generics = nullptr;
    Type fn_result{};
    std::vector<std::unordered_map<std::string, int>> scopes;
    int next_symbol = 0;
    std::vector<const Expr*> parsed_exprs;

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

    const Expr* find_parsed_expr(Expr::Kind kind, Span span) const {
        for (const auto* e : parsed_exprs) {
            if (e->kind == kind && e->span.start == span.start && e->span.end == span.end) {
                return e;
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
        auto e = std::make_unique<Expr>();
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
        if (e->kind == Expr::Name && (e->type.name.empty() || e->type.name == "void")) {
            if (const auto* fn = find_function(e->text)) {
                e->type = fn->result;
            }
        }
        for (size_t i = 0; i < e->args.size(); ++i) {
            Type child_hint;
            if ((e->kind == Expr::Unary && e->text == "-") ||
                (e->kind == Expr::Binary && e->text != "==" && e->text != "!=" &&
                 e->text != "<" && e->text != "<=" && e->text != ">" && e->text != ">=" &&
                 e->text != "&&" && e->text != "||")) {
                child_hint = e->type;
            }
            e->args[i] = rebuild_expr(src->args[i].get(), child_hint);
        }
        if ((e->type.name.empty() || e->type.name == "void") && !e->args.empty() &&
            !e->args[0]->type.name.empty() && e->args[0]->type.name != "void") {
            if (e->kind == Expr::Unary && e->text == "-") {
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
        auto st = std::make_unique<Stmt>();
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
            st->symbol = declare(st->name);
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
            st->expr = rebuild_expr(src->expr.get(),
                                    st->place ? st->place->type : Type{});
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
            st->symbol = declare(st->name);
            st->body = rebuild_stmt(src->body.get());
            pop_scope();
            st->otherwise = rebuild_stmt(src->otherwise.get());
            break;
        case Stmt::While:
            st->condition = rebuild_expr(src->condition.get(), canonical_type("bool"));
            st->body = rebuild_stmt(src->body.get());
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
            break;
        case Stmt::For:
            push_scope();
            st->init = rebuild_stmt(src->init.get());
            st->condition = rebuild_expr(src->condition.get(), canonical_type("bool"));
            st->body = rebuild_stmt(src->body.get());
            st->increment = rebuild_stmt(src->increment.get());
            pop_scope();
            break;
        default:
            break;
        }
        return st;
    }

    void push_scope() {
        scopes.emplace_back();
    }
    void pop_scope() {
        if (!scopes.empty()) {
            scopes.pop_back();
        }
    }
    int declare(const std::string& name) {
        const int sym = next_symbol++;
        if (!scopes.empty() && !name.empty()) {
            scopes.back()[name] = sym;
        }
        return sym;
    }
    int lookup(const std::string& name) const {
        for (auto it = scopes.rbegin(); it != scopes.rend(); ++it) {
            if (const auto found = it->find(name); found != it->end()) {
                return found->second;
            }
        }
        return -1;
    }

    const Unit* target_unit(std::string_view mod) const {
        if (const auto* target = exact_unit(program, unit, std::string(mod))) {
            return target;
        }
        for (const auto& uptr : program.units) {
            if (uptr->module.name == mod) {
                return uptr.get();
            }
        }
        return nullptr;
    }

    const Function* find_function(std::string_view callee) const {
        for (const auto& f : unit.module.functions) {
            if (f.name == callee) {
                return &f;
            }
        }
        if (const auto sym_it = unit.imported_symbols.find(std::string(callee));
            sym_it != unit.imported_symbols.end() &&
            sym_it->second.kind == Unit::ImportedSymbol::Function &&
            sym_it->second.unit < program.units.size()) {
            for (const auto& f : program.units[sym_it->second.unit]->module.functions) {
                if (f.name == sym_it->second.name) {
                    return &f;
                }
            }
        }
        if (const auto dots = callee.find('.'); dots != std::string_view::npos) {
            const auto mod = callee.substr(0, dots);
            const auto member = callee.substr(dots + 1);
            if (const auto* target = target_unit(mod)) {
                for (const auto& f : target->module.functions) {
                    if (f.name == member) {
                        return &f;
                    }
                }
            }
            if (const auto sym_it = unit.imported_symbols.find(std::string(mod));
                sym_it != unit.imported_symbols.end() &&
                sym_it->second.unit < program.units.size()) {
                const std::string qfn = sym_it->second.name + "." + std::string(member);
                for (const auto& f : program.units[sym_it->second.unit]->module.functions) {
                    if (f.name == qfn) {
                        return &f;
                    }
                }
            }
        }
        return nullptr;
    }

    bool find_static_or_const(std::string_view name, std::string& link_out, bool& place_out) const {
        auto scan_unit = [&](const Unit& u, std::string_view item) -> bool {
            for (const auto& c : u.module.constants) {
                if (c.name == item) {
                    link_out = c.link_name;
                    place_out = false;
                    return true;
                }
            }
            for (const auto& g : u.module.globals) {
                if (g.name == item && (g.is_static || g.c_extern)) {
                    link_out = g.link_name;
                    place_out = true;
                    return true;
                }
            }
            return false;
        };
        if (scan_unit(unit, name)) {
            return true;
        }
        if (const auto dots = name.find('.'); dots != std::string_view::npos) {
            if (const auto* target = target_unit(name.substr(0, dots))) {
                return scan_unit(*target, name.substr(dots + 1));
            }
        }
        for (const auto& [alias, uidx] : unit.imports) {
            (void)alias;
            if (uidx < program.units.size() && scan_unit(*program.units[uidx], name)) {
                return true;
            }
        }
        return false;
    }

    void populate_match_arms(Expr& e, const Expr* orig) {
        if (!orig || orig->arms.empty() || e.args.empty()) {
            return;
        }
        const Type scrutinee = e.args[0]->type;
        const Enumeration* scrutinee_enum = nullptr;
        if (scrutinee.form == Type::Named && program.enumerations) {
            const std::string base_name(strip_generic_args(scrutinee.name.str()));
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
            auto arm = std::make_unique<MatchArm>();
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
            if (scrutinee.form == Type::Optional && !arm->wildcard) {
                arm->variant_index = (arm->variant == "some") ? 1 : 0;
                if (arm->variant_index == 1 && !arm->bindings.empty() && scrutinee.element) {
                    arm->types.push_back(*scrutinee.element);
                    arm->field_indices.push_back(0);
                }
            } else if (scrutinee.form == Type::Result && !arm->wildcard) {
                arm->variant_index = (arm->variant == "err") ? 1 : 0;
                if (!arm->bindings.empty()) {
                    const Type& payload =
                        arm->variant_index == 0
                            ? (scrutinee.element ? *scrutinee.element : canonical_type("void"))
                            : (scrutinee.error ? *scrutinee.error : canonical_type("void"));
                    arm->types.push_back(payload);
                    arm->field_indices.push_back(0);
                }
            } else if (scrutinee_enum && !arm->wildcard) {
                for (size_t vi = 0; vi < scrutinee_enum->variants.size(); ++vi) {
                    if (scrutinee_enum->variants[vi].name == arm->variant) {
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
                                arm->types.push_back(vfields[fi].type);
                            }
                        }
                        break;
                    }
                }
            }
            push_scope();
            for (const auto& bname : arm->bindings) {
                arm->symbols.push_back(declare(bname));
            }
            arm->guard = rebuild_expr(src_arm->guard.get(), canonical_type("bool"));
            arm->expr = rebuild_expr(src_arm->expr.get(), e.type);
            arm->body = rebuild_stmt(src_arm->body.get(), e.type);
            pop_scope();
            e.arms.push_back(std::move(arm));
        }
    }

    void finalize_expr(Expr& e, const Expr* orig) {
        if (e.kind == Expr::Cast) {
            e.cast_type = e.type;
        } else if (e.kind == Expr::Integer) {
            if (e.type.string_view()) {
                e.literal = Expr::Literal::Text;
            } else {
                uint64_t val = 0;
                if (parse_u64(e.text, val)) {
                    e.constant = static_cast<Wide>(val);
                }
            }
        } else if (e.kind == Expr::Float) {
            char* end_ptr = nullptr;
            const double fv = std::strtod(e.text.c_str(), &end_ptr);
            if (end_ptr != e.text.c_str()) {
                e.floating_constant = fv;
            }
        } else if (e.kind == Expr::Boolean) {
            e.constant = Wide(e.text == "true" ? 1 : 0);
        } else if (e.kind == Expr::Name) {
            e.symbol = lookup(e.text);
            if (e.symbol >= 0) {
                e.is_place = true;
            } else if (find_static_or_const(e.text, e.link_name, e.is_place)) {
            } else if (const auto* fn = find_function(e.text)) {
                e.link_name = fn->link_name;
            }
        } else if (e.kind == Expr::Index) {
            e.is_place = !e.args.empty() && e.args[0]->is_place;
        } else if (e.kind == Expr::Dereference || e.kind == Expr::PlaceValue ||
                   (e.kind == Expr::Unary && e.text == "*")) {
            e.is_place = true;
        } else if (e.kind == Expr::Borrow) {
            e.mutable_place = orig ? orig->mutable_place : (e.type.form == Type::MutableReference);
        } else if (e.kind == Expr::ArrayRepeat) {
            if (orig && orig->count) {
                e.count = orig->count;
            }
        } else if (e.kind == Expr::Call) {
            if (const auto* fn = find_function(e.text)) {
                e.link_name = fn->link_name;
            }
        } else if (e.kind == Expr::Initializer) {
            const Structure* st = nullptr;
            if (e.type.form == Type::Named && program.structures) {
                const std::string base_name(strip_generic_args(e.type.name.str()));
                if (const auto found = program.structures->find(base_name);
                    found != program.structures->end()) {
                    st = found->second;
                }
            }
            if (orig && orig->field_names.size() == e.args.size()) {
                e.field_names = orig->field_names;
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
                const std::string base_name(strip_generic_args(e.type.name.str()));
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
            }
        } else if (e.kind == Expr::Member && !e.args.empty()) {
            Type base = e.args[0]->type;
            while (base.reference() && base.element) {
                base = *base.element;
            }
            if (base.form == Type::Named && program.structures) {
                const std::string base_name(strip_generic_args(base.name.str()));
                if (const auto found = program.structures->find(base_name);
                    found != program.structures->end() && found->second) {
                    for (size_t fi = 0; fi < found->second->fields.size(); ++fi) {
                        if (found->second->fields[fi].name == e.text) {
                            e.field_indices.push_back(fi);
                            break;
                        }
                    }
                }
            }
            e.is_place = e.args[0]->is_place || e.args[0]->type.reference();
        } else if (e.kind == Expr::MethodCall && !e.args.empty()) {
            Type base = e.args[0]->type;
            while (base.reference() && base.element) {
                base = *base.element;
            }
            if (base.form == Type::Named) {
                const std::string base_name(strip_generic_args(base.name.str()));
                std::string owner_mod, owner_name;
                if (program.structures) {
                    if (const auto found = program.structures->find(base_name);
                        found != program.structures->end() && found->second) {
                        owner_mod = found->second->module_name;
                        owner_name = found->second->name;
                    }
                }
                if (owner_name.empty() && program.enumerations) {
                    if (const auto found = program.enumerations->find(base_name);
                        found != program.enumerations->end() && found->second) {
                        owner_mod = found->second->module_name;
                        owner_name = found->second->name;
                    }
                }
                if (!owner_name.empty()) {
                    const std::string mname = owner_name + "." + e.text;
                    for (const auto& uptr : program.units) {
                        if (uptr->module.name == owner_mod) {
                            for (const auto& f : uptr->module.functions) {
                                if (f.name == mname) {
                                    e.link_name = f.link_name;
                                    break;
                                }
                            }
                        }
                    }
                }
            }
        } else if (e.kind == Expr::Match) {
            populate_match_arms(e, orig);
        }
    }

    E build_expr(const ParsedNode& node, const Expr* orig = nullptr) {
        auto e = std::make_unique<Expr>();
        e->kind = static_cast<Expr::Kind>(node.kind);
        e->text = node.text;
        e->span = node.span;
        e->type = types.from_name(node.type_name, generics);
        if (!orig || orig->kind != e->kind) {
            orig = find_parsed_expr(e->kind, e->span);
        }
        size_t expr_child = 0;
        for (const auto& ch : node.children) {
            if (!ch.is_stmt) {
                const Expr* orig_child =
                    (orig && expr_child < orig->args.size()) ? orig->args[expr_child].get()
                                                             : nullptr;
                e->args.push_back(build_expr(ch, orig_child));
                ++expr_child;
            }
        }
        finalize_expr(*e, orig);
        return e;
    }

    S build_stmt(const ParsedNode& node, const Stmt* orig = nullptr) {
        auto st = std::make_unique<Stmt>();
        st->kind = static_cast<Stmt::Kind>(node.kind);
        st->name = node.text;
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
        size_t idx = 0;
        const auto take_stmt = [&](const Stmt* child_orig = nullptr) -> S {
            if (idx < node.children.size() && node.children[idx].is_stmt) {
                return build_stmt(node.children[idx++], child_orig);
            }
            return nullptr;
        };
        const auto take_expr = [&](const Expr* child_orig = nullptr) -> E {
            if (idx < node.children.size() && !node.children[idx].is_stmt) {
                return build_expr(node.children[idx++], child_orig);
            }
            return nullptr;
        };
        switch (st->kind) {
        case Stmt::Block:
            push_scope();
            while (idx < node.children.size()) {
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
            st->symbol = declare(st->name);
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
            st->symbol = declare(st->name);
            st->body = take_stmt(matched ? matched->body.get() : nullptr);
            pop_scope();
            st->otherwise = take_stmt(matched ? matched->otherwise.get() : nullptr);
            break;
        case Stmt::While:
            st->condition = take_expr(matched ? matched->condition.get() : nullptr);
            st->body = take_stmt(matched ? matched->body.get() : nullptr);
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
            break;
        case Stmt::For:
            push_scope();
            st->init = take_stmt(matched ? matched->init.get() : nullptr);
            st->condition = take_expr(matched ? matched->condition.get() : nullptr);
            st->body = take_stmt(matched ? matched->body.get() : nullptr);
            st->increment = take_stmt(matched ? matched->increment.get() : nullptr);
            pop_scope();
            break;
        default:
            while (idx < node.children.size()) {
                if (node.children[idx].is_stmt) {
                    st->statements.push_back(build_stmt(node.children[idx++]));
                } else {
                    if (!st->expr) {
                        st->expr = build_expr(node.children[idx++]);
                    } else {
                        ++idx;
                    }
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

template <typename Fields> void settle_nominal_traits(TypeTraits& traits, const Fields& each_field) {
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
            gp.type.traits->copyable =
                gp.type.traits->copyable || gp.copy_bound || gp.plain_bound;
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

} // namespace

bool import_program_from_tables(Program& program, const CxfTables& tables, std::string& error) {
    if (!validate_tables(tables, program.units.size(), error)) {
        return false;
    }
    const bool had_phases = program.phases_complete;
    std::vector<ParsedTypesUnit> types_units;
    const std::string_view types_dump(reinterpret_cast<const char*>(tables.types_dump),
                                      static_cast<size_t>(tables.types_dump_len));
    if (!parse_types_dump(types_dump, tables.unit_count, types_units, error)) {
        return false;
    }
    std::vector<ParsedBodiesUnit> bodies_units;
    const std::string_view bodies_dump(reinterpret_cast<const char*>(tables.bodies_dump),
                                       static_cast<size_t>(tables.bodies_dump_len));
    if (!parse_bodies_dump(bodies_dump, tables.unit_count, bodies_units, error)) {
        return false;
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
            for (auto& c : uptr->module.constants) {
                if (c.link_name.empty()) {
                    c.link_name = "crux_const_" + uptr->module.name + '$' + c.name;
                }
                c.type = preserve_type_metadata(c.type, types.from_name(c.type.name.str()));
                if (c.expr) {
                    seed_literal_expr(*c.expr, c.type);
                }
            }
            for (auto& g : uptr->module.globals) {
                if (g.is_static && g.link_name.empty()) {
                    g.link_name = "crux_static_" + uptr->module.name + '$' + g.name;
                }
                g.type = preserve_type_metadata(g.type, types.from_name(g.type.name.str()));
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
                s.type.name = TypeName(ps.type_name);
                ensure_traits(s, ps.borrows, ps.linear, had_phases);
                (*program.structures)[ps.type_name] = &s;
                if (ps.has_fields && !ps.fields_poisoned &&
                    ps.fields.size() == s.fields.size()) {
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
                e.type.name = TypeName(pe.type_name);
                ensure_traits(e, pe.borrows, pe.linear, had_phases);
                (*program.enumerations)[pe.type_name] = &e;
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
                    g.link_name = ps.link_name;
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
                    f.link_name = pf.link_name;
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
                f.result = preserve_type_metadata(
                    f.result, types.from_id(tables.fn_results[k], &f.generics));
            }
            f.never_result = (tables.fn_nevers[k] != 0);
        }
    }

    if (!had_phases) {
        settle_program_traits(program);
    }

    // 2. Per-body rehydration where Crux body checker succeeded; clean per-body fallback for any
    // punted body (and warm summary-skipped / lazily parsed bodies).
    for (size_t u = 0; u < program.units.size(); ++u) {
        const auto& pb = bodies_units[u];
        if (pb.unsupported) {
            continue;
        }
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
                // Per-body fallback for `unsupported` / `skipped` / `failed`.
                continue;
            }
            if (had_phases && f.body &&
                overlay_stmt(*f.body, body.roots[0], types, &f.generics)) {
                continue;
            }
            if (had_phases) {
                // C++ check already produced a valid checked body for a node whose extra side
                // fields (e.g. MatchArm patterns) aren't in crux-bodies-1 yet: keep it.
                continue;
            }
            // Standalone rebuild from Crux's checked body tree (pre-check Program).
            const S saved_body = std::move(f.body);
            BodyBuilder builder{program, *program.units[u], types, &f.generics, f.result, {}, 0, {}};
            builder.index_parsed_stmt(saved_body.get());
            builder.push_scope();
            for (auto& p : f.parameters) {
                p.symbol = builder.declare(p.name);
            }
            f.body = builder.build_stmt(body.roots[0], saved_body.get());
            builder.pop_scope();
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
    if (!program.structures || program.structures->find("(i32, i32)") == program.structures->end()) {
        return false;
    }
    const auto guard_it = program.structures->find("math.Guard");
    if (guard_it == program.structures->end() || !guard_it->second || !guard_it->second->type.traits ||
        !guard_it->second->type.traits->destructor || !guard_it->second->type.traits->cleanup) {
        return false;
    }
    bool verified_generic = false;
    for (const auto& f : program.units[1]->module.functions) {
        if (f.name == "id") {
            verified_generic = f.generics.size() == 1 && f.generics[0].copy_bound &&
                               f.generics[0].type.form == Type::Parameter &&
                               f.generics[0].type.copyable() &&
                               f.parameters.size() == 1 && f.parameters[0].type.copyable() &&
                               f.result.copyable();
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
           must_reject("type_kinds", [&](CxfTables& t) {
               if (t.type_count > 0) {
                   t.type_kinds = &bad_kind;
               } else {
                   t.unit_count = 99;
               }
           }) &&
           must_reject("type_a", [&](CxfTables& t) {
               static std::vector<uint8_t> k;
               static std::vector<uint32_t> a;
               k.assign(t.type_kinds, t.type_kinds + t.type_count);
               a.assign(t.type_a, t.type_a + t.type_count);
               k[0] = 5;
               a[0] = bad_a;
               t.type_kinds = k.data();
               t.type_a = a.data();
           }) &&
           must_reject("type_cycle", [&](CxfTables& t) {
               static std::vector<uint8_t> k;
               static std::vector<uint32_t> a;
               k.assign(t.type_kinds, t.type_kinds + t.type_count);
               a.assign(t.type_a, t.type_a + t.type_count);
               k[0] = 5;
               a[0] = self_a;
               t.type_kinds = k.data();
               t.type_a = a.data();
           }) &&
           must_reject("fn_units", [&](CxfTables& t) {
               if (t.fn_count > 0) {
                   t.fn_units = &bad_fn_unit;
               } else {
                   t.unit_count = 99;
               }
           }) &&
           must_reject("fn_results", [&](CxfTables& t) {
               if (t.fn_count > 0) {
                   t.fn_results = &bad_fn_res;
               } else {
                   t.unit_count = 99;
               }
           }) &&
           must_reject("bad_types_dump", [&](CxfTables& t) {
               t.types_dump = reinterpret_cast<const uint8_t*>(bad_types_dump.data());
               t.types_dump_len = bad_types_dump.size();
           }) &&
           must_reject("bad_bodies_dump", [&](CxfTables& t) {
               t.bodies_dump = reinterpret_cast<const uint8_t*>(bad_bodies_dump.data());
               t.bodies_dump_len = bad_bodies_dump.size();
           }) &&
           cxf_tables(nullptr, &tables) == CxfTablesStatus_invalid &&
           cxf_tables(session, nullptr) == CxfTablesStatus_invalid;
}
} // namespace crux::frontend_cx
