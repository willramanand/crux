// P3.3 resolver seam (docs/architecture/frontend-crux.md, D-P3.32): builds the loaded program's
// facts (compiler/src/names/resolve.cx `run` has the word format) and runs cxf_resolve, whose
// `crux-resolve-1` dump body src/resolve_dump.cpp writes under --frontend=crux. Shadow mode: the
// C++ loader still loads; file-system answers (which unit is a package's entry file) stay here.
#include "crux.hpp"
#include "cxf_abi.h"
#include "frontend_cx/bridge.hpp"
#include "frontend_cx/host.hpp"

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace crux::frontend_cx {
namespace {
constexpr uint32_t facts_format = 1;
constexpr uint32_t no_package = 0xffffffff;

uint32_t narrow(size_t value) {
    return value > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(value);
}

struct Facts {
    std::vector<uint32_t> words;
    std::string bytes;

    // A global string: its (start, end) words.
    void global(std::string_view text) {
        words.push_back(narrow(bytes.size()));
        bytes += text;
        words.push_back(narrow(bytes.size()));
    }
};

// One unit's local string table (ids from 1, first sight order) + its records.
struct LocalTable {
    size_t base;
    std::vector<uint32_t> ends;
    std::unordered_map<std::string, uint32_t> ids;
    std::string& bytes;
    LocalTable(std::string& out) : base(out.size()), bytes(out) {}
    uint32_t id(const std::string& text) {
        const auto [found, fresh] = ids.try_emplace(text, narrow(ends.size() + 1));
        if (fresh) {
            bytes += text;
            ends.push_back(narrow(bytes.size() - base));
        }
        return found->second;
    }
};

Facts program_facts(const Program& program, const SourcePlan* plan) {
    Facts facts;
    std::map<std::string, uint32_t> package_index;
    if (plan) {
        for (const auto& [id, package] : plan->packages) {
            package_index.emplace(id, narrow(package_index.size()));
        }
    }
    facts.words = {facts_format, plan ? 1U : 0U, narrow(package_index.size()),
                   narrow(program.units.size())};
    if (plan) {
        for (const auto& [id, package] : plan->packages) {
            facts.global(id);
            facts.words.push_back(package.entry.empty() ? 0 : 1);
            facts.words.push_back(narrow(package.dependencies.size()));
            for (const auto& [alias, target] : package.dependencies) {
                facts.global(alias);
                const auto found = package_index.find(target);
                facts.words.push_back(found == package_index.end() ? no_package : found->second);
            }
        }
    }
    for (size_t i = 0; i < program.units.size(); ++i) {
        const auto& unit = *program.units[i];
        const auto& module = unit.module;
        LocalTable table(facts.bytes);
        std::vector<uint32_t> records;
        records.push_back(table.id(module.name));
        uint32_t package = no_package;
        bool entry_of = false;
        if (plan) {
            const auto found = package_index.find(unit.package_id);
            package = found == package_index.end() ? no_package : found->second;
            // Loader::load: the unit is its package's entry when the files are one (host I/O).
            const auto at = plan->packages.find(unit.package_id);
            if (i != 0 && at != plan->packages.end() && !at->second.entry.empty()) {
                std::error_code error;
                entry_of =
                    std::filesystem::equivalent(unit.source->path, at->second.entry, error) &&
                    !error;
            }
        }
        records.push_back(package);
        records.push_back(unit.shipped_std ? 1 : 0);
        records.push_back(entry_of ? 1 : 0);
        std::vector<uint32_t> decls;
        size_t decl_count = 0;
        auto declare = [&](uint32_t kind, const std::string& name, bool pub, Span span) {
            decls.insert(decls.end(), {kind, table.id(name), pub ? 1U : 0U, narrow(span.start),
                                       narrow(span.end)});
            ++decl_count;
        };
        // Loader::symbol's search order; statics last (HX1.4).
        for (const auto& d : module.structures) {
            declare(0, d.name, d.public_symbol, d.span);
        }
        for (const auto& d : module.enumerations) {
            declare(1, d.name, d.public_symbol, d.span);
        }
        for (const auto& d : module.functions) {
            declare(2, d.name, d.public_symbol, d.span);
        }
        for (const auto& d : module.constants) {
            declare(3, d.name, d.public_symbol, d.span);
        }
        for (const auto& d : module.aliases) {
            declare(4, d.name, d.public_symbol, d.span);
        }
        for (const auto& d : module.interfaces) {
            declare(5, d.name, d.public_symbol, d.span);
        }
        for (const auto& d : module.globals) {
            if (d.is_static) {
                declare(6, d.name, d.public_symbol, d.span);
            }
        }
        records.push_back(narrow(decl_count));
        records.insert(records.end(), decls.begin(), decls.end());
        records.push_back(narrow(module.std_only.size()));
        for (const auto& [name, written] : module.std_only) {
            records.push_back(table.id(name));
        }
        records.push_back(narrow(module.imports.size()));
        for (const auto& import : module.imports) {
            records.insert(records.end(), {table.id(import.path), table.id(import.alias),
                                           import.public_symbol ? 1U : 0U,
                                           narrow(import.span.start), narrow(import.span.end)});
        }
        facts.words.push_back(narrow(table.base));
        facts.words.push_back(narrow(table.ends.size()));
        facts.words.insert(facts.words.end(), table.ends.begin(), table.ends.end());
        facts.words.insert(facts.words.end(), records.begin(), records.end());
    }
    return facts;
}

CxfResolveStatus resolve_facts(CxfSession* session, const Facts& facts, CxfResolved* out,
                               bool null_words = false) {
    CxfResolveInput input{};
    input.words = null_words ? nullptr : facts.words.data();
    input.word_count = facts.words.size();
    input.bytes = reinterpret_cast<const uint8_t*>(facts.bytes.data());
    input.byte_len = facts.bytes.size();
    return cxf_resolve(session, &input, out);
}

bool resolve_hook(const Program& program, const SourcePlan* plan, std::string& body,
                  std::string& error) {
    CxfSession* session = thread_session();
    if (!session) {
        error = "has no session";
        return false;
    }
    const auto facts = program_facts(program, plan);
    CxfResolved out{};
    if (resolve_facts(session, facts, &out) != CxfResolveStatus_resolved || !out.dump) {
        error = "refused the program facts";
        return false;
    }
    body.assign(reinterpret_cast<const char*>(out.dump), out.dump_len);
    return true;
}

// The selftest sample: unit 0 `main` imports module `lib` and symbol `lib.f`; unit 1 `lib`
// declares `pub fn f` (word positions below are what the bound checks mutate).
Facts sample_facts() {
    Facts facts;
    facts.bytes = "mainliblib.fflibf";
    constexpr uint32_t none = no_package;
    facts.words = {
        facts_format,
        0,
        0,
        2, // 0..3: format, plan, packages, units
        0,
        4,
        4,
        7,
        12,
        13, // 4..9: unit 0 table
        1,
        none,
        0,
        0, // 10..13: name, package, std, entry
        0,
        0, // 14, 15: no declarations, no pub(std)
        2,
        2,
        2,
        0,
        10,
        20,
        3,
        4,
        0,
        30,
        40, // 16..26: two imports
        13,
        2,
        3,
        4, // 27..30: unit 1 table
        1,
        none,
        0,
        0, // 31..34
        1,
        2,
        2,
        1,
        5,
        9, // 35..40: pub fn f
        0,
        0, // 41, 42
    };
    return facts;
}
} // namespace

void install_resolver() {
    set_resolve_hook(&resolve_hook);
}

bool resolve_selftest() {
    CxfSession* session = thread_session();
    if (!session) {
        return false;
    }
    CxfResolved out{};
    const auto sample = sample_facts();
    if (resolve_facts(session, sample, &out) != CxfResolveStatus_resolved || !out.dump) {
        return false;
    }
    const std::string dump(reinterpret_cast<const char*>(out.dump), out.dump_len);
    const bool expected =
        out.diag_count == 0 &&
        dump.find("  import \"lib\" 1\n  path \"lib\" 1\n") != std::string::npos &&
        dump.find("  symbol \"f\" 2 1 \"f\" 5..9 30..40 0\n") != std::string::npos &&
        dump.find("\norder 1 0\nloaded 0 1\n") != std::string::npos;
    if (!expected) {
        return false;
    }
    // One refusal per bound (names/resolve.cx `read`).
    struct Bad {
        size_t at;
        uint32_t value;
    };
    const Bad cases[] = {
        {0, 2},           // facts format
        {1, 2},           // plan flag
        {2, 1},           // packages without a plan
        {3, 0},           // no unit
        {3, 0x10000000},  // past unit_limit
        {9, 200},         // a string past the bytes
        {7, 2},           // string ends out of order
        {18, 99},         // a local id past the table
        {11, 0},          // a package index without a plan
        {36, 7},          // a declaration kind
        {38, 2},          // a flag past 1
        {39, 10},         // an inverted span (10..9)
        {35, 0x7fffffff}, // a count past the words left
    };
    for (const auto& bad : cases) {
        auto facts = sample;
        facts.words[bad.at] = bad.value;
        if (resolve_facts(session, facts, &out) != CxfResolveStatus_invalid) {
            return false;
        }
    }
    auto truncated = sample;
    truncated.words.pop_back();
    auto trailing = sample;
    trailing.words.push_back(0);
    CxfResolveInput input{};
    return resolve_facts(session, truncated, &out) == CxfResolveStatus_invalid &&
           resolve_facts(session, trailing, &out) == CxfResolveStatus_invalid &&
           resolve_facts(session, sample, &out, true) == CxfResolveStatus_invalid &&
           resolve_facts(nullptr, sample, &out) == CxfResolveStatus_invalid &&
           cxf_resolve(session, &input, nullptr) == CxfResolveStatus_invalid &&
           cxf_resolve(session, nullptr, &out) == CxfResolveStatus_invalid &&
           resolve_facts(session, sample, &out) == CxfResolveStatus_resolved;
}
} // namespace crux::frontend_cx
