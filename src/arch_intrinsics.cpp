#include "arch_intrinsics.hpp"

#include <cstddef>
#include <span>
#include <string>
#include <unordered_map>

namespace crux {
namespace {

// A literal's view with its length taken from the array type: no char_traits::length loop in
// constant evaluation (libstdc++ walks it per char, and ~6k rows x 9 fields hit clang's constexpr
// step limit; MSVC's STL uses a builtin). Arrays only: a non-literal argument fails to build.
template <std::size_t N> consteval std::string_view lit(const char (&text)[N]) {
    return {text, N - 1};
}

// clang-format off
#define CRUX_ARCH_ROW_OF(arch, name, features, result, params, ir_result, ir_params, body, imm,  \
                         lo, values)                                                             \
    {lit(arch), lit(name), lit(features), lit(result), lit(params), lit(ir_result),              \
     lit(ir_params), lit(body), imm, lo, lit(values)},
// clang-format on
#define CRUX_ARCH_ROW(name, features, result, params, ir_result, ir_params, body)                  \
    CRUX_ARCH_ROW_OF("x86_64", name, features, result, params, ir_result, ir_params, body, -1, 0,  \
                     "")
#define CRUX_ARCH_IMM_ROW(name, features, result, params, ir_result, ir_params, body, imm, lo,     \
                          values)                                                                  \
    CRUX_ARCH_ROW_OF("x86_64", name, features, result, params, ir_result, ir_params, body, imm,    \
                     lo, values)
constexpr ArchIntrinsic x86_64_rows[] = {
#include "codegen/arch_intrinsics.inc"
};
#undef CRUX_ARCH_ROW
#undef CRUX_ARCH_IMM_ROW
// H7.5 slice 3 (D-C394): `std::arch::aarch64` NEON rows, vectors as plain Simd spellings.
#define CRUX_ARCH_ROW(name, features, result, params, ir_result, ir_params, body)                  \
    CRUX_ARCH_ROW_OF("aarch64", name, features, result, params, ir_result, ir_params, body, -1, 0, \
                     "")
#define CRUX_ARCH_IMM_ROW(name, features, result, params, ir_result, ir_params, body, imm, lo,     \
                          values)                                                                  \
    CRUX_ARCH_ROW_OF("aarch64", name, features, result, params, ir_result, ir_params, body, imm,   \
                     lo, values)
constexpr ArchIntrinsic aarch64_rows[] = {
#include "codegen/arch_intrinsics_aarch64.inc"
};
#undef CRUX_ARCH_ROW
#undef CRUX_ARCH_IMM_ROW
#undef CRUX_ARCH_ROW_OF

struct Table {
    std::unordered_map<std::string_view, const ArchIntrinsic*> by_name;
    std::vector<const ArchIntrinsic*> rows;

    // Filled in place: no (potentially throwing) move of the hash map out of a builder.
    explicit Table(std::span<const ArchIntrinsic> source) {
        rows.reserve(source.size());
        for (const auto& row : source) {
            by_name.emplace(row.name, &row);
            rows.push_back(&row);
        }
    }
};

// Built on first use only: a program that names no vendor intrinsic never hashes a table.
const Table* table_of(std::string_view arch) {
    if (arch == "x86_64") {
        static const Table table(x86_64_rows);
        return &table;
    }
    if (arch == "aarch64") {
        static const Table table(aarch64_rows);
        return &table;
    }
    return nullptr;
}

} // namespace

const ArchIntrinsic* find_arch_intrinsic(std::string_view arch, std::string_view name) {
    const auto* table = table_of(arch);
    if (!table) {
        return nullptr;
    }
    const auto found = table->by_name.find(name);
    return found == table->by_name.end() ? nullptr : found->second;
}

const std::vector<const ArchIntrinsic*>& arch_intrinsics(std::string_view arch) {
    static const std::vector<const ArchIntrinsic*> none;
    const auto* table = table_of(arch);
    return table ? table->rows : none;
}

namespace {

// Entry `index` of the `;`-joined values list (nullopt past its end).
std::optional<std::string_view> value_entry(std::string_view values, long long index) {
    for (long long i = 0;; ++i) {
        const auto semi = values.find(';');
        if (i == index) {
            return values.substr(0, semi);
        }
        if (semi == std::string_view::npos) {
            return std::nullopt;
        }
        values.remove_prefix(semi + 1);
    }
}

// Template `pick` of a blank-line-separated body (nullopt past the last one).
std::optional<std::string_view> template_at(std::string_view body, size_t pick) {
    for (size_t i = 0; i < pick; ++i) {
        const auto gap = body.find("\n\n");
        if (gap == std::string_view::npos) {
            return std::nullopt;
        }
        body.remove_prefix(gap + 2);
    }
    return body.substr(0, body.find("\n\n"));
}

} // namespace

std::optional<std::string> arch_immediate_body(const ArchIntrinsic& row, long long value) {
    if (row.imm < 0) {
        return std::string(row.body);
    }
    if (value < row.imm_lo) {
        return std::nullopt;
    }
    const auto entry = value_entry(row.values, value - row.imm_lo);
    if (!entry || entry->empty()) {
        return std::nullopt;
    }
    const auto colon = entry->find(':');
    size_t pick = 0;
    for (const char c : entry->substr(0, colon)) {
        pick = pick * 10 + static_cast<size_t>(c - '0');
    }
    std::vector<std::string_view> holes;
    if (colon != std::string_view::npos) {
        auto rest = entry->substr(colon + 1);
        for (auto comma = rest.find(',');; comma = rest.find(',')) {
            holes.push_back(rest.substr(0, comma));
            if (comma == std::string_view::npos) {
                break;
            }
            rest.remove_prefix(comma + 1);
        }
    }
    // A malformed row (pick past the last template, hole index past the entry's holes, `$`
    // without `v` / digits) is caught over the whole table by arch_row_problem (ctest
    // arch-table); here it only refuses, never throws or slices another template.
    const auto templ = template_at(row.body, pick);
    if (!templ) {
        return std::nullopt;
    }
    std::string body;
    body.reserve(templ->size() + 16);
    for (size_t i = 0; i < templ->size(); ++i) {
        const char c = (*templ)[i];
        if (c != '$') {
            body += c;
        } else if (i + 1 < templ->size() && (*templ)[i + 1] == 'v') {
            body += std::to_string(value);
            ++i;
        } else {
            size_t k = 0;
            const size_t start = i;
            while (i + 1 < templ->size() && (*templ)[i + 1] >= '0' && (*templ)[i + 1] <= '9') {
                k = k * 10 + static_cast<size_t>((*templ)[++i] - '0');
            }
            if (i == start || k >= holes.size()) {
                return std::nullopt;
            }
            body += holes[k];
        }
    }
    return body;
}

std::string arch_row_problem(const ArchIntrinsic& row) {
    if (row.imm < 0) {
        return row.values.empty() ? std::string() : std::string(row.name) + ": values without imm";
    }
    if (row.values.empty()) {
        return std::string(row.name) + ": immediate row without values";
    }
    long long value = row.imm_lo;
    bool any = false;
    for (auto values = row.values;; ++value) {
        const auto semi = values.find(';');
        const auto entry = values.substr(0, semi);
        if (!entry.empty()) {
            any = true;
            const auto digits = entry.substr(0, entry.find(':'));
            if (digits.empty() ||
                digits.find_first_not_of("0123456789") != std::string_view::npos) {
                return std::string(row.name) + ": value " + std::to_string(value) +
                       ": template index `" + std::string(digits) + "`";
            }
            if (!arch_immediate_body(row, value)) {
                return std::string(row.name) + ": value " + std::to_string(value) +
                       ": template or hole out of range";
            }
        }
        if (semi == std::string_view::npos) {
            break;
        }
        values.remove_prefix(semi + 1);
    }
    return any ? std::string() : std::string(row.name) + ": no accepted value";
}

std::string arch_immediate_values(const ArchIntrinsic& row) {
    std::string text;
    auto values = row.values;
    long long value = row.imm_lo;
    long long start = 0;
    bool open = false;
    const auto close = [&](long long last) {
        if (!text.empty()) {
            text += ", ";
        }
        text += std::to_string(start);
        if (last != start) {
            text += ".." + std::to_string(last);
        }
    };
    for (;; ++value) {
        const auto semi = values.find(';');
        const bool ok = !values.substr(0, semi).empty();
        if (ok && !open) {
            start = value;
            open = true;
        } else if (!ok && open) {
            close(value - 1);
            open = false;
        }
        if (semi == std::string_view::npos) {
            break;
        }
        values.remove_prefix(semi + 1);
    }
    if (open) {
        close(value);
    }
    return text;
}

std::vector<std::string_view> split_arch_list(std::string_view list) {
    std::vector<std::string_view> parts;
    int depth = 0;
    size_t start = 0;
    for (size_t i = 0; i < list.size(); ++i) {
        const char c = list[i];
        if (c == '<' || c == '(') {
            ++depth;
        } else if (c == '>' || c == ')') {
            --depth;
        } else if (c == ',' && depth == 0) {
            parts.push_back(list.substr(start, i - start));
            start = i + 1;
        }
    }
    if (start < list.size()) {
        parts.push_back(list.substr(start));
    }
    for (auto& part : parts) {
        while (!part.empty() && part.front() == ' ') {
            part.remove_prefix(1);
        }
        while (!part.empty() && part.back() == ' ') {
            part.remove_suffix(1);
        }
    }
    return parts;
}

} // namespace crux
