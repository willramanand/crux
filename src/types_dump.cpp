// P3.4a types dump (docs/architecture/frontend-crux.md "Differential harness"): the test-only
// CRUX_INTERNAL_DUMP=types:<path> appends, after Phases::declare of each full check, what the
// declare pass set (every unit's struct / enum nominal types and traits, constant / global / fn
// link names, fn generics with the adopted owner parameters, poisoned / placeholder flags and
// the unit's diagnostics since the check began) plus the prepare budgets as `crux-types-1`
// text, so scripts/frontend_diff.py can diff the C++ checker against the Crux one
// (compiler/src/check/declare.cx writes the same body; the hook below runs it before prepare).
//
// Block: `file <entry path> program <frontend>`, then the body:
//   crux-types-1
//   budgets <type_name_budget> <alias_result_budget>
//   units <n>
//   unit <i> <module name>
//     struct <name> <type name> <borrows|-> <linear|-> <poisoned> <placeholder>
//     enum <name> <type name> <borrows|-> <linear|-> <poisoned> <placeholder>
//     const <name> <link name> <poisoned> <placeholder>
//     alias <name> <poisoned> <placeholder>
//     interface <name> <poisoned> <placeholder>
//     global <name> <link name>
//     fn <name> <link name> <poisoned> <placeholder> <owner generics> <generic names..>
//     diag <code> <span> <message>
// Traits print `- -` while a type has none (declare stopped before it). Strings are quoted as
// frontend_dump.cpp does. A check the error limit stops (E0002) writes no block.
#include "crux.hpp"

#include <fstream>
#include <mutex>
#include <string>

namespace crux {
namespace {
const std::string& dump_path() {
    static const std::string path = [] {
        const auto value = environment_value("CRUX_INTERNAL_DUMP").value_or("");
        return value.starts_with("types:") ? value.substr(6) : std::string();
    }();
    return path;
}

CheckHook check_hook = nullptr;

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

std::string flags(bool poisoned, bool placeholder) {
    return std::string(poisoned ? " 1" : " 0") + (placeholder ? " 1" : " 0");
}

template <typename Nominal>
void nominal(std::string& out, const char* label, const Nominal& d, bool borrows) {
    out +=
        std::string("  ") + label + ' ' + quote_text(d.name) + ' ' + quote_text(d.type.name.str());
    if (d.type.traits) {
        out += borrows ? " 1" : " 0";
        out += d.type.traits->linear ? " 1" : " 0";
    } else {
        out += " - -";
    }
    out += flags(d.poisoned, d.placeholder) + '\n';
}

std::string types_text(const Program& program, const TypesDump& dump) {
    std::string out = "crux-types-1\nbudgets " + std::to_string(program.type_name_budget) + ' ' +
                      std::to_string(program.alias_result_budget) + "\nunits " +
                      std::to_string(program.units.size()) + '\n';
    for (size_t i = 0; i < program.units.size(); ++i) {
        const auto& unit = *program.units[i];
        const auto& module = unit.module;
        out += "unit " + std::to_string(i) + ' ' + quote_text(module.name) + '\n';
        for (const auto& d : module.structures) {
            nominal(out, "struct", d, d.type.traits && d.type.traits->borrows);
        }
        for (const auto& d : module.enumerations) {
            nominal(out, "enum", d, d.type.traits && d.type.traits->borrows);
        }
        for (const auto& d : module.constants) {
            out += "  const " + quote_text(d.name) + ' ' + quote_text(d.link_name) +
                   flags(d.poisoned, d.placeholder) + '\n';
        }
        for (const auto& d : module.aliases) {
            out += "  alias " + quote_text(d.name) + flags(d.poisoned, d.placeholder) + '\n';
        }
        for (const auto& d : module.interfaces) {
            out += "  interface " + quote_text(d.name) + flags(d.poisoned, d.placeholder) + '\n';
        }
        for (const auto& d : module.globals) {
            out += "  global " + quote_text(d.name) + ' ' + quote_text(d.link_name) + '\n';
        }
        for (const auto& f : module.functions) {
            out += "  fn " + quote_text(f.name) + ' ' + quote_text(f.link_name) +
                   flags(f.poisoned, f.placeholder) + ' ' + std::to_string(f.owner_generics);
            for (const auto& g : f.generics) {
                out += ' ' + quote_text(g.name);
            }
            out += '\n';
        }
        const auto& diagnostics = unit.source->diagnostics;
        for (size_t k = i < dump.starts.size() ? dump.starts[i] : diagnostics.size();
             k < diagnostics.size(); ++k) {
            const auto& d = diagnostics[k];
            out += "  diag " + d.code + ' ' + std::to_string(d.span.start) + ".." +
                   std::to_string(d.span.end) + ' ' + quote_text(d.message) + '\n';
        }
    }
    return out;
}
} // namespace

void set_check_hook(CheckHook hook) {
    check_hook = hook;
}

TypesDump begin_types_dump(const Program& program, bool root_only) {
    TypesDump dump;
    if (dump_path().empty() || root_only || program.units.empty()) {
        return dump;
    }
    dump.active = true;
    for (const auto& unit : program.units) {
        dump.starts.push_back(unit->source->diagnostics.size());
    }
    if (check_hook) {
        std::string error;
        dump.crux = true;
        if (!check_hook(program, dump.body, error)) {
            program.units[0]->source->fail("E9000",
                                           "internal compiler error: Crux frontend checker " +
                                               error + "; please report",
                                           {0, 0});
        }
    }
    return dump;
}

void end_types_dump(const Program& program, const TypesDump& dump) {
    if (!dump.active) {
        return;
    }
    const auto block = "file " + program.units[0]->source->path + " program " +
                       (dump.crux ? "crux" : "cxx") + '\n' +
                       (dump.crux ? dump.body : types_text(program, dump));
    static std::mutex lock;
    const std::lock_guard<std::mutex> held(lock);
    std::ofstream out(dump_path(), std::ios::binary | std::ios::app);
    out.write(block.data(), static_cast<std::streamsize>(block.size()));
}
} // namespace crux
