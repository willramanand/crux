// P3.5 B0 borrow dump (docs/architecture/frontend-crux.md "P3.5 plan"): the test-only
// CRUX_INTERNAL_DUMP=borrow:<path> appends, per full borrow run that finishes
// (check_borrow_functions, not root-only), every unit's checked fns in check order with their
// borrow work units and diagnostics, as `crux-borrow-1` text, so scripts/frontend_diff.py can
// diff the C++ borrow checker against the Crux one (compiler/src/borrow/dump.cx writes the same
// body; B1-B5 add the CFG / place / loan / liveness lines per fn). A run the error limit stops
// (E0002) writes no block.
//
// Block: `file <entry path> borrow <frontend>`, then the body:
//   crux-borrow-1
//   units <n>
//   unit <i> <module name>
//     fn <link name>                      (each fn check_borrow_functions checks, in order)
//       work <units>                      (its borrow_work reading)
//       diag <code> <span> <message>      (its diagnostics)
//     fn <link name> unsupported <reason> (the Crux side: a fn the port does not cover yet)
// Strings are quoted as frontend_dump.cpp does.
#include "crux.hpp"

#include <fstream>
#include <mutex>
#include <string>
#include <vector>

namespace crux {
namespace {
const std::string& dump_path() {
    static const std::string path = [] {
        const auto value = environment_value("CRUX_INTERNAL_DUMP").value_or("");
        return value.starts_with("borrow:") ? value.substr(7) : std::string();
    }();
    return path;
}

BorrowHook borrow_hook = nullptr;

std::string quote_text(std::string_view text) {
    static constexpr char hex[] = "0123456789abcdef";
    std::string out = "\"";
    for (const char c : text) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte >= 0x20 && byte < 0x7f && c != '"' && c != '\\') {
            out += c;
        } else {
            out += "\\x";
            out += hex[byte >> 4];
            out += hex[byte & 15];
        }
    }
    return out + '"';
}

std::string cxx_body(const Program& program, const std::vector<BorrowFnRecord>& fns) {
    std::string out = "crux-borrow-1\nunits " + std::to_string(program.units.size()) + '\n';
    size_t next = 0;
    for (size_t i = 0; i < program.units.size(); ++i) {
        out += "unit " + std::to_string(i) + ' ' + quote_text(program.units[i]->module.name) + '\n';
        for (; next < fns.size() && fns[next].unit == i; ++next) {
            const auto& fn = fns[next];
            out += "  fn " + quote_text(fn.name) + '\n';
            out += "    work " + std::to_string(fn.work) + '\n';
            out += fn.diagnostics;
        }
    }
    return out;
}
} // namespace

void set_borrow_hook(BorrowHook hook) {
    borrow_hook = hook;
}

bool borrow_dump_active() {
    return !dump_path().empty();
}

std::string borrow_dump_diagnostics(const Source& source, size_t first) {
    std::string out;
    for (size_t k = first; k < source.diagnostics.size(); ++k) {
        const auto& d = source.diagnostics[k];
        out += "    diag " + d.code + ' ' + std::to_string(d.span.start) + ".." +
               std::to_string(d.span.end) + ' ' + quote_text(d.message) + '\n';
    }
    return out;
}

void write_borrow_dump(const Program& program, const std::vector<BorrowFnRecord>& fns) {
    if (!borrow_dump_active() || program.units.empty()) {
        return;
    }
    std::string body;
    const bool crux = borrow_hook != nullptr;
    if (crux) {
        std::string error;
        if (!borrow_hook(program, fns, body, error)) {
            program.units[0]->source->fail("E9000",
                                           "internal compiler error: Crux borrow checker " +
                                               error + "; please report",
                                           {0, 0});
        }
    } else {
        body = cxx_body(program, fns);
    }
    const auto block = "file " + program.units[0]->source->path + " borrow " +
                       (crux ? "crux" : "cxx") + '\n' + body;
    static std::mutex lock;
    const std::lock_guard<std::mutex> held(lock);
    std::ofstream out(dump_path(), std::ios::binary | std::ios::app);
    out.write(block.data(), static_cast<std::streamsize>(block.size()));
}
} // namespace crux
