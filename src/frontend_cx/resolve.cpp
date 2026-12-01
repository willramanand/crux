// P3.3 resolver seam (docs/architecture/frontend-crux.md, D-P3.32): builds the loaded program's
// facts (compiler/src/names/resolve.cx `run` has the word format) and runs cxf_resolve, whose
// `crux-resolve-1` dump body src/resolve_dump.cpp writes under --frontend=crux. Shadow mode: the
// C++ loader still loads; file-system answers (which unit is a package's entry file) stay here.
#include "crux.hpp"
#include "cxf_abi.h"
#include "frontend_cx/bridge.hpp"
#include "frontend_cx/host.hpp"
#include "summary.hpp"

#include <array>
#include <cstdint>
#include <exception>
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

std::map<std::string, uint32_t> package_indices(const SourcePlan* plan) {
    std::map<std::string, uint32_t> package_index;
    if (plan) {
        for (const auto& [id, package] : plan->packages) {
            package_index.emplace(id, narrow(package_index.size()));
        }
    }
    return package_index;
}

// The plan's packages (both facts formats share this head; load facts add the roots after
// each package's dependencies).
void append_packages(Facts& facts, const SourcePlan* plan,
                     const std::map<std::string, uint32_t>& package_index,
                     const std::vector<std::array<uint32_t, 3>>* roots = nullptr) {
    if (!plan) {
        return;
    }
    size_t p = 0;
    for (const auto& [id, package] : plan->packages) {
        facts.global(id);
        facts.words.push_back(package.entry.empty() ? 0 : 1);
        facts.words.push_back(narrow(package.dependencies.size()));
        for (const auto& [alias, target] : package.dependencies) {
            facts.global(alias);
            const auto found = package_index.find(target);
            facts.words.push_back(found == package_index.end() ? no_package : found->second);
        }
        if (roots) {
            const auto& r = p < roots->size() ? (*roots)[p] : std::array<uint32_t, 3>{};
            facts.words.insert(facts.words.end(), r.begin(), r.end());
        }
        ++p;
    }
}

// One unit record (names/resolve.cx `read_unit`); `name` = its module name.
void append_unit(Facts& facts, const Unit& unit, const std::string& name, uint32_t package,
                 bool entry_of) {
    const auto& module = unit.module;
    LocalTable table(facts.bytes);
    std::vector<uint32_t> records;
    records.push_back(table.id(name));
    {
        records.push_back(package);
        records.push_back(unit.shipped_std ? 1 : 0);
        records.push_back(entry_of ? 1 : 0);
        std::vector<uint32_t> decls;
        size_t decl_count = 0;
        // Visibility word: 0 private, 1 pub, 2 pub(pkg) (D1106).
        auto declare = [&](uint32_t kind, const std::string& name, bool pub, Span span) {
            const uint32_t visibility = !pub ? 0U : module.is_pkg_only(name) ? 2U : 1U;
            const uint32_t start = narrow(span.start);
            const uint32_t end = std::max(start, narrow(span.end));
            decls.insert(decls.end(), {kind, table.id(name), visibility, start, end});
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
        for (const auto& [std_name, written] : module.std_only) {
            records.push_back(table.id(std_name));
        }
        records.push_back(narrow(module.imports.size()));
        for (const auto& import : module.imports) {
            records.insert(records.end(), {table.id(import.path), table.id(import.alias),
                                           import.public_symbol ? 1U : 0U,
                                           narrow(import.span.start), narrow(import.span.end)});
        }
    }
    facts.words.push_back(narrow(table.base));
    facts.words.push_back(narrow(table.ends.size()));
    facts.words.insert(facts.words.end(), table.ends.begin(), table.ends.end());
    facts.words.insert(facts.words.end(), records.begin(), records.end());
}

uint32_t package_of(const Unit& unit, const SourcePlan* plan,
                    const std::map<std::string, uint32_t>& package_index) {
    if (!plan) {
        return no_package;
    }
    const auto found = package_index.find(unit.package_id);
    return found == package_index.end() ? no_package : found->second;
}

Facts program_facts(const Program& program, const SourcePlan* plan) {
    Facts facts;
    const auto package_index = package_indices(plan);
    facts.words = {facts_format, plan ? 1U : 0U, narrow(package_index.size()),
                   narrow(program.units.size())};
    append_packages(facts, plan, package_index);
    for (size_t i = 0; i < program.units.size(); ++i) {
        const auto& unit = *program.units[i];
        bool entry_of = false;
        if (plan) {
            // Loader::load: the unit is its package's entry when the files are one (host I/O).
            const auto at = plan->packages.find(unit.package_id);
            if (i != 0 && at != plan->packages.end() && !at->second.entry.empty()) {
                std::error_code error;
                entry_of =
                    std::filesystem::equivalent(unit.source->path, at->second.entry, error) &&
                    !error;
            }
        }
        append_unit(facts, unit, unit.module.name, package_of(unit, plan, package_index), entry_of);
    }
    return facts;
}

// --- P3.3b load walk (D-P3.60) ---------------------------------------------------------------
// names/resolve.cx op / status numbers.
constexpr uint32_t load_format = 2;
constexpr uint32_t op_probe = 0, op_load = 1, op_report = 2, op_forget = 3, op_complete = 4,
                   op_within = 5;
// A host failure (an exception, a malformed query): the walk reads it as a bad reply.
constexpr uint32_t host_error = 0xfffffffe;

Facts load_facts(const LoadFacts& in) {
    Facts facts;
    const auto package_index = package_indices(in.plan);
    facts.words = {
        load_format,    in.plan ? 1U : 0U, narrow(package_index.size()), narrow(in.roots.size()),
        in.module_root, in.std_root};
    for (const auto& root : in.roots) {
        facts.global(root);
    }
    append_packages(facts, in.plan, package_index, &in.package_roots);
    append_unit(facts, *in.entry, in.entry->module.name,
                package_of(*in.entry, in.plan, package_index), false);
    return facts;
}

// One walk's query context: the host, the reply buffers (valid until the next query), the
// first exception a host call threw (rethrown after cxf_load).
struct Walk {
    LoadHost& host;
    const SourcePlan* plan;
    Facts reply;
    std::exception_ptr error;
};

std::string_view text_of(const uint8_t* bytes, uint64_t len) {
    return len == 0 ? std::string_view{}
                    : std::string_view(reinterpret_cast<const char*>(bytes), len);
}

uint32_t answer(Walk& walk, uint32_t op, const uint32_t* words, uint64_t word_count,
                std::string_view bytes) {
    auto& host = walk.host;
    auto& reply = walk.reply;
    const auto word = [&](size_t i) { return words[i]; };
    const auto reply_error = [&](bool too_long, const std::string& text) {
        reply.words.push_back(too_long ? 2 : 0);
        reply.bytes = text;
    };
    switch (op) {
    case op_probe: {
        if (word_count != 1) {
            return host_error;
        }
        bool too_long = false;
        std::string text;
        const uint32_t status = host.probe(word(0), bytes, too_long, text);
        if (status == 2) {
            reply_error(too_long, text);
        }
        return status;
    }
    case op_within:
        if (word_count != 2) {
            return host_error;
        }
        return host.within(word(0), bytes, word(1)) ? 1 : 0;
    case op_load: {
        if (word_count != 5 || word(3) > 1 || word(4) > 1) {
            return host_error;
        }
        const Unit* unit = nullptr;
        std::string name, text;
        bool entry_of = false, too_long = false;
        const uint32_t status = host.load(word(0), bytes, word(1), word(2), word(3) == 1,
                                          word(4) == 1, unit, name, entry_of, too_long, text);
        if (status == 0 && unit) {
            append_unit(reply, *unit, name, word(2), entry_of);
        } else if (status == 2) {
            reply_error(too_long, text);
        } else if (status == 4) {
            reply.bytes = text;
        }
        return status;
    }
    case op_report: {
        // [unit, code, start, end, message end, related count, R x (start, end, text end)]
        if (word_count < 6 || word(1) > 9999 || word(4) > bytes.size() ||
            word(5) > (word_count - 6) / 3 || word_count != 6 + 3 * uint64_t{word(5)}) {
            return host_error;
        }
        std::string code = std::to_string(word(1));
        code = "E" + std::string(4 - code.size(), '0') + code;
        std::vector<std::pair<Span, std::string>> related;
        size_t from = word(4);
        for (uint32_t k = 0; k < word(5); ++k) {
            const size_t at = 6 + 3 * size_t{k};
            if (word(at + 2) < from || word(at + 2) > bytes.size()) {
                return host_error;
            }
            related.emplace_back(Span{word(at), word(at + 1)},
                                 std::string(bytes.substr(from, word(at + 2) - from)));
            from = word(at + 2);
        }
        const uint32_t status =
            host.report(word(0), std::move(code), std::string(bytes.substr(0, word(4))),
                        Span{word(2), word(3)}, related);
        return status == 2 ? host_error : status;
    }
    case op_forget:
        if (word_count != 1) {
            return host_error;
        }
        return host.forget(word(0)) ? 0 : host_error;
    case op_complete:
        if (word_count != 1) {
            return host_error;
        }
        return host.frame_complete(word(0)) ? 1 : 0;
    default:
        return host_error;
    }
}

uint32_t query(void* context, uint32_t op, const uint32_t* words, uint64_t word_count,
               const uint8_t* bytes, uint64_t byte_len, CxfReply* out) {
    auto& walk = *static_cast<Walk*>(context);
    walk.reply.words.clear();
    walk.reply.bytes.clear();
    if (!out || (word_count != 0 && !words) || (byte_len != 0 && !bytes) || walk.error) {
        return host_error;
    }
    uint32_t status = host_error;
    try {
        status = answer(walk, op, words, word_count, text_of(bytes, byte_len));
    } catch (...) {
        walk.error = std::current_exception();
        walk.reply.words.clear();
        walk.reply.bytes.clear();
        return host_error;
    }
    out->words = walk.reply.words.data();
    out->word_count = walk.reply.words.size();
    out->bytes = reinterpret_cast<const uint8_t*>(walk.reply.bytes.data());
    out->byte_len = walk.reply.bytes.size();
    return status;
}

uint32_t load_walk_hook(const LoadFacts& in, LoadHost& host, std::string& dump) {
    CxfSession* session = thread_session();
    if (!session || !in.entry) {
        return 3; // no walk on this thread
    }
    const auto facts = load_facts(in);
    Walk walk{host, in.plan, {}, nullptr};
    CxfLoadInput input{};
    input.words = facts.words.data();
    input.word_count = facts.words.size();
    input.bytes = reinterpret_cast<const uint8_t*>(facts.bytes.data());
    input.byte_len = facts.bytes.size();
    input.context = &walk;
    input.query = &query;
    CxfResolved out{};
    const auto status = cxf_load(session, &input, &out);
    if (walk.error) {
        std::rethrow_exception(walk.error);
    }
    if (out.dump) {
        dump.assign(reinterpret_cast<const char*>(out.dump), out.dump_len);
    }
    return static_cast<uint32_t>(status);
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
    // P3.3b: the load walk's own dump (D-P3.61); the facts walk only without one.
    if (auto walked = take_load_walk_dump(program.units[0]->source->path)) {
        body = std::move(*walked);
        return true;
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
// The load selftest's host: module `lib` (`pub fn f`) is root 0's "lib.cx"; nothing else exists.
struct FakeHost final : LoadHost {
    Unit lib;
    std::vector<std::string> reports;
    size_t forgets = 0;
    FakeHost() {
        lib.module.name = "lib";
        Function f;
        f.name = "f";
        f.public_symbol = true;
        f.span = {5, 9};
        lib.module.functions.push_back(std::move(f));
    }
    uint32_t probe(uint32_t, std::string_view rel, bool&, std::string&) override {
        return rel == "lib.cx" ? 1 : 0;
    }
    bool within(uint32_t, std::string_view, uint32_t) override {
        return false;
    }
    uint32_t load(uint32_t, std::string_view rel, uint32_t, uint32_t, bool, bool, const Unit*& unit,
                  std::string& name, bool& entry_of, bool&, std::string&) override {
        if (rel != "lib.cx") {
            return 1;
        }
        unit = &lib;
        name = "lib";
        entry_of = false;
        return 0;
    }
    uint32_t report(uint32_t unit, std::string code, std::string message, Span,
                    const std::vector<std::pair<Span, std::string>>&) override {
        reports.push_back(std::to_string(unit) + ' ' + code + ' ' + message);
        return 0;
    }
    bool forget(uint32_t) override {
        ++forgets;
        return true;
    }
    bool frame_complete(uint32_t) override {
        return false;
    }
};

// Raw query callbacks for the reply bounds: a count past reply_limit, a null pointer with a
// count, a status no op answers, a unit record past its bounds.
uint32_t huge_reply(void*, uint32_t, const uint32_t*, uint64_t, const uint8_t*, uint64_t,
                    CxfReply* out) {
    static const uint32_t word = 0;
    out->words = &word;
    out->word_count = 0xffffffffULL;
    return 0;
}
uint32_t null_reply(void*, uint32_t, const uint32_t*, uint64_t, const uint8_t*, uint64_t,
                    CxfReply* out) {
    out->words = nullptr;
    out->word_count = 1;
    return 0;
}
uint32_t odd_status(void*, uint32_t, const uint32_t*, uint64_t, const uint8_t*, uint64_t,
                    CxfReply*) {
    return 7;
}
uint32_t host_failed(void*, uint32_t, const uint32_t*, uint64_t, const uint8_t*, uint64_t,
                     CxfReply*) {
    return host_error;
}
uint32_t bad_record(void*, uint32_t op, const uint32_t*, uint64_t, const uint8_t*, uint64_t,
                    CxfReply* out) {
    static const uint32_t words[] = {0, 5, 1, 2};
    if (op == op_load) {
        out->words = words;
        out->word_count = 4;
        return 0;
    }
    return op == op_probe ? 1 : 0;
}

// --- P3.3c summary facts in/out (names/summary.cx) -------------------------------------------
constexpr uint32_t summary_magic_v3 = 0x43585333U;
constexpr uint32_t summary_no_replaces = 0xffffffffU;

void push_digest(std::vector<uint32_t>& words, const Digest& d) {
    for (size_t i = 0; i < 8; ++i) {
        const size_t off = i * 4;
        words.push_back(static_cast<uint32_t>(d[off]) | (static_cast<uint32_t>(d[off + 1]) << 8) |
                        (static_cast<uint32_t>(d[off + 2]) << 16) |
                        (static_cast<uint32_t>(d[off + 3]) << 24));
    }
}

Digest read_digest(const uint32_t* words) {
    Digest d{};
    for (size_t i = 0; i < 8; ++i) {
        const uint32_t v = words[i];
        d[i * 4] = static_cast<uint8_t>(v & 0xffU);
        d[i * 4 + 1] = static_cast<uint8_t>((v >> 8) & 0xffU);
        d[i * 4 + 2] = static_cast<uint8_t>((v >> 16) & 0xffU);
        d[i * 4 + 3] = static_cast<uint8_t>((v >> 24) & 0xffU);
    }
    return d;
}

bool encode_summary_facts(const SummaryFile& file, std::vector<uint32_t>& words,
                          std::string& bytes) {
    words.clear();
    bytes.clear();
    if (file.units.size() > summary_unit_limit) {
        return false;
    }
    words.push_back(summary_magic_v3);
    words.push_back(static_cast<uint32_t>(file.units.size()));
    for (const auto& unit : file.units) {
        if (unit.functions.size() > summary_function_limit ||
            unit.deps.size() > summary_unit_limit) {
            return false;
        }
        push_digest(words, unit.predict);
        push_digest(words, unit.input);
        push_digest(words, unit.source);
        words.push_back(static_cast<uint32_t>(unit.functions.size()));
        words.push_back(static_cast<uint32_t>(unit.deps.size()));
        for (const auto& f : unit.functions) {
            if (f.replaces.size() > summary_parameter_limit || f.name.size() > summary_name_limit) {
                return false;
            }
            uint32_t rep_len = summary_no_replaces;
            uint32_t rep_off = 0;
            if (!f.replaces.empty()) {
                rep_len = static_cast<uint32_t>(f.replaces.size());
                rep_off = narrow(bytes.size());
                for (const bool bit : f.replaces) {
                    bytes.push_back(bit ? '1' : '0');
                }
            }
            const uint32_t name_len = static_cast<uint32_t>(f.name.size());
            const uint32_t name_off = narrow(bytes.size());
            bytes.append(f.name);
            words.push_back(f.index);
            words.push_back(f.body_start);
            words.push_back(f.body_end);
            words.push_back(rep_len);
            words.push_back(rep_off);
            words.push_back(name_len);
            words.push_back(name_off);
        }
        for (const auto& dep : unit.deps) {
            push_digest(words, dep);
        }
    }
    return true;
}

std::optional<SummaryFile> decode_summary_facts(const CxfSummaryFacts& facts) {
    if (!facts.words || facts.word_count < 2 || facts.word_count > UINT32_MAX ||
        facts.byte_len > UINT32_MAX || (facts.byte_len != 0 && !facts.bytes)) {
        return std::nullopt;
    }
    const uint32_t* w = facts.words;
    const size_t n = static_cast<size_t>(facts.word_count);
    const auto* b = reinterpret_cast<const char*>(facts.bytes);
    const size_t blen = static_cast<size_t>(facts.byte_len);
    if (w[0] != summary_magic_v3) {
        return std::nullopt;
    }
    const uint32_t unit_count = w[1];
    size_t at = 2;
    if (unit_count > summary_unit_limit || unit_count > (n - at) / 26) {
        return std::nullopt;
    }
    SummaryFile out;
    out.units.reserve(unit_count);
    for (uint32_t u = 0; u < unit_count; ++u) {
        if (n - at < 26) {
            return std::nullopt;
        }
        UnitSummary unit;
        unit.predict = read_digest(w + at);
        unit.input = read_digest(w + at + 8);
        unit.source = read_digest(w + at + 16);
        const uint32_t fn_count = w[at + 24];
        const uint32_t dep_count = w[at + 25];
        at += 26;
        if (fn_count > summary_function_limit || dep_count > summary_unit_limit ||
            fn_count > (n - at) / 7) {
            return std::nullopt;
        }
        unit.functions.reserve(fn_count);
        for (uint32_t k = 0; k < fn_count; ++k) {
            SummaryFunction fn;
            fn.index = w[at];
            fn.body_start = w[at + 1];
            fn.body_end = w[at + 2];
            const uint32_t rep_len = w[at + 3];
            const uint32_t rep_off = w[at + 4];
            const uint32_t name_len = w[at + 5];
            const uint32_t name_off = w[at + 6];
            at += 7;
            if (rep_len != summary_no_replaces) {
                if (rep_len > summary_parameter_limit || rep_off > blen ||
                    rep_len > blen - rep_off) {
                    return std::nullopt;
                }
                fn.replaces.reserve(rep_len);
                for (uint32_t bi = 0; bi < rep_len; ++bi) {
                    const char c = b[rep_off + bi];
                    if (c != '0' && c != '1') {
                        return std::nullopt;
                    }
                    fn.replaces.push_back(c == '1');
                }
            }
            if (name_len > summary_name_limit || name_off > blen || name_len > blen - name_off) {
                return std::nullopt;
            }
            fn.name.assign(b + name_off, name_len);
            unit.functions.push_back(std::move(fn));
        }
        if (dep_count > (n - at) / 8) {
            return std::nullopt;
        }
        unit.deps.reserve(dep_count);
        for (uint32_t d = 0; d < dep_count; ++d) {
            unit.deps.push_back(read_digest(w + at));
            at += 8;
        }
        out.units.push_back(std::move(unit));
    }
    if (at != n) {
        return std::nullopt;
    }
    return out;
}

std::optional<SummaryFile> summary_read_hook(std::string_view payload, size_t max_bytes) {
    CxfSession* session = thread_session();
    if (!session || payload.size() > UINT32_MAX) {
        return std::nullopt;
    }
    static const uint8_t empty = 0;
    CxfSummaryReadInput input{};
    input.bytes = payload.empty() ? &empty : reinterpret_cast<const uint8_t*>(payload.data());
    input.byte_len = payload.size();
    input.max_bytes = max_bytes;
    CxfSummaryFacts facts{};
    if (cxf_summaries_read(session, &input, &facts) != CxfSummaryStatus_ok) {
        return std::nullopt;
    }
    return decode_summary_facts(facts);
}

bool summary_write_hook(const SummaryFile& file, std::string& body_out) {
    CxfSession* session = thread_session();
    if (!session) {
        return false;
    }
    std::vector<uint32_t> words;
    std::string bytes;
    if (!encode_summary_facts(file, words, bytes)) {
        return false;
    }
    static const uint8_t empty = 0;
    CxfSummaryWriteInput input{};
    input.words = words.data();
    input.word_count = words.size();
    input.bytes = bytes.empty() ? &empty : reinterpret_cast<const uint8_t*>(bytes.data());
    input.byte_len = bytes.size();
    CxfSummaryText out{};
    if (cxf_summaries_write(session, &input, &out) != CxfSummaryStatus_ok ||
        (out.text_len != 0 && !out.text)) {
        return false;
    }
    body_out.assign(reinterpret_cast<const char*>(out.text), out.text_len);
    return true;
}

bool summaries_selftest() {
    CxfSession* session = thread_session();
    if (!session) {
        return false;
    }
    auto make_digest = [](uint8_t seed) {
        Digest d{};
        for (size_t i = 0; i < d.size(); ++i) {
            d[i] = static_cast<uint8_t>(static_cast<uint64_t>(seed) * 31ULL + i);
        }
        return d;
    };
    SummaryFile sample;
    UnitSummary u0{make_digest(1), make_digest(2), make_digest(3), {}, {make_digest(4)}};
    u0.functions.push_back({0, "crux_fn_m$a", {true, false}, 10, 42});
    u0.functions.push_back({2, "crux_fn_m$b", {}, 0, 0});
    UnitSummary u1{make_digest(4), make_digest(5), make_digest(6), {}, {}};
    u1.functions.push_back({1, "crux_fn_n$c", {false}, 100, 120});
    sample.units.push_back(u0);
    sample.units.push_back(u1);

    std::string body;
    if (!summary_write_hook(sample, body)) {
        return false;
    }
    const std::string payload = "crux-summary-3\n" + body;
    const auto parsed = summary_read_hook(payload, payload.size());
    if (!parsed || parsed->units.size() != 2 || parsed->units[0].functions.size() != 2 ||
        parsed->units[0].functions[0].replaces != std::vector<bool>({true, false}) ||
        parsed->units[0].functions[0].body_start != 10 ||
        parsed->units[0].functions[0].body_end != 42 ||
        parsed->units[0].functions[1].name != "crux_fn_m$b" ||
        parsed->units[0].deps != std::vector<Digest>({make_digest(4)})) {
        return false;
    }
    std::string body_again;
    if (!summary_write_hook(*parsed, body_again) || body_again != body) {
        return false;
    }

    auto read_status = [&](std::string_view text, size_t max_bytes) {
        static const uint8_t empty = 0;
        CxfSummaryReadInput in{};
        in.bytes = text.empty() ? &empty : reinterpret_cast<const uint8_t*>(text.data());
        in.byte_len = text.size();
        in.max_bytes = max_bytes;
        CxfSummaryFacts out{};
        return cxf_summaries_read(session, &in, &out);
    };
    const std::string h64a = std::string(64, 'a');
    const std::string h64b = std::string(64, 'b');
    const std::string h64c = std::string(64, 'c');
    const std::string h64d = std::string(64, 'd');
    const std::string h64e = std::string(64, 'e');
    const std::string h64f = std::string(64, 'f');
    const std::string bad_reads[] = {
        "",
        "crux-summary-2\n",
        "crux-summary-3\nbad\n",
        "crux-summary-3\nunit " + h64a + " " + h64b + " " + h64c + " 0", // no trailing newline
        "crux-summary-3\nunit " + std::string(64, 'A') + " " + h64b + " " + h64c + " 0\n",
        "crux-summary-3\nunit " + h64a + " " + h64b + " " + h64c + " 01\n",      // leading zero
        "crux-summary-3\nunit " + h64a + " " + h64b + " " + h64c + " 1000000\n", // count > bytes/5
        "crux-summary-3\nunit " + h64a + " " + h64b + " " + h64c +
            " 2\nfn 1 - - 1:a\nfn 1 - - 1:b\n", // non-ascending fn
        "crux-summary-3\nunit " + h64a + " " + h64b + " " + h64c +
            " 1\nfn 0 - 10:10 1:a\n", // start >= end
        "crux-summary-3\nunit " + h64a + " " + h64b + " " + h64c + " 1\nfn 0 2 - 1:a\n", // bad bit
        "crux-summary-3\nunit " + h64a + " " + h64b + " " + h64c +
            " 1\nfn 0 - - 5:a\n", // len mismatch
        "crux-summary-3\nunit " + h64a + " " + h64b + " " + h64c + " 0\nunit " + h64a + " " + h64d +
            " " + h64e + " 0\n", // dup predict
        "crux-summary-3\nunit " + h64a + " " + h64b + " " + h64c + " 0\nunit " + h64d + " " + h64e +
            " " + h64c + " 0\n", // dup source
        "crux-summary-3\nunit " + h64a + " " + h64b + " " + h64c + " 0\ndep " + h64a +
            "\n", // self dep
        "crux-summary-3\nunit " + h64a + " " + h64b + " " + h64c + " 0\ndep " + h64f + "\ndep " +
            h64d + "\n", // descending dep
    };
    for (const auto& bad : bad_reads) {
        if (read_status(bad, bad.size() + 64) != CxfSummaryStatus_invalid) {
            return false;
        }
    }
    if (read_status(payload, payload.size() - 1) != CxfSummaryStatus_invalid) {
        return false;
    }

    // Write boundary checks: bad magic, over unit limit, duplicate predict, non-ascending fn,
    // newline in fn name, trailing word, null pointers.
    std::vector<uint32_t> base_words;
    std::string base_bytes;
    if (!encode_summary_facts(sample, base_words, base_bytes)) {
        return false;
    }
    auto write_status = [&](const std::vector<uint32_t>& w, const std::string& b) {
        static const uint8_t empty = 0;
        CxfSummaryWriteInput in{};
        in.words = w.empty() ? nullptr : w.data();
        in.word_count = w.size();
        in.bytes = b.empty() ? &empty : reinterpret_cast<const uint8_t*>(b.data());
        in.byte_len = b.size();
        CxfSummaryText out{};
        return cxf_summaries_write(session, &in, &out);
    };
    {
        auto w = base_words;
        w[0] = 0x12345678U;
        if (write_status(w, base_bytes) != CxfSummaryStatus_invalid) {
            return false;
        }
    }
    {
        auto w = base_words;
        w[1] = summary_unit_limit + 1U;
        if (write_status(w, base_bytes) != CxfSummaryStatus_invalid) {
            return false;
        }
    }
    {
        auto w = base_words;
        w.push_back(0);
        if (write_status(w, base_bytes) != CxfSummaryStatus_invalid) {
            return false;
        }
    }
    {
        SummaryFile dup_pred = sample;
        dup_pred.units[1].predict = dup_pred.units[0].predict;
        std::vector<uint32_t> w;
        std::string b;
        if (!encode_summary_facts(dup_pred, w, b) ||
            write_status(w, b) != CxfSummaryStatus_invalid) {
            return false;
        }
    }
    {
        SummaryFile nl_name = sample;
        nl_name.units[0].functions[0].name = "bad\nname";
        std::vector<uint32_t> w;
        std::string b;
        if (!encode_summary_facts(nl_name, w, b) ||
            write_status(w, b) != CxfSummaryStatus_invalid) {
            return false;
        }
    }
    CxfSummaryReadInput null_read{};
    CxfSummaryFacts facts_out{};
    CxfSummaryWriteInput null_write{};
    CxfSummaryText text_out{};
    return cxf_summaries_read(session, nullptr, &facts_out) == CxfSummaryStatus_invalid &&
           cxf_summaries_read(session, &null_read, &facts_out) == CxfSummaryStatus_invalid &&
           cxf_summaries_write(session, nullptr, &text_out) == CxfSummaryStatus_invalid &&
           cxf_summaries_write(session, &null_write, &text_out) == CxfSummaryStatus_invalid;
}
} // namespace

bool load_selftest() {
    CxfSession* session = thread_session();
    if (!session) {
        return false;
    }
    Unit main_unit;
    main_unit.module.name = "main";
    for (const auto& [path, alias] : {std::pair{"lib", "lib"}, {"lib.f", "f"}, {"nope", "nope"}}) {
        Import import;
        import.path = path;
        import.alias = alias;
        import.span = {0, 3};
        main_unit.module.imports.push_back(std::move(import));
    }
    LoadFacts in;
    in.entry = &main_unit;
    in.roots = {"root"};
    FakeHost host;
    std::string dump;
    if (load_walk_hook(in, host, dump) != CxfResolveStatus_resolved) {
        return false;
    }
    const bool expected =
        dump.find("  import \"lib\" 1\n") != std::string::npos &&
        dump.find("  symbol \"f\" 2 1 \"f\" 5..9 0..3 0\n") != std::string::npos &&
        dump.find("\norder 1 0\nloaded 0 1\n") != std::string::npos && host.forgets == 1 &&
        host.reports == std::vector<std::string>{
                            "0 E0110 cannot find module or symbol import 'nope' under root"};
    if (!expected) {
        return false;
    }
    const auto facts = load_facts(in);
    const auto walk = [&](const Facts& f, decltype(&query) callback, void* context) {
        CxfLoadInput input{};
        input.words = f.words.data();
        input.word_count = f.words.size();
        input.bytes = reinterpret_cast<const uint8_t*>(f.bytes.data());
        input.byte_len = f.bytes.size();
        input.context = context;
        input.query = callback;
        CxfResolved out{};
        return cxf_load(session, &input, &out);
    };
    // One refusal per load-facts bound (names/resolve.cx `read_load`): words 0..5 = format,
    // plan, packages, roots, module root, std root; 6, 7 = root 0's string.
    struct Bad {
        size_t at;
        uint32_t value;
    };
    const Bad cases[] = {
        {0, 1},          // facts format
        {1, 2},          // plan flag
        {2, 1},          // packages without a plan
        {3, 0},          // no root
        {3, 0x10000000}, // past root_limit
        {4, 1},          // module root past the roots
        {5, 1},          // std root past the roots
        {7, 0},          // an empty / inverted root string
    };
    Walk fake{host, nullptr, {}, nullptr};
    for (const auto& bad : cases) {
        auto mutated = facts;
        mutated.words[bad.at] = bad.value;
        if (walk(mutated, &query, &fake) != CxfResolveStatus_invalid) {
            return false;
        }
    }
    // Plan facts: one package (id = root 0's string, no entry, one dependency on itself, every root
    // = root 0) inserted after the root strings; words 8.. = id s, e, has entry, deps, alias s, e,
    // pkg, source root, package root, entry root.
    auto planned = facts;
    planned.words[1] = 1;
    planned.words[2] = 1;
    const uint32_t s = facts.words[6], e = facts.words[7];
    const std::vector<uint32_t> package{s, e, 0, 1, s, e, 0, 0, 0, 0xffffffff};
    planned.words.insert(planned.words.begin() + 8, package.begin(), package.end());
    // The entry record (base, T, T ends, name, package, ..) now belongs to package 0.
    planned.words[18 + 2 + size_t{facts.words[9]} + 1] = 0;
    if (walk(planned, &query, &fake) != CxfResolveStatus_resolved) {
        return false;
    }
    const Bad plan_cases[] = {
        {10, 2},          // has-entry flag
        {11, 0x7fffffff}, // dependency count past words left
        {13, 0},          // empty / inverted dependency alias
        {14, 1},          // dependency package past the packages
        {15, 1},          // source root past the roots
        {16, 1},          // package root past the roots
        {17, 0},          // entry root without has-entry
    };
    for (const auto& bad : plan_cases) {
        auto mutated = planned;
        mutated.words[bad.at] = bad.value;
        if (walk(mutated, &query, &fake) != CxfResolveStatus_invalid) {
            return false;
        }
    }
    auto truncated = facts;
    truncated.words.pop_back();
    auto trailing = facts;
    trailing.words.push_back(0);
    // Reply bounds: each bad answer refuses the walk.
    return walk(truncated, &query, &fake) == CxfResolveStatus_invalid &&
           walk(trailing, &query, &fake) == CxfResolveStatus_invalid &&
           walk(facts, &huge_reply, nullptr) == CxfResolveStatus_invalid &&
           walk(facts, &null_reply, nullptr) == CxfResolveStatus_invalid &&
           walk(facts, &odd_status, nullptr) == CxfResolveStatus_invalid &&
           walk(facts, &host_failed, nullptr) == CxfResolveStatus_invalid &&
           walk(facts, &bad_record, nullptr) == CxfResolveStatus_invalid &&
           cxf_load(session, nullptr, nullptr) == CxfResolveStatus_invalid &&
           walk(facts, &query, &fake) == CxfResolveStatus_resolved;
}

void install_resolver() {
    set_resolve_hook(&resolve_hook);
    set_load_walk_hook(&load_walk_hook);
    set_summary_hooks(&summary_read_hook, &summary_write_hook);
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
        {38, 3},          // a visibility past 2 (pub(pkg), D1106)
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
           resolve_facts(session, sample, &out) == CxfResolveStatus_resolved &&
           summaries_selftest();
}
} // namespace crux::frontend_cx
