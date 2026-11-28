// P3.4a types dump (docs/architecture/frontend-crux.md "Differential harness"): the test-only
// CRUX_INTERNAL_DUMP=types:<path> appends, per full check, what the declare pass set (every
// unit's struct / enum nominal types and traits, constant / global / fn link names, fn generics
// with the adopted owner parameters, poisoned / placeholder flags and the unit's diagnostics
// since the check began) plus the prepare budgets, then (P3.4b) each template's resolved bounds
// after the D478 loop of Phases::signatures with that loop's diagnostics, as `crux-types-2`
// text, so scripts/frontend_diff.py can diff the C++ checker against the Crux one
// (compiler/src/check/declare.cx writes the same body; the hook below runs it before prepare).
// The block is written at the bounds point: a check stopped before it writes none.
//
// Block: `file <entry path> program <frontend>`, then the body:
//   crux-types-2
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
//     generics <struct|enum|alias> <name> <poisoned>     (each template with parameters)
//       bound <param> <copy> <plain> <share> <transfer> <linear> <traits> <interfaces..>
//     diag <code> <span> <message>                      (the bounds loop's diagnostics)
// <traits> = `-` or the copyable / borrows / mutable_borrows digits; an interface prints as
// `<owner module>.<name>`. Traits print `- -` while a type has none (declare stopped before
// it). Strings are quoted as frontend_dump.cpp does. A check the error limit stops (E0002)
// writes no block.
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

void diagnostics_since(std::string& out, const Unit& unit, const std::vector<size_t>& starts,
                       size_t i) {
    const auto& diagnostics = unit.source->diagnostics;
    for (size_t k = i < starts.size() ? starts[i] : diagnostics.size(); k < diagnostics.size();
         ++k) {
        const auto& d = diagnostics[k];
        out += "  diag " + d.code + ' ' + std::to_string(d.span.start) + ".." +
               std::to_string(d.span.end) + ' ' + quote_text(d.message) + '\n';
    }
}

// P3.4b: one template's resolve_bounds result (D478); a poisoned one prints no parameters
// (its parameters stop where the failing bound stopped them).
template <typename Template>
void bounds_of(std::string& out, const char* label, const Template& d) {
    if (d.generics.empty()) {
        return;
    }
    out += std::string("  generics ") + label + ' ' + quote_text(d.name) +
           (d.poisoned ? " 1\n" : " 0\n");
    if (d.poisoned) {
        return;
    }
    for (const auto& p : d.generics) {
        out += "    bound " + quote_text(p.name);
        for (const bool b :
             {p.copy_bound, p.plain_bound, p.share_bound, p.transfer_bound, p.linear_bound}) {
            out += b ? " 1" : " 0";
        }
        if (const auto& t = p.type.traits) {
            out += std::string(" ") + (t->copyable ? '1' : '0') + (t->borrows ? '1' : '0') +
                   (t->mutable_borrows ? '1' : '0');
        } else {
            out += " -";
        }
        for (const auto& [owner, interface] : p.interfaces) {
            out += ' ' + quote_text((owner ? owner->module.name : std::string("?")) + '.' +
                                    interface->name);
        }
        out += '\n';
    }
}

// The head and each unit's declare section (after Phases::declare).
void types_sections(const Program& program, TypesDump& dump) {
    dump.head = "crux-types-2\nbudgets " + std::to_string(program.type_name_budget) + ' ' +
                std::to_string(program.alias_result_budget) + "\nunits " +
                std::to_string(program.units.size()) + '\n';
    dump.sections.clear();
    for (size_t i = 0; i < program.units.size(); ++i) {
        const auto& unit = *program.units[i];
        const auto& module = unit.module;
        std::string out = "unit " + std::to_string(i) + ' ' + quote_text(module.name) + '\n';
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
        diagnostics_since(out, unit, dump.starts, i);
        dump.sections.push_back(std::move(out));
    }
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

void end_types_dump(const Program& program, TypesDump& dump) {
    if (dump.active && !dump.crux) {
        types_sections(program, dump);
    }
}

void begin_bounds_dump(const Program& program, TypesDump& dump) {
    dump.bound_starts.clear();
    for (const auto& unit : program.units) {
        dump.bound_starts.push_back(unit->source->diagnostics.size());
    }
}

void end_bounds_dump(const Program& program, const TypesDump& dump) {
    if (!dump.active) {
        return;
    }
    std::string body;
    if (dump.crux) {
        body = dump.body;
    } else {
        body = dump.head;
        for (size_t i = 0; i < program.units.size() && i < dump.sections.size(); ++i) {
            const auto& unit = *program.units[i];
            body += dump.sections[i];
            for (const auto& d : unit.module.structures) {
                bounds_of(body, "struct", d);
            }
            for (const auto& d : unit.module.enumerations) {
                bounds_of(body, "enum", d);
            }
            for (const auto& d : unit.module.aliases) {
                bounds_of(body, "alias", d);
            }
            diagnostics_since(body, unit, dump.bound_starts, i);
        }
    }
    const auto block = "file " + program.units[0]->source->path + " program " +
                       (dump.crux ? "crux" : "cxx") + '\n' + body;
    static std::mutex lock;
    const std::lock_guard<std::mutex> held(lock);
    std::ofstream out(dump_path(), std::ios::binary | std::ios::app);
    out.write(block.data(), static_cast<std::streamsize>(block.size()));
}
} // namespace crux
