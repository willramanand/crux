#include "codegen/panic_gate.hpp"

#include "codegen/cgu.hpp"
#include "crux.hpp"

#include <algorithm>
#include <cctype>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace crux {
namespace {
// The runtime callees that end the process (D1005): `crux_panic` (every check, trap and
// `panic`) and `crux_allocate` (allocation failure, P0005). Other runtime and `extern C`
// callees have no Crux body and are taken as returning (D1006).
constexpr std::string_view panic_symbol = "crux_panic", allocate_symbol = "crux_allocate";
// The graph node for a call through a function pointer (`call ... %reg(`): any target, so
// assumed to panic (D1007); never a function name (no `<` in a symbol).
constexpr std::string_view indirect_node = "<call through a function pointer>";
// An allowlist is a small hand-written file (D1008).
constexpr size_t max_allowlist_bytes = size_t{1} << 20;

bool symbol_char(char c) {
    const auto u = static_cast<unsigned char>(c);
    return std::isalnum(u) || c == '$' || c == '.' || c == '_' || c == '-';
}

// The callee of the call at `line[at..]`: `@name` / `@"name"` before `(`, the indirect node for
// `%reg(`, nullopt for an intrinsic or an unrecognized shape. Skips the result type (which
// may hold `%` / `@`-free literal structs and named types not followed by `(`).
std::optional<std::string> callee_at(std::string_view line, size_t at) {
    for (; at < line.size(); ++at) {
        const char sigil = line[at];
        if (sigil != '@' && sigil != '%') {
            continue;
        }
        size_t end = at + 1;
        std::string name;
        if (end < line.size() && line[end] == '"') {
            const auto close = line.find('"', end + 1);
            if (close == std::string_view::npos) {
                return std::nullopt;
            }
            name = std::string(line.substr(end + 1, close - end - 1));
            end = close + 1;
        } else {
            while (end < line.size() && symbol_char(line[end])) {
                ++end;
            }
            name = std::string(line.substr(at + 1, end - at - 1));
        }
        if (end >= line.size() || line[end] != '(') {
            at = end - 1; // a type name or operand: keep looking
            continue;
        }
        if (sigil == '%') {
            return std::string(indirect_node);
        }
        if (name.starts_with("llvm.")) {
            return std::nullopt;
        }
        return name;
    }
    return std::nullopt;
}

// The `define`d function's symbol on a `define ... @name(` line.
std::optional<std::string> defined_symbol(std::string_view line) {
    const auto at = line.find('@');
    if (at == std::string_view::npos) {
        return std::nullopt;
    }
    auto name = callee_at(line, at);
    if (!name || *name == indirect_node) {
        return std::nullopt;
    }
    return name;
}

// The panic code a `crux_panic` call passes (`@.panic.P0001`), else "panic".
std::string panic_code(std::string_view line) {
    const auto at = line.find("@.panic.");
    if (at == std::string_view::npos) {
        return "panic";
    }
    size_t end = at + 8;
    while (end < line.size() && std::isalnum(static_cast<unsigned char>(line[end]))) {
        ++end;
    }
    return std::string(line.substr(at + 8, end - at - 8));
}

struct Graph {
    // Defined function -> its callees in first-call order (no duplicates).
    std::unordered_map<std::string, std::vector<std::string>> calls;
    // Defined function -> the code of its first `crux_panic` call.
    std::unordered_map<std::string, std::string> panic_codes;
};

// Adds one CGU's text IR. A symbol defined in several CGUs (linkonce instances) unions its
// edges; the bodies are the same instance.
void add_module(Graph& graph, std::string_view text) {
    std::vector<std::string>* body = nullptr;
    std::string current;
    std::set<std::string> seen;
    size_t start = 0;
    while (start < text.size()) {
        auto end = text.find('\n', start);
        if (end == std::string_view::npos) {
            end = text.size();
        }
        const auto line = text.substr(start, end - start);
        start = end + 1;
        if (line.starts_with("define ")) {
            const auto name = defined_symbol(line);
            body = name ? &graph.calls[*name] : nullptr;
            current = name ? *name : std::string();
            seen.clear();
            if (body) {
                seen.insert(body->begin(), body->end());
            }
            continue;
        }
        if (line == "}") {
            body = nullptr;
            continue;
        }
        if (!body) {
            continue;
        }
        const auto call = line.find("call ");
        if (call == std::string_view::npos ||
            (call > 0 && line[call - 1] != ' ' && line[call - 1] != '\t')) {
            continue;
        }
        const auto callee = callee_at(line, call + 5);
        if (!callee) {
            continue;
        }
        if (*callee == panic_symbol && !graph.panic_codes.contains(current)) {
            graph.panic_codes.emplace(current, panic_code(line));
        }
        if (seen.insert(*callee).second) {
            body->push_back(*callee);
        }
    }
}

std::string trim(std::string_view text) {
    const auto first = text.find_first_not_of(" \t\r");
    if (first == std::string_view::npos) {
        return {};
    }
    const auto last = text.find_last_not_of(" \t\r");
    return std::string(text.substr(first, last - first + 1));
}
} // namespace

void check_panic_reachability(const Program& program, Source& report,
                              const PanicGateOptions& options) {
    // Display names (D1004): a C function by its symbol, any other as `module::name`;
    // generic instances (`<link>$g<hash>`) show their generic's name.
    std::unordered_map<std::string, std::string> display;
    std::map<std::string, std::pair<const Unit*, const Function*>> exports;
    std::unordered_map<std::string, std::string> aliases; // `pkg::lib::f` -> `lib::f`
    for (const auto& unit : program.units) {
        const auto prefix = "crux_fn_" + unit->module.name + '$';
        // The source spelling of the module path (`rhift::hash`; stored dotted). RF2.d.6
        // (F-043): a project build stores `p_<identity>.lib`; display_name spells the root
        // package's modules bare (`lib`) and a dependency's under its name (`rhift::core`).
        const std::string module = display_name(unit->module.name);
        // The root package's modules also answer to `<package>::<module>::name`.
        std::string qualified;
        if (const auto dot = unit->module.name.find('.');
            unit->module.name.starts_with("p_") && dot != std::string::npos) {
            const auto label = user_text(std::string_view(unit->module.name).substr(0, dot));
            std::string head(label);
            head += "::";
            if (!label.starts_with("p_") && !module.starts_with(head)) {
                qualified = std::move(head);
                qualified += module;
            }
        }
        for (const auto& f : unit->module.functions) {
            if (f.link_name.empty()) {
                continue;
            }
            if (f.c_abi == Function::CAbi::Extern || f.c_abi == Function::CAbi::Export) {
                display.emplace(f.link_name, f.link_name);
                if (f.c_abi == Function::CAbi::Export) {
                    exports.emplace(f.link_name, std::pair{unit.get(), &f});
                }
            } else if (f.link_name.starts_with(prefix)) {
                const auto item = f.link_name.substr(prefix.size());
                std::string shown = module;
                shown += "::";
                shown += item;
                if (!qualified.empty()) {
                    std::string alias = qualified;
                    alias += "::";
                    alias += item;
                    aliases.emplace(std::move(alias), shown);
                }
                display.emplace(f.link_name, std::move(shown));
            }
        }
    }
    const auto name_of = [&](const std::string& symbol) -> std::string {
        if (const auto found = display.find(symbol); found != display.end()) {
            return found->second;
        }
        if (const auto generic = symbol.rfind("$g"); generic != std::string::npos) {
            if (const auto found = display.find(symbol.substr(0, generic));
                found != display.end()) {
                return found->second;
            }
        }
        return symbol;
    };
    for (const auto& entry : options.entries) {
        if (!exports.contains(entry)) {
            report.fail("E0005",
                        "--deny-panic-from names no `export C fn` '" + entry +
                            "' (give the C symbol)",
                        {0, 0});
        }
    }
    // The allowlist (D1008): `name: reason` per line, `#` comments and blank lines skipped.
    // Every name must be a program function (by its display name) or `crux_allocate`, and
    // every entry needs a reason, so the file documents each accepted panic.
    std::set<std::string> allowed;
    if (!options.allowlist_path.empty()) {
        const auto text = read_file(options.allowlist_path, max_allowlist_bytes);
        std::set<std::string> known;
        for (const auto& [symbol, name] : display) {
            known.insert(name);
        }
        size_t number = 0, start = 0;
        while (start < text.size()) {
            auto end = text.find('\n', start);
            if (end == std::string::npos) {
                end = text.size();
            }
            auto line = trim(std::string_view(text).substr(start, end - start));
            start = end + 1;
            ++number;
            if (line.empty() || line.starts_with('#')) {
                continue;
            }
            auto where = options.allowlist_path;
            where += ':';
            where += std::to_string(number);
            where += ": ";
            // RF2.d.5 (F-040, D-C389): `@target::os(windows, linux) name: reason` applies on
            // those target OSes only (skipped elsewhere, so a symbol that exists on one OS
            // needs no per-OS file); `name?: reason` = optional, no error when the program has
            // no such function.
            if (line.starts_with("@target::os(")) {
                const auto close = line.find(')');
                if (close == std::string::npos) {
                    where += "`@target::os(` needs `)`: `@target::os(windows) name: reason`";
                    report.fail("E0005", where, {0, 0});
                }
                bool matches = false;
                const auto list = std::string_view(line).substr(12, close - 12);
                for (size_t at = 0; at <= list.size();) {
                    const auto comma = std::min(list.find(',', at), list.size());
                    const auto os = trim(list.substr(at, comma - at));
                    at = comma + 1;
                    if (os != "windows" && os != "linux" && os != "macos" && os != "none" &&
                        os != "uefi") {
                        where += "`@target::os(..)` takes windows, linux, macos, none or uefi";
                        report.fail("E0005", where, {0, 0});
                    }
                    matches = matches || os == std::string_view(program.target->os);
                }
                line = trim(std::string_view(line).substr(close + 1));
                if (!matches) {
                    continue;
                }
            }
            const auto colon = line.find(": ");
            auto name = trim(std::string_view(line).substr(0, colon));
            const bool optional = name.ends_with('?');
            if (optional) {
                name.pop_back();
            }
            if (const auto alias = aliases.find(name); alias != aliases.end()) {
                name = alias->second;
            }
            if (colon == std::string::npos ||
                trim(std::string_view(line).substr(colon + 2)).empty()) {
                where += "allowlist entry '";
                where += name;
                where += "' needs a reason: `name: why its panic is accepted`";
                report.fail("E0005", where, {0, 0});
            }
            if (name != allocate_symbol && !known.contains(name)) {
                if (optional) {
                    continue;
                }
                where += "allowlist names '";
                where += name;
                where += "', which is no function of the program (C functions by symbol, others "
                         "as `module::name`) and not `crux_allocate`";
                report.fail("E0005", where, {0, 0});
            }
            allowed.insert(name);
        }
    }
    // The build's own lowering: the same partition and checks give the same calls.
    LoweringOptions lowering;
    // RF2.d.6 (F-043, D1094): the gate leaves out the P0008 unsafe-precondition checks: they
    // are a dev-build debugging aid (off in release, `--unsafe-checks`), so a dev `crux check`
    // judges the same panics as the release library ships with. The dev binary keeps them.
    lowering.unsafe_checks = false;
    ReachabilityOptions reach_opts;
    reach_opts.disabled = true;
    const auto cgus = partition(program, options.release, reach_opts);
    Graph graph;
    for (size_t i = 0; i < cgus.cgus.size(); ++i) {
        add_module(graph, llvm_ir(program, cgus, i, lowering));
    }
    const auto sink = [&](const std::string& node) -> std::optional<std::string> {
        if (node == panic_symbol) {
            return std::string(panic_symbol);
        }
        if (node == allocate_symbol && !allowed.contains(std::string(allocate_symbol))) {
            return std::string(allocate_symbol) + " (P0005 allocation failure)";
        }
        if (node == indirect_node) {
            return std::string(indirect_node) + " (assumed to panic)";
        }
        return std::nullopt;
    };
    std::vector<Diagnostic> found;
    for (const auto& entry : options.entries) {
        if (allowed.contains(name_of(entry))) {
            continue;
        }
        // Breadth-first: the reported chain is a shortest one.
        std::unordered_map<std::string, std::string> parent{{entry, ""}};
        std::deque<std::string> queue{entry};
        std::optional<std::pair<std::string, std::string>> hit; // (caller, sink text)
        while (!queue.empty() && !hit) {
            const auto node = queue.front();
            queue.pop_front();
            const auto calls = graph.calls.find(node);
            if (calls == graph.calls.end()) {
                continue; // no Crux body: runtime / extern C (D1006)
            }
            for (const auto& callee : calls->second) {
                if (auto text = sink(callee)) {
                    if (callee == panic_symbol) {
                        *text += " (" + graph.panic_codes[node] + ")";
                    }
                    hit.emplace(node, *text);
                    break;
                }
                if (!parent.contains(callee) && !allowed.contains(name_of(callee))) {
                    parent.emplace(callee, node);
                    queue.push_back(callee);
                }
            }
        }
        if (!hit) {
            continue;
        }
        std::vector<std::string> chain{hit->second};
        for (auto node = hit->first; !node.empty(); node = parent[node]) {
            chain.push_back(name_of(node));
        }
        std::reverse(chain.begin(), chain.end());
        std::string path;
        for (const auto& step : chain) {
            path += (path.empty() ? "" : " -> ") + step;
        }
        const auto& [unit, function] = exports.at(entry);
        std::string message = "`export C fn` '";
        message += entry;
        message += "' can panic (--deny-panic-from): ";
        message += path;
        message += "; remove the panic or list the function in --panic-allowlist with a reason";
        Diagnostic d{"E0613", std::move(message), function->span, std::nullopt};
        if (unit->source != &report) {
            d.location = unit->source->locate(function->span);
        }
        found.push_back(std::move(d));
    }
    if (found.empty()) {
        return;
    }
    auto last = std::move(found.back());
    found.pop_back();
    for (auto& d : found) {
        report.diagnostics.push_back(std::move(d));
    }
    report.fail(std::move(last));
}
} // namespace crux
