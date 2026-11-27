#include "arch_intrinsics.hpp"

#include <span>
#include <string>
#include <unordered_map>

namespace crux {
namespace {

#define CRUX_ARCH_ROW(name, features, result, params, ir_result, ir_params, body)                  \
    {"x86_64", name, features, result, params, ir_result, ir_params, body, -1, 0, {}},
#define CRUX_ARCH_IMM_ROW(name, features, result, params, ir_result, ir_params, body, imm, lo,     \
                          values)                                                                  \
    {"x86_64", name, features, result, params, ir_result, ir_params, body, imm, lo, values},
constexpr ArchIntrinsic x86_64_rows[] = {
#include "codegen/arch_intrinsics.inc"
};
#undef CRUX_ARCH_ROW
#undef CRUX_ARCH_IMM_ROW
// H7.5 slice 3 (D-C394): `std::arch::aarch64` NEON rows, vectors as plain Simd spellings.
#define CRUX_ARCH_ROW(name, features, result, params, ir_result, ir_params, body)                  \
    {"aarch64", name, features, result, params, ir_result, ir_params, body, -1, 0, {}},
#define CRUX_ARCH_IMM_ROW(name, features, result, params, ir_result, ir_params, body, imm, lo,     \
                          values)                                                                  \
    {"aarch64", name, features, result, params, ir_result, ir_params, body, imm, lo, values},
constexpr ArchIntrinsic aarch64_rows[] = {
#include "codegen/arch_intrinsics_aarch64.inc"
};
#undef CRUX_ARCH_ROW
#undef CRUX_ARCH_IMM_ROW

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
    std::string_view templ = row.body;
    for (size_t i = 0; i < pick; ++i) {
        templ.remove_prefix(templ.find("\n\n") + 2);
    }
    templ = templ.substr(0, templ.find("\n\n"));
    std::string body;
    body.reserve(templ.size() + 16);
    for (size_t i = 0; i < templ.size(); ++i) {
        if (templ[i] != '$') {
            body += templ[i];
        } else if (i + 1 < templ.size() && templ[i + 1] == 'v') {
            body += std::to_string(value);
            ++i;
        } else {
            size_t k = 0;
            while (i + 1 < templ.size() && templ[i + 1] >= '0' && templ[i + 1] <= '9') {
                k = k * 10 + static_cast<size_t>(templ[++i] - '0');
            }
            body += holes.at(k);
        }
    }
    return body;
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
