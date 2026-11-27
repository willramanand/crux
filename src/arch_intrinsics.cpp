#include "arch_intrinsics.hpp"

#include <span>
#include <string>
#include <unordered_map>

namespace crux {
namespace {

#define CRUX_ARCH_ROW(name, features, result, params, ir_result, ir_params, body)                  \
    {"x86_64", name, features, result, params, ir_result, ir_params, body},
constexpr ArchIntrinsic x86_64_rows[] = {
#include "codegen/arch_intrinsics.inc"
};
#undef CRUX_ARCH_ROW
// H7.5 slice 3 (D-C394): `std::arch::aarch64` NEON rows, vectors as plain Simd spellings.
#define CRUX_ARCH_ROW(name, features, result, params, ir_result, ir_params, body)                  \
    {"aarch64", name, features, result, params, ir_result, ir_params, body},
constexpr ArchIntrinsic aarch64_rows[] = {
#include "codegen/arch_intrinsics_aarch64.inc"
};
#undef CRUX_ARCH_ROW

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
