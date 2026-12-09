// P3.4a checker seam (docs/architecture/frontend-crux.md, D-P3.33): exports every unit's Module
// as an AST arena, builds the program facts (compiler/src/check/declare.cx `begin` has the word
// format) and runs cxf_check, whose `crux-types-3` dump body src/types_dump.cpp writes under
// --frontend=crux. Shadow mode: the C++ checker still checks; a unit the arena format cannot
// carry goes over as not exported (the Crux side counts it unsupported).
#include "codegen/pool.hpp"
#include "crux.hpp"
#include "cxf_abi.h"
#include "frontend_cx/ast_schema.hpp"
#include "frontend_cx/bridge.hpp"
#include "frontend_cx/host.hpp"
#include "hash.hpp"
#include "summary.hpp"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace crux::frontend_cx {
namespace {
constexpr uint32_t facts_format = 6;

uint32_t narrow(size_t value) {
    return value > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(value);
}

struct Facts {
    std::vector<uint32_t> words;
    std::string bytes;

    void wide(uint64_t value) {
        words.push_back(static_cast<uint32_t>(value));
        words.push_back(static_cast<uint32_t>(value >> 32));
    }
    // A string: its (start, end) words.
    void global(std::string_view text) {
        words.push_back(narrow(bytes.size()));
        bytes += text;
        words.push_back(narrow(bytes.size()));
    }
};

// One unit's arena, or none (exported = false) when the format cannot carry its Module.
struct Exported {
    ast::Arena arena;
    bool exported = false;
};

Facts program_facts(const Program& program, const std::vector<Exported>& arenas) {
    Facts facts;
    size_t source_bytes = 0;
    for (const auto& unit : program.units) {
        source_bytes += unit->source->text.size();
    }
    facts.words = {facts_format, narrow(program.units.size())};
    facts.wide(error_limit());
    facts.wide(program.type_name_budget);
    facts.wide(program.alias_result_budget);
    facts.wide(source_bytes);
    for (size_t i = 0; i < program.units.size(); ++i) {
        const auto& unit = *program.units[i];
        facts.words.push_back(arenas[i].exported ? 1 : 0);
        facts.words.push_back(unit.shipped_std ? 1 : 0);
        facts.words.push_back(narrow(unit.source->diagnostics.size()));
        facts.words.push_back(narrow(unit.imports.size()));
        for (const auto& [alias, target] : unit.imports) {
            facts.global(alias);
            facts.words.push_back(narrow(target)); // format 3: exact_unit
        }
        facts.words.push_back(narrow(unit.builtin_types.size()));
        for (const auto& [alias, name] : unit.builtin_types) {
            facts.global(alias);
            facts.global(name);
        }
        // Format 2: the unit's source text (doc_comment_above, marker overrides) and its
        // symbol imports as imported_symbol sees them (alias keys, then path keys no alias
        // shadows): key + ImportedSymbol::Kind. Format 3 (P3.4b exact_member /
        // imported_interface): + the defining unit, the real name and flags (1 = reexported,
        // 2 = a symbol_paths key), then the logical module name and the import paths.
        facts.global(unit.source->text);
        struct Symbol {
            std::string_view key;
            const Unit::ImportedSymbol* symbol;
            uint32_t path;
        };
        std::vector<Symbol> symbols;
        symbols.reserve(unit.imported_symbols.size() + unit.symbol_paths.size());
        for (const auto& [key, symbol] : unit.imported_symbols) {
            symbols.push_back({key, &symbol, 0});
        }
        for (const auto& [key, symbol] : unit.symbol_paths) {
            if (!unit.imported_symbols.contains(key)) {
                symbols.push_back({key, &symbol, 2});
            }
        }
        facts.words.push_back(narrow(symbols.size()));
        for (const auto& s : symbols) {
            facts.global(s.key);
            facts.words.push_back(static_cast<uint32_t>(s.symbol->kind));
            facts.words.push_back(narrow(s.symbol->unit));
            facts.global(s.symbol->name);
            facts.words.push_back((s.symbol->reexported ? 1U : 0U) | s.path);
        }
        std::string_view logical = unit.module.name;
        if (!unit.package_id.empty()) {
            logical.remove_prefix(std::min(logical.size(), unit.package_id.size() + 1));
        }
        facts.global(logical);
        facts.words.push_back(narrow(unit.import_paths.size()));
        for (const auto& [path, target] : unit.import_paths) {
            facts.global(path);
            facts.words.push_back(narrow(target));
        }
    }
    // Format 4: the target's C scalar facts (target.cpp c_scalar_type): 1 = LLP64 `long`
    // (Windows), 2 = unsigned plain `char`, 4 = a target (none: C scalar names do not resolve).
    // Format 5 (c_aggregate_rule for C records by value): 8 = x86_64, 16 = aarch64.
    uint32_t target = 0;
    if (program.target) {
        const std::string_view os = program.target->os, arch = program.target->arch;
        target = 4U | (os == "windows" ? 1U : 0U) | (arch == "aarch64" && os == "linux" ? 2U : 0U) |
                 (arch == "x86_64" ? 8U : 0U) | (arch == "aarch64" ? 16U : 0U);
    }
    facts.words.push_back(target);
    // Format 6 (display_name of a `p_<id>` name): the package spellings, identity order:
    // identity, label, 1 = the entry package.
    const auto spellings = current_package_spellings();
    facts.words.push_back(spellings ? narrow(spellings->size()) : 0);
    if (spellings) {
        for (const auto& [identity, spelling] : *spellings) {
            facts.global(identity);
            facts.global(spelling.label);
            facts.words.push_back(spelling.entry ? 1 : 0);
        }
    }
    return facts;
}

// The arena's columns; empty vectors still pass a non-null pointer (null = no arena).
CxfAst view_of(const Exported& unit) {
    if (!unit.exported) {
        return CxfAst{};
    }
    static const uint32_t no_words = 0;
    static const uint8_t no_bytes = 0;
    CxfAst view = unit.arena.view();
    if (!view.extra) {
        view.extra = &no_words;
    }
    if (!view.strings) {
        view.strings = &no_bytes;
    }
    if (!view.string_ends) {
        view.string_ends = &no_words;
    }
    return view;
}

CxfCheckStatus check_facts(CxfSession* session, const Facts& facts,
                           const std::vector<CxfAst>& units, CxfChecked* out,
                           bool null_words = false, bool null_units = false,
                           bool root_only = false) {
    CxfCheckInput input{};
    input.units = null_units ? nullptr : units.data();
    input.unit_count = units.size();
    input.words = null_words ? nullptr : facts.words.data();
    input.word_count = facts.words.size();
    input.bytes = reinterpret_cast<const uint8_t*>(facts.bytes.data());
    input.byte_len = facts.bytes.size();
    return root_only ? cxf_recheck(session, &input, out) : cxf_check(session, &input, out);
}

// Bounded per-thread cache of pre-check AST arenas for checked dependency units during LSP
// root rechecks (D-P3.14). Keyed by canonical path + module name + target + BLAKE3 text hash.
struct CachedUnitArena {
    std::string module_name;
    std::string target_name;
    Digest text_digest{};
    std::shared_ptr<const Exported> exported;
};

std::shared_ptr<const Exported> cached_dependency_arena(const Program& program, const Unit& unit) {
    thread_local std::unordered_map<std::string, CachedUnitArena> cache;
    const std::string target_name =
        program.target ? std::string(program.target->name) : std::string();
    const Digest digest = hash_bytes(unit.source->text);
    const std::string key = unit.source->path + '\n' + unit.module.name + '\n' + target_name +
                            (program.build.test_build ? "\ntest" : "");
    if (const auto it = cache.find(key); it != cache.end() && it->second.text_digest == digest) {
        return it->second.exported;
    }
    if (cache.size() >= 256) {
        cache.clear();
    }
    CachedUnitArena entry;
    entry.module_name = unit.module.name;
    entry.target_name = target_name;
    entry.text_digest = digest;
    auto exp = std::make_shared<Exported>();
    try {
        Source copy{unit.source->path, unit.source->text, {}};
        auto tokens = lex(copy);
        Module parsed = parse(copy, tokens);
        parsed.name = unit.module.name;
        if (program.target) {
            std::optional<BuildConfig> pkg_build;
            std::vector<Span> inactive;
            select_target(copy, parsed, program.build.for_package(unit.package_id, pkg_build),
                          inactive);
        }
        ast::export_module(parsed, false, false, exp->arena);
        exp->exported = true;
    } catch (const Stop&) {
        exp->exported = false;
    } catch (const ast::Unencodable&) {
        exp->exported = false;
    }
    entry.exported = std::move(exp);
    return cache.insert_or_assign(key, std::move(entry)).first->second.exported;
}

thread_local bool g_has_cached_tables = false;
thread_local CxfTables g_cached_tables{};

bool run_check_program(const Program& program, bool root_only, std::string& body,
                       std::string& error, CxfTables* tables_out = nullptr) {
    g_has_cached_tables = false;
    g_cached_tables = CxfTables{};
    CxfSession* session = thread_session();
    if (!session) {
        error = "has no session";
        return false;
    }
    const size_t unit_count = program.units.size();
    std::vector<Exported> arenas(unit_count);
    std::vector<std::shared_ptr<const Exported>> held(unit_count);
    std::vector<CxfAst> views(unit_count);
    const size_t workers = unit_count >= 4 ? frontend_workers(unit_count) : 1;
    run_frontend_pool(workers, unit_count, [&](size_t i) {
        const auto& unit = *program.units[i];
        try {
            // The literal flags are parse results the declare pass never reads.
            ast::export_module(unit.module, false, false, arenas[i].arena);
            arenas[i].exported = true;
            views[i] = view_of(arenas[i]);
        } catch (const ast::Unencodable&) {
            if (root_only && i > 0) {
                held[i] = cached_dependency_arena(program, unit);
                arenas[i].exported = held[i]->exported;
                views[i] = view_of(*held[i]);
            } else {
                arenas[i].exported = false;
                views[i] = view_of(arenas[i]);
            }
        }
        return true;
    });
    const Facts facts = program_facts(program, arenas);
    if (tables_out) {
        CxfCheckInput input{};
        input.units = views.data();
        input.unit_count = views.size();
        input.words = facts.words.data();
        input.word_count = facts.words.size();
        input.bytes = reinterpret_cast<const uint8_t*>(facts.bytes.data());
        input.byte_len = facts.bytes.size();
        if (cxf_check_tables(session, &input, tables_out) != CxfTablesStatus_ok) {
            error = "refused the program";
            return false;
        }
        return true;
    }
    CxfChecked out{};
    if (check_facts(session, facts, views, &out, false, false, root_only) !=
            CxfCheckStatus_checked ||
        !out.dump) {
        error = "refused the program";
        return false;
    }
    body.assign(reinterpret_cast<const char*>(out.dump), out.dump_len);
    return true;
}

bool check_hook(const Program& program, std::string& body, std::string& error) {
    return run_check_program(program, false, body, error);
}

// The selftest sample: one unit `m` (module alias `lib`, builtin `Vec` = `Slice`) with
// `struct S` twice (E0101) and `fn Vec.len` (adopts the sealed owner's `T`; E0415 outside
// std). Word positions below are what the bound checks mutate.
Facts sample_facts() {
    Facts facts;
    facts.words = {facts_format, 1};
    facts.wide(0);                                       // 2, 3: error limit
    facts.wide(1U << 26);                                // 4, 5
    facts.wide(1U << 22);                                // 6, 7
    facts.wide(100);                                     // 8, 9: source bytes
    facts.words.insert(facts.words.end(), {1, 0, 0, 1}); // 10..13: exported, std, base, aliases
    facts.global("lib");                                 // 14, 15 (bytes 0..3)
    facts.words.push_back(0);                            // 16: alias target unit
    facts.words.push_back(1);                            // 17: builtins
    facts.global("Vec");                                 // 18, 19 (3..6)
    facts.global("Slice");                               // 20, 21 (6..11)
    facts.global("module m;");                           // 22, 23: source text (11..20)
    facts.words.push_back(1);                            // 24: symbol imports
    facts.global("Eq");                                  // 25, 26 (20..22)
    facts.words.push_back(5);                            // 27: ImportedSymbol::Interface
    facts.words.push_back(0);                            // 28: defining unit
    facts.global("Eq");                                  // 29, 30: real name (22..24)
    facts.words.push_back(0);                            // 31: flags
    facts.global("m");                                   // 32, 33: logical name (24..25)
    facts.words.push_back(1);                            // 34: import paths
    facts.global("lib");                                 // 35, 36 (25..28)
    facts.words.push_back(0);                            // 37: path target unit
    facts.words.push_back(4);                            // 38: target (format 4)
    facts.words.push_back(1);                            // 39: package spellings
    facts.global("p_a");                                 // 40, 41: identity (28..31)
    facts.global("dep");                                 // 42, 43: label (31..34)
    facts.words.push_back(0);                            // 44: not the entry
    return facts;
}

Exported sample_unit() {
    Module module;
    module.name = "m";
    for (const uint32_t at : {10U, 20U}) {
        Structure s;
        s.name = "S";
        s.span = {at, at + 5};
        module.structures.push_back(std::move(s));
    }
    Function f;
    f.name = "Vec.len";
    f.span = {30, 40};
    module.functions.push_back(std::move(f));
    Exported unit;
    ast::export_module(module, false, false, unit.arena);
    unit.exported = true;
    return unit;
}
} // namespace

bool import_program_from_tables(Program& program, const CxfTables& tables, std::string& error);
bool tables_selftest(bool (*prepare)(const Program&, std::string&));

namespace {
bool prepare_tables_hook(const Program& program, std::string& error) {
    // Discard any unconsumed cached tables from a prior aborted/early-exited build on this thread.
    g_has_cached_tables = false;
    g_cached_tables = CxfTables{};
    std::string ignored;
    CxfTables tables{};
    if (!run_check_program(program, false, ignored, error, &tables)) {
        return false;
    }
    g_cached_tables = tables;
    g_has_cached_tables = true;
    return true;
}

bool rehydrate_hook(Program& program, std::string& error) {
    CxfTables tables{};
    if (g_has_cached_tables) {
        tables = g_cached_tables;
        g_has_cached_tables = false;
        g_cached_tables = CxfTables{};
    } else {
        CxfSession* session = thread_session();
        if (!session) {
            error = "has no session";
            return false;
        }
        const CxfTablesStatus status = cxf_tables(session, &tables);
        if (status != CxfTablesStatus_ok) {
            error =
                status == CxfTablesStatus_empty ? "has no checked tables" : "refused tables export";
            return false;
        }
    }
    const bool had_phases = program.phases_complete;
    if (!import_program_from_tables(program, tables, error)) {
        return false;
    }
    if (!had_phases && !program.phases_complete && program.body_summaries &&
        program.body_summaries->lazy_parsed > 0) {
        auto* s = program.body_summaries;
        for (size_t i = 0; i < program.units.size(); ++i) {
            if (i < s->used.size() && s->used[i]) {
                for (const auto& r : s->used[i]->functions) {
                    if (r.index < program.units[i]->module.functions.size()) {
                        program.units[i]->module.functions[r.index].summary_skipped = false;
                    }
                }
                s->used[i] = nullptr;
            }
        }
        s->skipped_units = 0;
        s->taken.clear();
        s->lazy_parsed = 0;
        if (!prepare_tables_hook(program, error)) {
            return false;
        }
        tables = g_cached_tables;
        g_has_cached_tables = false;
        g_cached_tables = CxfTables{};
        return import_program_from_tables(program, tables, error);
    }
    return true;
}
bool recheck_hook(Program& program, bool executable, bool& needs_full) {
    if (program.units.empty()) {
        return false;
    }
    std::string ignored_body, ignored_error;
    if (!run_check_program(program, true, ignored_body, ignored_error)) {
        return false;
    }
    recheck_root(program, executable, needs_full);
    if (!needs_full && program.phases_complete) {
        std::string rehydrate_err;
        (void)rehydrate_hook(program, rehydrate_err);
    }
    return true;
}
} // namespace

void install_checker() {
    set_check_hook(&check_hook);
    set_program_rehydrate_hooks(&prepare_tables_hook, &rehydrate_hook);
    set_recheck_hook(&recheck_hook);
}

bool check_selftest() {
    CxfSession* session = thread_session();
    if (!session) {
        return false;
    }
    const auto sample = sample_facts();
    const auto unit = sample_unit();
    const std::vector<CxfAst> views{view_of(unit)};
    CxfChecked out{};
    if (check_facts(session, sample, views, &out) != CxfCheckStatus_checked || !out.dump) {
        return false;
    }
    const std::string dump(reinterpret_cast<const char*>(out.dump), out.dump_len);
    const bool expected =
        out.diag_count == 2 && out.unsupported == 0 &&
        dump.find("budgets 67108864 4194304\nunits 1\nunit 0 \"m\"\n") != std::string::npos &&
        dump.find("  struct \"S\" \"m.S\" 0 0 0 0\n  struct \"S\" \"void\" - - 1 0\n") !=
            std::string::npos &&
        dump.find("  fn \"Vec.len\" \"crux_fn_m$Vec.len\" 0 0 1 \"T\"\n") != std::string::npos &&
        dump.find("  diag E0101 20..25 \"duplicate or reserved declaration name 'S'\"\n") !=
            std::string::npos &&
        dump.find("  diag E0415 30..40 \"methods on the built-in type Vec are sealed") !=
            std::string::npos;
    if (!expected) {
        return false;
    }
    // One refusal per bound (check/declare.cx `read`).
    struct Bad {
        size_t at;
        uint32_t value;
    };
    const Bad cases[] = {
        {0, 1},           // facts format
        {1, 0},           // no unit
        {1, 0x10000000},  // past unit_limit
        {1, 2},           // more units than words / arenas
        {10, 2},          // exported flag past 1
        {11, 2},          // shipped std flag past 1
        {13, 0x7fffffff}, // an alias count past the words left
        {15, 200},        // a string past the bytes
        {14, 3},          // an empty / inverted string (3..3)
        {16, 1},          // an alias target past the units
        {17, 0x7fffffff}, // a builtin count past the words left
        {21, 200},        // a builtin name past the bytes
        {23, 200},        // the source text past the bytes
        {22, 30},         // an inverted source text (30..20)
        {24, 0x7fffffff}, // a symbol import count past the words left
        {26, 200},        // a symbol key past the bytes
        {25, 22},         // an empty / inverted symbol key (22..22)
        {27, 7},          // a symbol kind past ImportedSymbol::Static
        {28, 1},          // a symbol's defining unit past the units
        {30, 200},        // a symbol's real name past the bytes
        {29, 24},         // an empty symbol name (24..24)
        {31, 4},          // symbol flags past reexported | path
        {33, 200},        // the logical name past the bytes
        {32, 26},         // an inverted logical name (26..25)
        {34, 0x7fffffff}, // an import path count past the words left
        {36, 200},        // an import path past the bytes
        {35, 28},         // an empty import path (28..28)
        {37, 1},          // an import path target past the units
        {38, 32},         // target bits past 31
        {39, 0x7fffffff}, // a spelling count past the words left
        {41, 200},        // a package identity past the bytes
        {40, 31},         // an empty package identity (31..31)
        {43, 200},        // a package label past the bytes
        {42, 34},         // an empty package label (34..34)
        {44, 2},          // the entry flag past 1
    };
    for (const auto& bad : cases) {
        auto facts = sample;
        facts.words[bad.at] = bad.value;
        if (check_facts(session, facts, views, &out) != CxfCheckStatus_invalid) {
            return false;
        }
    }
    auto truncated = sample;
    truncated.words.pop_back();
    auto trailing = sample;
    trailing.words.push_back(0);
    // The arena side: an exported unit without columns, a root that is no module, a root past
    // the nodes, a node whose pairs run past `extra`; an unexported unit without columns is fine.
    const std::vector<CxfAst> missing{CxfAst{}};
    auto no_module = views;
    no_module[0].root = 0;
    auto past = views;
    past[0].root = past[0].node_count;
    auto short_extra = views;
    short_extra[0].extra_len = 0;
    auto unexported = sample;
    unexported.words[10] = 0;
    const std::vector<CxfAst> two{views[0], views[0]};
    CxfCheckInput input{};
    const bool refused =
        check_facts(session, truncated, views, &out) == CxfCheckStatus_invalid &&
        check_facts(session, trailing, views, &out) == CxfCheckStatus_invalid &&
        check_facts(session, sample, two, &out) == CxfCheckStatus_invalid &&
        check_facts(session, sample, missing, &out) == CxfCheckStatus_invalid &&
        check_facts(session, sample, no_module, &out) == CxfCheckStatus_invalid &&
        check_facts(session, sample, past, &out) == CxfCheckStatus_invalid &&
        check_facts(session, sample, short_extra, &out) == CxfCheckStatus_invalid &&
        check_facts(session, sample, views, &out, true) == CxfCheckStatus_invalid &&
        check_facts(session, sample, views, &out, false, true) == CxfCheckStatus_invalid &&
        check_facts(nullptr, sample, views, &out) == CxfCheckStatus_invalid &&
        cxf_check(session, &input, nullptr) == CxfCheckStatus_invalid &&
        cxf_check(session, nullptr, &out) == CxfCheckStatus_invalid;
    if (!refused) {
        return false;
    }
    if (check_facts(session, unexported, missing, &out) != CxfCheckStatus_checked ||
        out.unsupported != 1) {
        return false;
    }
    // P3.7 (D-P3.14): cxf_recheck boundary and root-only body check.
    if (cxf_recheck(nullptr, &input, &out) != CxfCheckStatus_invalid ||
        cxf_recheck(session, &input, nullptr) != CxfCheckStatus_invalid ||
        cxf_recheck(session, nullptr, &out) != CxfCheckStatus_invalid) {
        return false;
    }
    {
        Program prog;
        auto u0 = std::make_unique<Unit>();
        auto s0 = std::make_unique<Source>();
        s0->path = "root.cx";
        s0->text = "module root;\nimport dep;\nfn main(): i32 { return dep::val(); }\n";
        u0->source = s0.get();
        u0->storage = std::move(s0);
        auto t0 = lex(*u0->source);
        u0->module = parse(*u0->source, t0);
        auto u1 = std::make_unique<Unit>();
        auto s1 = std::make_unique<Source>();
        s1->path = "dep.cx";
        s1->text = "module dep;\npub fn val(): i32 { return 7; }\n";
        u1->source = s1.get();
        u1->storage = std::move(s1);
        auto t1 = lex(*u1->source);
        u1->module = parse(*u1->source, t1);
        u0->imports["dep"] = 1;
        u0->import_paths["dep"] = 1;
        prog.units.push_back(std::move(u0));
        prog.units.push_back(std::move(u1));
        std::string recheck_dump, recheck_err;
        if (!run_check_program(prog, true, recheck_dump, recheck_err) ||
            recheck_dump.find("unit 1 unsupported") == std::string::npos ||
            recheck_dump.find("body \"main\"\n") == std::string::npos) {
            return false;
        }
        CxfTables recheck_tables{};
        if (cxf_tables(session, &recheck_tables) != CxfTablesStatus_ok ||
            recheck_tables.checked_bodies != 1) {
            return false;
        }
    }
    return check_facts(session, sample, views, &out) == CxfCheckStatus_checked &&
           tables_selftest(&prepare_tables_hook);
}
} // namespace crux::frontend_cx
