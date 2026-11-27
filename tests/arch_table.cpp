// H7.5 slice 4 review: every generated std::arch row is well formed (arch_row_problem over
// both whole tables), and a malformed immediate row refuses instead of throwing or slicing
// another template.
#include "arch_intrinsics.hpp"

#include <cstdio>
#include <exception>
#include <string>

namespace {

int failures = 0;

void expect(bool ok, const std::string& what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
        ++failures;
    }
}

crux::ArchIntrinsic imm_row(std::string_view body, std::string_view values) {
    return {"x86_64",      "_test", "", "M128", "M128,i32", "<4 x float>",
            "<4 x float>", body,    1,  0,      values};
}

int run() {
    for (const char* arch : {"x86_64", "aarch64"}) {
        size_t rows = 0;
        size_t immediates = 0;
        for (const auto* row : crux::arch_intrinsics(arch)) {
            ++rows;
            immediates += row->imm >= 0 ? 1 : 0;
            const auto problem = crux::arch_row_problem(*row);
            expect(problem.empty(), std::string(arch) + " " + problem);
            // H7 phase-end nit: every accepted immediate gives a whole body (no hole left,
            // ends in one `ret`); the generator window is 256 values.
            for (long long value = row->imm_lo; row->imm >= 0 && value < row->imm_lo + 256;
                 ++value) {
                const auto body = crux::arch_immediate_body(*row, value);
                if (body) {
                    const auto last = body->rfind('\n');
                    const auto tail = last == std::string::npos ? *body : body->substr(last + 1);
                    expect(body->find('$') == std::string::npos && tail.starts_with("ret"),
                           std::string(arch) + " " + std::string(row->name) + " value " +
                               std::to_string(value) + ": body shape");
                }
            }
        }
        expect(rows > 2000 && immediates > 500,
               std::string(arch) + ": table too small: " + std::to_string(rows) + " rows, " +
                   std::to_string(immediates) + " immediate");
    }
    // Well formed: template 1 with hole 0, `$v` the value.
    const auto good = imm_row("ret $v\n\nshuffle $0, $v", ";1:x");
    expect(crux::arch_row_problem(good).empty(), "good row flagged");
    expect(crux::arch_immediate_body(good, 1) == std::string("shuffle x, 1"), "good row body");
    expect(!crux::arch_immediate_body(good, 0), "refused value accepted");
    expect(!crux::arch_immediate_body(good, 2), "value past the list accepted");
    // Malformed: template past the last, hole past the entry's holes, bad index text.
    for (const auto values : {"2", "1", "1:x;0:y", "x"}) {
        const auto bad = imm_row("ret $v\n\nshuffle $0, $1", values);
        expect(!crux::arch_row_problem(bad).empty(),
               std::string("malformed row not flagged: ") + values);
    }
    expect(!crux::arch_immediate_body(imm_row("a\n\nb", "2"), 0), "template past the end");
    expect(!crux::arch_immediate_body(imm_row("op $3", "0:a"), 0), "hole past the end");
    expect(!crux::arch_immediate_body(imm_row("op $", "0"), 0), "bare $");
    if (failures == 0) {
        std::puts("arch-table: ok");
    }
    return failures == 0 ? 0 : 1;
}
} // namespace

// A throw (allocation, a malformed table row) is a clean failure, never an escaped exception
// (clang-tidy bugprone-exception-escape).
int main() {
    try {
        return run();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "arch-table: %s\n", error.what());
    } catch (...) {
        std::fprintf(stderr, "arch-table: unknown exception\n");
    }
    return 2;
}
