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
//     fn <link name>                      (the unit's fns check_borrow_functions checks, in order)
//       forward <blocks> <edges>          (B1 `cfg_text`: its borrow_cfg graphs)
//         b <i> <branch>[@level] [head] succ <..> steps <..>
//         scope <i> <symbols>
//       rank <per block>
//       live <blocks> <edges>
//         b <i> [head] succ <..> ins <..> in <..>   (B2 instructions: E<sym> evaluate, U<sym>
//                                          use without a record point, K<sym>, B before, A
//                                          after, M arm; B3 live-in symbols, `symbol_set`)
//       addressed <symbols>               (B2: A, the loan path roots)
//       ref <symbol> <symbols>            (B2: its D769 referents, non-empty only)
//       work <units>                      (its borrow_work reading)
//       diag <code> <span> <message>      (its diagnostics)
//     fn <link name> unsupported <reason> (the Crux side: a fn the port does not cover yet)
//       unsupported <reason>              (the Crux side: the work / diag lines it does not
//                                          cover yet, in their place)
// Strings are quoted as frontend_dump.cpp does.
#include "borrow_cfg.hpp"
#include "borrow_ssa.hpp"
#include "crux.hpp"

#include <algorithm>
#include <cstdint>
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

// A sorted symbol set: ` <ids>` up to 16, else ` #<count>:<hash>` (FNV-1a 32 over each id's
// four little-endian bytes, 8 hex digits), so a wide body's dump stays O(blocks).
std::string symbol_set(const std::vector<int>& symbols) {
    std::string out;
    if (symbols.size() <= 16) {
        for (const int symbol : symbols) {
            out += ' ' + std::to_string(symbol);
        }
        return out;
    }
    uint32_t hash = 2166136261U;
    for (const int symbol : symbols) {
        const auto value = static_cast<uint32_t>(symbol);
        for (int k = 0; k < 4; ++k) {
            hash = (hash ^ ((value >> (8 * k)) & 0xff)) * 16777619U;
        }
    }
    static constexpr char hex[] = "0123456789abcdef";
    out = " #" + std::to_string(symbols.size()) + ':';
    for (int k = 7; k >= 0; --k) {
        out += hex[(hash >> (4 * k)) & 15];
    }
    return out;
}

// P3.5 B1: the two graphs borrow_cfg.cpp builds for one body. The forward (loan pass) graph per
// block: branch kind (with its level unless `goto`), loop head, successors in order, steps as
// <letter><level> (Close `C<level>:<scope>/<count>`); its scopes' symbols; the forward_rank of
// each block (`-` unreachable); then the liveness graph's blocks (loop head, successors).
std::string cfg_text(Stmt& body) {
    static constexpr const char* branches[] = {"goto", "if", "loop", "match"};
    static constexpr char steps[] = "ESCPHAGRN"; // Step::Kind order
    std::string out;
    const auto forward = borrow_cfg::build_forward(body);
    size_t edges = 0;
    for (uint32_t i = 0; i < forward.blocks.size(); ++i) {
        edges += forward.blocks[i].succ_count;
    }
    out +=
        "    forward " + std::to_string(forward.blocks.size()) + ' ' + std::to_string(edges) + '\n';
    for (uint32_t i = 0; i < forward.blocks.size(); ++i) {
        const auto& block = forward.blocks[i];
        out += "      b " + std::to_string(i) + ' ' + branches[block.branch];
        if (block.branch != borrow_cfg::ForwardBlock::Goto) {
            out += '@' + std::to_string(block.level);
        }
        out += block.loop_head ? " head succ" : " succ";
        for (const uint32_t to : forward.block_successors(i)) {
            out += ' ' + std::to_string(to);
        }
        out += " steps";
        for (const auto& step : forward.block_steps(i)) {
            out += ' ';
            out += steps[step.kind];
            out += std::to_string(step.level);
            if (step.kind == borrow_cfg::Step::Close) {
                out += ':' + std::to_string(step.scope) + '/' + std::to_string(step.count);
            }
        }
        out += '\n';
    }
    for (uint32_t i = 0; i < forward.scope_counts.size(); ++i) {
        out += "      scope " + std::to_string(i);
        for (const int symbol : forward.scope_symbols(i)) {
            out += ' ' + std::to_string(symbol);
        }
        out += '\n';
    }
    out += "    rank";
    for (const uint32_t rank : borrow_cfg::forward_rank(forward)) {
        out += rank == UINT32_MAX ? std::string(" -") : ' ' + std::to_string(rank);
    }
    out += '\n';
    const auto live = borrow_cfg::build(body);
    const borrow_ssa::Liveness liveness(live, [](uint64_t) {});
    std::vector<int> used = liveness.used_symbols();
    std::sort(used.begin(), used.end());
    edges = 0;
    for (uint32_t i = 0; i < live.blocks.size(); ++i) {
        edges += live.blocks[i].succ_count;
    }
    out += "    live " + std::to_string(live.blocks.size()) + ' ' + std::to_string(edges) + '\n';
    static constexpr char instructions[] = "EKBAM"; // Instruction::Kind order
    for (uint32_t i = 0; i < live.blocks.size(); ++i) {
        const auto& block = live.blocks[i];
        out += "      b " + std::to_string(i) + (block.loop_head ? " head succ" : " succ");
        for (const uint32_t to : live.block_successors(i)) {
            out += ' ' + std::to_string(to);
        }
        // B2: the instructions; a use without a record point (a drop / referent use) is `U`.
        out += " ins";
        for (const auto& step : live.block_instructions(i)) {
            const bool use = step.kind == borrow_cfg::Instruction::Evaluate && !step.expr;
            out += ' ';
            out += use ? 'U' : instructions[step.kind];
            if (step.kind == borrow_cfg::Instruction::Evaluate ||
                step.kind == borrow_cfg::Instruction::Kill) {
                out += std::to_string(step.symbol);
            }
        }
        // B3: the symbols live into the block (live at its entry point).
        const uint32_t entry = liveness.entry_point(static_cast<uint32_t>(i));
        std::vector<int> in;
        for (const int symbol : used) {
            if (liveness.live(symbol, entry)) {
                in.push_back(symbol);
            }
        }
        out += " in" + (entry == borrow_ssa::none ? std::string(" -") : symbol_set(in)) + '\n';
    }
    // B2: A (the loan path roots) and the D769 referents per borrow-carrying local.
    out += "    addressed";
    for (const int symbol : live.addressed) {
        out += ' ' + std::to_string(symbol);
    }
    out += '\n';
    for (size_t i = 0; i < live.referent_counts.size(); ++i) {
        const auto refs = live.symbol_referents(i);
        if (refs.empty()) {
            continue;
        }
        out += "    ref " + std::to_string(i);
        for (const int symbol : refs) {
            out += ' ' + std::to_string(symbol);
        }
        out += '\n';
    }
    return out;
}

std::string cxx_body(const Program& program, const std::vector<BorrowFnRecord>& fns) {
    std::string out = "crux-borrow-1\nunits " + std::to_string(program.units.size()) + '\n';
    const auto units = borrow_dump_by_unit(program, fns);
    for (size_t i = 0; i < program.units.size(); ++i) {
        out += "unit " + std::to_string(i) + ' ' + quote_text(program.units[i]->module.name) + '\n';
        for (const size_t k : units[i]) {
            const auto& fn = fns[k];
            out += "  fn " + quote_text(fn.name) + '\n';
            if (fn.function && fn.function->body) {
                out += cfg_text(*fn.function->body);
            }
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

std::vector<std::vector<size_t>> borrow_dump_by_unit(const Program& program,
                                                     const std::vector<BorrowFnRecord>& fns) {
    std::vector<std::vector<size_t>> units(program.units.size());
    for (size_t k = 0; k < fns.size(); ++k) {
        if (fns[k].unit < units.size()) {
            units[fns[k].unit].push_back(k);
        }
    }
    return units;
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
        // P3.5 B4 (D-P3.191): the related notes in report order, at their byte spans.
        for (const auto& [location, message] : d.related) {
            out += "      related " + std::to_string(location.bytes.start) + ".." +
                   std::to_string(location.bytes.end) + ' ' + quote_text(message) + '\n';
        }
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
                                           "internal compiler error: Crux borrow checker " + error +
                                               "; please report",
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
