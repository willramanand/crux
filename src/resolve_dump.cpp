// P3.3 resolve dump (docs/architecture/frontend-crux.md "Differential harness"): the test-only
// CRUX_INTERNAL_DUMP=resolve:<path> appends, after each successful load_program, the program's
// module resolution (every Unit's imports / import_paths / imported_symbols / symbol_paths /
// builtin_types, Program::order, the load order) as `crux-resolve-1` text, so
// scripts/frontend_diff.py can diff the C++ loader against the Crux resolver
// (compiler/src/names/resolve.cx writes the same body; the hook below runs it).
//
// Block: `file <entry path> program <frontend>`, then the body:
//   crux-resolve-1
//   units <n>
//   unit <i> <name> package <id> std <0|1>
//     import <alias> <unit> / path <path> <unit>
//     symbol <alias> <kind> <unit> <name> <decl span> <import span> <reexported>
//     symbol_path <path> ... (same fields)
//     builtin <alias> <internal name>
//   order <units>
//   loaded <units>
// Maps print in std::map order; strings quoted as frontend_dump.cpp does.
#include "crux.hpp"

#include <fstream>
#include <mutex>
#include <string>

namespace crux {
namespace {
const std::string& dump_path() {
    static const std::string path = [] {
        const auto value = environment_value("CRUX_INTERNAL_DUMP").value_or("");
        return value.starts_with("resolve:") ? value.substr(8) : std::string();
    }();
    return path;
}

ResolveHook resolve_hook = nullptr;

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

std::string span_text(Span span) {
    return std::to_string(span.start) + ".." + std::to_string(span.end);
}

void symbols(std::string& out, const char* label,
             const std::map<std::string, Unit::ImportedSymbol>& table) {
    for (const auto& [key, symbol] : table) {
        out += std::string("  ") + label + ' ' + quote_text(key) + ' ' +
               std::to_string(static_cast<int>(symbol.kind)) + ' ' + std::to_string(symbol.unit) +
               ' ' + quote_text(symbol.name) + ' ' + span_text(symbol.declaration_span) + ' ' +
               span_text(symbol.import_span) + (symbol.reexported ? " 1\n" : " 0\n");
    }
}
} // namespace

void set_resolve_hook(ResolveHook hook) {
    resolve_hook = hook;
}

std::string resolution_text(const Program& program) {
    std::string out = "crux-resolve-1\nunits " + std::to_string(program.units.size()) + '\n';
    for (size_t i = 0; i < program.units.size(); ++i) {
        const auto& unit = *program.units[i];
        out += "unit " + std::to_string(i) + ' ' + quote_text(unit.module.name) + " package " +
               quote_text(unit.package_id) + " std " + (unit.shipped_std ? "1" : "0") + '\n';
        for (const auto& [alias, dependency] : unit.imports) {
            out += "  import " + quote_text(alias) + ' ' + std::to_string(dependency) + '\n';
        }
        for (const auto& [path, dependency] : unit.import_paths) {
            out += "  path " + quote_text(path) + ' ' + std::to_string(dependency) + '\n';
        }
        symbols(out, "symbol", unit.imported_symbols);
        symbols(out, "symbol_path", unit.symbol_paths);
        for (const auto& [alias, name] : unit.builtin_types) {
            out += "  builtin " + quote_text(alias) + ' ' + quote_text(name) + '\n';
        }
    }
    out += "order";
    for (const auto index : program.order) {
        out += ' ' + std::to_string(index);
    }
    out += "\nloaded";
    for (size_t i = 0; i < program.units.size(); ++i) {
        out += ' ' + std::to_string(i);
    }
    return out + '\n';
}

void dump_resolution(const Program& program, const SourcePlan* plan, Source& diagnostics) {
    if (dump_path().empty() || program.units.empty()) {
        return;
    }
    std::string body;
    const char* frontend = "cxx";
    if (resolve_hook) {
        std::string error;
        if (!resolve_hook(program, plan, body, error)) {
            diagnostics.fail("E9000",
                             "internal compiler error: Crux frontend resolver " + error +
                                 "; please report",
                             {0, 0});
        }
        frontend = "crux";
    } else {
        body = resolution_text(program);
    }
    const auto block =
        "file " + program.units[0]->source->path + " program " + frontend + '\n' + body;
    static std::mutex lock;
    const std::lock_guard<std::mutex> held(lock);
    std::ofstream out(dump_path(), std::ios::binary | std::ios::app);
    out.write(block.data(), static_cast<std::streamsize>(block.size()));
}
} // namespace crux
