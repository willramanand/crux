// P3.4a types dump (docs/architecture/frontend-crux.md "Differential harness"): the test-only
// CRUX_INTERNAL_DUMP=types:<path> appends, per full check, what the declare pass set (every
// unit's struct / enum nominal types and traits, constant / global / fn link names, fn generics
// with the adopted owner parameters, poisoned / placeholder flags and the unit's diagnostics
// since the check began) plus the prepare budgets, then (P3.4b) each template's resolved bounds
// after the D478 loop of Phases::signatures with that loop's diagnostics, then (P3.4b s3) each
// struct / enum's resolved field types after the unit's field loops with their diagnostics, as
// `crux-types-3` text, so scripts/frontend_diff.py can diff the C++ checker against the Crux one
// (compiler/src/check/declare.cx writes the same body; the hook below runs it before prepare).
// The block is written after the deferred instance bound checks that end Phases::signatures: a
// check stopped before them writes none.
//
// Block: `file <entry path> program <frontend>`, then the body:
//   crux-types-3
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
//     fields <struct|enum> <name> <poisoned>              (each struct, then each enum)
//       field <name> <type name>                          (a struct's, unless poisoned)
//       variant <name>                                    (an enum's, unless poisoned)
//         field <name> <type name>
//     diag <code> <span> <message>                      (the field loops' diagnostics)
//     sig <name> <poisoned>                               (each fn, P3.4b s4)
//       bound <param> ...                                 (its generics, as above)
//       param <name> <type name>
//       result <type name> <never>
//     diag <code> <span> <message>     (the interface / impl target / fn loops' diagnostics)
//     conform statement <poisoned>          (each statement record, P3.4b s7)
//     conform list <poisoned>               (each list conformance)
//     assoc <poisoned>                      (each module-scope `type T.Name = X;`)
//     diag <code> <span> <message>      (check_statements + check_conformances +
//                                         check_unclaimed_consts diagnostics)
//     diag <code> <span> <message>      (check_associated_bounds, check_c_twins, HX1.4
//                                         import binds: P3.4b s8 L1)
//     requests <n>        (P3.4b: the unit's deferred concrete instance / alias bound checks,
//                          only when n > 0)
//     diag <code> <span> <message>      (check_instance_bounds diagnostics)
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

// One `bound` line per resolved parameter (template or fn generics).
void bounds_lines(std::string& out, const std::vector<GenericParam>& generics) {
    for (const auto& p : generics) {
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

// P3.4b: one template's resolve_bounds result (D478); a poisoned one prints no parameters
// (its parameters stop where the failing bound stopped them).
template <typename Template>
void bounds_of(std::string& out, const char* label, const Template& d) {
    if (d.generics.empty()) {
        return;
    }
    out += std::string("  generics ") + label + ' ' + quote_text(d.name) +
           (d.poisoned ? " 1\n" : " 0\n");
    if (!d.poisoned) {
        bounds_lines(out, d.generics);
    }
}

// The head and each unit's declare section (after Phases::declare).
void types_sections(const Program& program, TypesDump& dump) {
    dump.head = "crux-types-3\nbudgets " + std::to_string(program.type_name_budget) + ' ' +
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

// P3.4a c2 bodies block (docs/architecture/frontend-crux.md D-P3.70): after Phases::bodies,
// `file <entry path> bodies <frontend>`, then
//   crux-bodies-1
//   unit <i> <module name>
//     body <name> [skipped | failed]  (each module fn; skipped = Checker::run checked none)
//       s <Stmt::Kind> <name> <type>   (a checked body's tree in preorder, 2 spaces a level:
//         e <Expr::Kind> <text> <start>..<end> <type>   Stmt children init, condition,
//                                       place, expr, statements, body, otherwise, increment)
//     diag <code> <span> <message>     (the bodies diagnostics inside the fn's span)
//     rest                             (diagnostics inside no fn's span follow)
// Kinds are the enum numbers; the tree is the checked one (coerce casts, compound-assign
// Binary + PlaceValue in place). The Crux checker writes `body <name> unsupported <reason>`
// where it punts (frontend_diff takes the C++ section).
namespace {
// The Crux text after the declare / bounds / fields / signatures text goes to the bodies
// block (crux side: compiler/src/check/body.cx appends it after a marker line).
void split_bodies(TypesDump& dump) {
    static constexpr std::string_view marker = "crux-bodies-1\n";
    const auto at = dump.body.starts_with(marker) ? 0 : dump.body.find("\ncrux-bodies-1\n");
    if (at == std::string::npos) {
        return;
    }
    const size_t from = at == 0 ? 0 : at + 1;
    dump.bodies = dump.body.substr(from);
    dump.body.resize(from);
}

void expr_lines(std::string& out, const Expr& e, size_t depth) {
    out.append(depth * 2, ' ');
    out += "e " + std::to_string(static_cast<int>(e.kind)) + ' ' + quote_text(e.text) + ' ' +
           std::to_string(e.span.start) + ".." + std::to_string(e.span.end) + ' ' +
           quote_text(e.type.name.str()) + '\n';
    for (const auto& a : e.args) {
        if (a) {
            expr_lines(out, *a, depth + 1);
        }
    }
}

void stmt_lines(std::string& out, const Stmt& st, size_t depth) {
    out.append(depth * 2, ' ');
    out += "s " + std::to_string(static_cast<int>(st.kind)) + ' ' + quote_text(st.name) + ' ' +
           quote_text(st.type.name.str()) + '\n';
    if (st.init) {
        stmt_lines(out, *st.init, depth + 1);
    }
    for (const auto* e : {st.condition.get(), st.place.get(), st.expr.get()}) {
        if (e) {
            expr_lines(out, *e, depth + 1);
        }
    }
    for (const auto& child : st.statements) {
        stmt_lines(out, *child, depth + 1);
    }
    for (const auto* child : {st.body.get(), st.otherwise.get(), st.increment.get()}) {
        if (child) {
            stmt_lines(out, *child, depth + 1);
        }
    }
}

// The innermost module fn whose span holds `span` (closures nest in their parent), else none.
const Function* owner_of(const Module& module, Span span) {
    const Function* best = nullptr;
    for (const auto& f : module.functions) {
        if (f.span.start <= span.start && span.end <= f.span.end &&
            (!best || best->span.end - best->span.start > f.span.end - f.span.start)) {
            best = &f;
        }
    }
    return best;
}

std::string bodies_text(const Program& program, const TypesDump& dump) {
    std::string out = "crux-bodies-1\n";
    for (size_t i = 0; i < program.units.size(); ++i) {
        const auto& unit = *program.units[i];
        out += "unit " + std::to_string(i) + ' ' + quote_text(unit.module.name) + '\n';
        const auto& diagnostics = unit.source->diagnostics;
        const size_t first = i < dump.body_starts.size() ? dump.body_starts[i] : diagnostics.size();
        std::vector<const Function*> owners;
        for (size_t k = first; k < diagnostics.size(); ++k) {
            owners.push_back(owner_of(unit.module, diagnostics[k].span));
        }
        const auto diag = [&](size_t k) {
            const auto& d = diagnostics[k];
            out += "  diag " + d.code + ' ' + std::to_string(d.span.start) + ".." +
                   std::to_string(d.span.end) + ' ' + quote_text(d.message) + '\n';
        };
        const auto* log = i < dump.body_logs.size() ? &dump.body_logs[i] : nullptr;
        for (const auto& f : unit.module.functions) {
            out += "  body " + quote_text(f.name);
            const std::pair<const Function*, bool>* entry = nullptr;
            for (size_t k = 0; log && k < log->size(); ++k) {
                if ((*log)[k].first == &f) {
                    entry = &(*log)[k];
                }
            }
            if (!entry || !f.body) {
                out += " skipped\n";
            } else if (!entry->second) {
                out += " failed\n";
            } else {
                out += '\n';
                stmt_lines(out, *f.body, 2);
            }
            for (size_t k = first; k < diagnostics.size(); ++k) {
                if (owners[k - first] == &f) {
                    diag(k);
                }
            }
        }
        bool rest = false;
        for (size_t k = first; k < diagnostics.size(); ++k) {
            if (!owners[k - first]) {
                if (!rest) {
                    out += "  rest\n";
                    rest = true;
                }
                diag(k);
            }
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
        split_bodies(dump);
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

void end_bounds_dump(const Program& program, TypesDump& dump) {
    if (!dump.active || dump.crux) {
        return;
    }
    for (size_t i = 0; i < program.units.size() && i < dump.sections.size(); ++i) {
        const auto& unit = *program.units[i];
        auto& out = dump.sections[i];
        for (const auto& d : unit.module.structures) {
            bounds_of(out, "struct", d);
        }
        for (const auto& d : unit.module.enumerations) {
            bounds_of(out, "enum", d);
        }
        for (const auto& d : unit.module.aliases) {
            bounds_of(out, "alias", d);
        }
        diagnostics_since(out, unit, dump.bound_starts, i);
    }
}

void begin_fields_dump(const Program& program, TypesDump& dump, size_t unit) {
    if (!dump.active || dump.crux || unit >= program.units.size()) {
        return;
    }
    // Only this unit's mark: Phases::signatures resolves every unit's requirements before any
    // unit's fns, so the marks of several units are live at once.
    dump.field_starts.resize(program.units.size());
    dump.field_starts[unit] = program.units[unit]->source->diagnostics.size();
}

// P3.4b s3: one unit's struct / enum field types after its field loops (a poisoned
// declaration prints no fields: they stop where the failing one stopped them).
void end_fields_unit(const Program& program, TypesDump& dump, size_t unit) {
    if (!dump.active || dump.crux || unit >= dump.sections.size()) {
        return;
    }
    auto& out = dump.sections[unit];
    const auto field = [&](const char* indent, const Field& f) {
        out += std::string(indent) + "field " + quote_text(f.name) + ' ' +
               quote_text(f.type.name.str()) + '\n';
    };
    for (const auto& d : program.units[unit]->module.structures) {
        out += "  fields struct " + quote_text(d.name) + (d.poisoned ? " 1\n" : " 0\n");
        if (!d.poisoned) {
            for (const auto& f : d.fields) {
                field("    ", f);
            }
        }
    }
    for (const auto& d : program.units[unit]->module.enumerations) {
        out += "  fields enum " + quote_text(d.name) + (d.poisoned ? " 1\n" : " 0\n");
        if (!d.poisoned) {
            for (const auto& v : d.variants) {
                out += "    variant " + quote_text(v.name) + '\n';
                for (const auto& f : v.fields) {
                    field("      ", f);
                }
            }
        }
    }
    diagnostics_since(out, *program.units[unit], dump.field_starts, unit);
}

// P3.4b s4: one unit's fn signatures after the interface / impl target / fn / globals loops
// of Phases::signatures (a poisoned fn prints no bounds, parameters or result), then its
// `extern C let / var` and `static` storage (a poisoned one prints no link name or type).
void end_signatures_unit(const Program& program, TypesDump& dump, size_t unit) {
    if (!dump.active || dump.crux || unit >= dump.sections.size()) {
        return;
    }
    auto& out = dump.sections[unit];
    for (const auto& f : program.units[unit]->module.functions) {
        if (f.default_body_template) {
            continue; // UA step 4: synthesized from an interface default body, not declared
        }
        out += "  sig " + quote_text(f.name) + (f.poisoned ? " 1\n" : " 0\n");
        if (f.poisoned) {
            continue;
        }
        bounds_lines(out, f.generics);
        for (const auto& p : f.parameters) {
            out += "    param " + quote_text(p.name) + ' ' + quote_text(p.type.name.str()) + '\n';
        }
        out += "    result " + quote_text(f.result.name.str()) + (f.never_result ? " 1\n" : " 0\n");
    }
    for (const auto& g : program.units[unit]->module.globals) {
        if (!g.c_extern && !g.is_static) {
            continue;
        }
        out += "  storage " + quote_text(g.name);
        if (g.poisoned) {
            out += " 1\n";
            continue;
        }
        out += " 0 " + quote_text(g.link_name) + ' ' + quote_text(g.type.name.str()) +
               (g.dllimport ? " 1\n" : " 0\n");
    }
    diagnostics_since(out, *program.units[unit], dump.field_starts, unit);
    dump.field_starts[unit] = program.units[unit]->source->diagnostics.size();
}

// P3.4b s7: one unit's conformance checks (check_statements, then check_conformances): each
// statement record's and list conformance's poisoned flag, each module-scope associated
// definition's, then those checks' diagnostics. Lines only for a unit that has any of them.
void end_conformances_unit(const Program& program, TypesDump& dump, size_t unit) {
    if (!dump.active || dump.crux || unit >= dump.sections.size()) {
        return;
    }
    auto& out = dump.sections[unit];
    const auto& module = program.units[unit]->module;
    for (const auto& s : module.statement_records) {
        out += s.poisoned ? "  conform statement 1\n" : "  conform statement 0\n";
    }
    for (const auto& d : module.conformances) {
        if (!d.statement) {
            out += d.poisoned ? "  conform list 1\n" : "  conform list 0\n";
        }
    }
    for (const auto& d : module.associated_definitions) {
        if (!d.statement) {
            out += d.poisoned ? "  assoc 1\n" : "  assoc 0\n";
        }
    }
    diagnostics_since(out, *program.units[unit], dump.field_starts, unit);
}

void begin_late_dump(const Program& program, TypesDump& dump) {
    if (!dump.active || dump.crux) {
        return;
    }
    dump.late_starts.clear();
    for (const auto& unit : program.units) {
        dump.late_starts.push_back(unit->source->diagnostics.size());
    }
}

void functions_dump(const Program& program, TypesDump& dump, size_t unit, size_t mark) {
    if (!dump.active || dump.crux || unit >= program.units.size() || unit >= dump.sections.size()) {
        return;
    }
    const std::vector<size_t> starts(unit + 1, mark);
    diagnostics_since(dump.sections[unit], *program.units[unit], starts, unit);
}

void begin_instances_dump(const Program& program, TypesDump& dump) {
    if (!dump.active || dump.crux) {
        return;
    }
    // P3.4b s8 L1: check_associated_bounds / check_c_twins / HX1.4 import binds, per unit.
    for (size_t i = 0;
         i < program.units.size() && i < dump.sections.size() && i < dump.late_starts.size(); ++i) {
        diagnostics_since(dump.sections[i], *program.units[i], dump.late_starts, i);
    }
    dump.request_counts.assign(program.units.size(), 0);
    dump.field_starts.clear();
    const auto count = [&](const Unit* use) {
        for (size_t i = 0; i < program.units.size(); ++i) {
            if (program.units[i].get() == use) {
                ++dump.request_counts[i];
            }
        }
    };
    for (const auto& [name, use, span] : program.instance_bound_checks) {
        count(use);
    }
    for (const auto& [alias, args, use, span] : program.alias_bound_checks) {
        count(use);
    }
    for (const auto& unit : program.units) {
        dump.field_starts.push_back(unit->source->diagnostics.size());
    }
}

// P3.4b: each unit's deferred instance requests (instance_bound_checks + alias_bound_checks
// it is the use unit of), then the diagnostics of their checks. Lines only for a unit with any.
void end_instances_dump(const Program& program, TypesDump& dump) {
    if (!dump.active || dump.crux) {
        return;
    }
    for (size_t i = 0; i < program.units.size() && i < dump.sections.size(); ++i) {
        auto& out = dump.sections[i];
        if (i < dump.request_counts.size() && dump.request_counts[i] != 0) {
            out += "  requests " + std::to_string(dump.request_counts[i]) + '\n';
        }
        diagnostics_since(out, *program.units[i], dump.field_starts, i);
    }
}

void end_fields_dump(const Program& program, const TypesDump& dump) {
    if (!dump.active) {
        return;
    }
    std::string body;
    if (dump.crux) {
        body = dump.body;
    } else {
        body = dump.head;
        for (const auto& section : dump.sections) {
            body += section;
        }
    }
    const auto block = "file " + program.units[0]->source->path + " program " +
                       (dump.crux ? "crux" : "cxx") + '\n' + body;
    static std::mutex lock;
    const std::lock_guard<std::mutex> held(lock);
    std::ofstream out(dump_path(), std::ios::binary | std::ios::app);
    out.write(block.data(), static_cast<std::streamsize>(block.size()));
}

void begin_bodies_dump(const Program& program, TypesDump& dump) {
    if (!dump.active || dump.crux) {
        return;
    }
    dump.body_starts.clear();
    for (const auto& unit : program.units) {
        dump.body_starts.push_back(unit->source->diagnostics.size());
    }
    dump.body_logs.assign(program.units.size(), {});
}

void end_bodies_dump(const Program& program, const TypesDump& dump) {
    if (!dump.active || (dump.crux && dump.bodies.empty())) {
        return;
    }
    const auto block = "file " + program.units[0]->source->path + " bodies " +
                       (dump.crux ? "crux" : "cxx") + '\n' +
                       (dump.crux ? dump.bodies : bodies_text(program, dump));
    static std::mutex lock;
    const std::lock_guard<std::mutex> held(lock);
    std::ofstream out(dump_path(), std::ios::binary | std::ios::app);
    out.write(block.data(), static_cast<std::streamsize>(block.size()));
}
} // namespace crux
