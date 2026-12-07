#include "summary.hpp"

#include "build_cache.hpp"
#include "codegen/cgu.hpp"
#include "crux.hpp"

#include <algorithm>
#include <charconv>
#include <exception>
#include <fstream>
#include <functional>
#include <limits>
#include <mutex>
#include <stdexcept>

namespace crux {
namespace {
constexpr std::string_view summary_header = "crux-summary-3\n";
constexpr std::string_view summary_mac_domain = "crux-summary-mac-3\n";
constexpr std::string_view size_header = "crux-summary-size-1 ";
constexpr std::string_view size_mac_domain = "crux-summary-size-mac-1\n";
constexpr size_t hex_digits = 2 * hash_size;

Digest summary_mac(const Digest& secret, std::string_view body) {
    Hasher hasher(secret);
    hasher.update(summary_mac_domain).update(body);
    return hasher.digest();
}
std::optional<Digest> parse_digest(std::string_view text) {
    if (text.size() != hex_digits) {
        return std::nullopt;
    }
    Digest digest{};
    for (size_t i = 0; i < hash_size; ++i) {
        unsigned value = 0;
        for (size_t j = 0; j < 2; ++j) {
            const char c = text[2 * i + j];
            unsigned nibble = 0;
            if (c >= '0' && c <= '9') {
                nibble = static_cast<unsigned>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                nibble = static_cast<unsigned>(c - 'a' + 10);
            } else {
                return std::nullopt;
            }
            value = value * 16 + nibble;
        }
        digest[i] = static_cast<unsigned char>(value);
    }
    return digest;
}
// Decimal without sign or leading zeros, at most `limit`.
std::optional<size_t> parse_count(std::string_view text, size_t limit) {
    if (text.empty() || text.size() > 20 || (text.size() > 1 && text[0] == '0')) {
        return std::nullopt;
    }
    size_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() || value > limit) {
        return std::nullopt;
    }
    return value;
}
// The next `\n`-terminated line (without it), or nothing at the end / on a missing newline.
std::optional<std::string_view> next_line(std::string_view& bytes) {
    const auto end = bytes.find('\n');
    if (end == std::string_view::npos) {
        return std::nullopt;
    }
    const auto line = bytes.substr(0, end);
    bytes.remove_prefix(end + 1);
    return line;
}
// Splits off the text up to the next space.
std::optional<std::string_view> word(std::string_view& line) {
    const auto end = line.find(' ');
    if (end == std::string_view::npos) {
        return std::nullopt;
    }
    const auto token = line.substr(0, end);
    line.remove_prefix(end + 1);
    return token;
}
std::string digest_bytes(const Digest& digest) {
    return {reinterpret_cast<const char*>(digest.data()), digest.size()};
}
Digest size_mac(const Digest& secret, uint64_t size) {
    Hasher hasher(secret);
    hasher.update(size_mac_domain).update(std::to_string(size));
    return hasher.digest();
}
// "<start>:<end>" with start < end <= summary_offset_limit, or "-".
bool parse_body_span(std::string_view text, SummaryFunction& function) {
    if (text == "-") {
        return true;
    }
    const auto colon = text.find(':');
    if (colon == std::string_view::npos) {
        return false;
    }
    const auto start = parse_count(text.substr(0, colon), summary_offset_limit);
    const auto end = parse_count(text.substr(colon + 1), summary_offset_limit);
    if (!start || !end || *start >= *end) {
        return false;
    }
    function.body_start = static_cast<uint32_t>(*start);
    function.body_end = static_cast<uint32_t>(*end);
    return true;
}

SummaryReadHook summary_read_hook = nullptr;
SummaryWriteHook summary_write_hook = nullptr;
PrepareTablesHook prepare_tables_hook = nullptr;
RehydrateProgramHook rehydrate_program_hook = nullptr;

const std::string& summary_dump_path() {
    static const std::string path = [] {
        const auto value = environment_value("CRUX_INTERNAL_DUMP").value_or("");
        return value.starts_with("summaries:") ? value.substr(10) : std::string();
    }();
    return path;
}
} // namespace

bool contains_const_for(const Stmt& st) {
    if (st.kind == Stmt::ConstFor) {
        return true;
    }
    for (const auto& s : st.statements) {
        if (s && contains_const_for(*s)) {
            return true;
        }
    }
    for (const Stmt* s : {st.body.get(), st.otherwise.get(), st.init.get(), st.increment.get()}) {
        if (s && contains_const_for(*s)) {
            return true;
        }
    }
    if (st.expr) {
        for (const auto& arm : st.expr->arms) {
            if (arm->body && contains_const_for(*arm->body)) {
                return true;
            }
        }
    }
    return false;
}

bool summary_plain_function(const Function& f) {
    if (!f.generics.empty() || f.owner_generics != 0 || f.const_fn || f.async_function ||
        f.generator || f.closure || f.instance || !f.body) {
        return false;
    }
    if (contains_const_for(*f.body)) {
        return false;
    }
    // inline_projection needs one `return` statement; anything that shape stays checked.
    return !(f.body->kind == Stmt::Block && f.body->statements.size() == 1 &&
             f.body->statements[0] && f.body->statements[0]->kind == Stmt::Return);
}

std::string format_summaries(const Digest& secret, const SummaryFile& file) {
    if (summary_write_hook) {
        std::string body;
        if (!summary_write_hook(file, body)) {
            throw std::runtime_error(
                "internal compiler error: Crux summary writer refused summary facts");
        }
        return std::string(summary_header) + "mac " + to_hex(summary_mac(secret, body)) + '\n' +
               body;
    }
    std::string body;
    for (const auto& unit : file.units) {
        body += "unit " + to_hex(unit.predict) + ' ' + to_hex(unit.input) + ' ' +
                to_hex(unit.source) + ' ' + std::to_string(unit.functions.size()) + '\n';
        for (const auto& f : unit.functions) {
            body += "fn " + std::to_string(f.index) + ' ';
            if (f.replaces.empty()) {
                body += '-';
            }
            for (const bool bit : f.replaces) {
                body += bit ? '1' : '0';
            }
            if (f.body_end != 0) {
                body += ' ' + std::to_string(f.body_start) + ':' + std::to_string(f.body_end);
            } else {
                body += " -";
            }
            body += ' ' + std::to_string(f.name.size()) + ':' + f.name + '\n';
        }
        for (const auto& dep : unit.deps) {
            body += "dep " + to_hex(dep) + '\n';
        }
    }
    return std::string(summary_header) + "mac " + to_hex(summary_mac(secret, body)) + '\n' + body;
}

std::optional<SummaryFile> parse_summaries(const Digest& secret, std::string_view bytes,
                                           size_t max_bytes) {
    if (bytes.size() > max_bytes || !bytes.starts_with(summary_header)) {
        return std::nullopt;
    }
    bytes.remove_prefix(summary_header.size());
    constexpr std::string_view mac_tag = "mac ";
    if (bytes.size() < mac_tag.size() + hex_digits + 1 || !bytes.starts_with(mac_tag) ||
        bytes[mac_tag.size() + hex_digits] != '\n') {
        return std::nullopt;
    }
    const auto recorded = parse_digest(bytes.substr(mac_tag.size(), hex_digits));
    if (!recorded) {
        return std::nullopt;
    }
    bytes.remove_prefix(mac_tag.size() + hex_digits + 1);
    // Authenticate before parsing: an unauthenticated body is never interpreted.
    if (!digest_equal(*recorded, summary_mac(secret, bytes))) {
        return std::nullopt;
    }
    if (summary_read_hook) {
        std::string payload;
        payload.reserve(summary_header.size() + bytes.size());
        payload.append(summary_header);
        payload.append(bytes);
        return summary_read_hook(payload, max_bytes);
    }
    SummaryFile file;
    std::unordered_map<std::string, bool> seen, seen_source;
    while (!bytes.empty()) {
        auto line = next_line(bytes);
        if (!line || !line->starts_with("unit ") || file.units.size() >= summary_unit_limit) {
            return std::nullopt;
        }
        line->remove_prefix(5);
        const auto predict_text = word(*line);
        const auto input_text = word(*line);
        const auto source_text = word(*line);
        if (!predict_text || !input_text || !source_text) {
            return std::nullopt;
        }
        const auto predict = parse_digest(*predict_text);
        const auto input = parse_digest(*input_text);
        const auto source = parse_digest(*source_text);
        const auto count = parse_count(*line, summary_function_limit);
        if (!predict || !input || !source || !count || *count > bytes.size() / 5 ||
            !seen.emplace(digest_bytes(*predict), true).second ||
            !seen_source.emplace(digest_bytes(*source), true).second) {
            return std::nullopt;
        }
        UnitSummary unit{*predict, *input, *source, {}, {}};
        for (size_t i = 0; i < *count; ++i) {
            auto fn = next_line(bytes);
            if (!fn || !fn->starts_with("fn ")) {
                return std::nullopt;
            }
            fn->remove_prefix(3);
            const auto index_text = word(*fn);
            const auto bits = word(*fn);
            const auto span_text = word(*fn);
            if (!index_text || !bits || !span_text) {
                return std::nullopt;
            }
            const auto index = parse_count(*index_text, summary_function_limit - 1);
            if (!index || (!unit.functions.empty() && *index <= unit.functions.back().index)) {
                return std::nullopt;
            }
            SummaryFunction function;
            function.index = static_cast<uint32_t>(*index);
            if (!parse_body_span(*span_text, function)) {
                return std::nullopt;
            }
            if (*bits != "-") {
                if (bits->empty() || bits->size() > summary_parameter_limit) {
                    return std::nullopt;
                }
                for (const char c : *bits) {
                    if (c != '0' && c != '1') {
                        return std::nullopt;
                    }
                    function.replaces.push_back(c == '1');
                }
            }
            const auto colon = fn->find(':');
            if (colon == std::string_view::npos) {
                return std::nullopt;
            }
            const auto length = parse_count(fn->substr(0, colon), summary_name_limit);
            if (!length || fn->size() - colon - 1 != *length) {
                return std::nullopt;
            }
            function.name = std::string(fn->substr(colon + 1));
            unit.functions.push_back(std::move(function));
        }
        // P2 a4b: the unit's copy deps, strictly ascending (hex order = byte order). a7: never
        // the unit itself (summary_copies skips copies from the own unit), so a self dep is
        // forged or corrupt: the file is refused like any other grammar break.
        constexpr std::string_view dep_tag = "dep ";
        while (bytes.starts_with(dep_tag)) {
            auto dep = next_line(bytes);
            if (!dep || unit.deps.size() >= summary_unit_limit) {
                return std::nullopt;
            }
            dep->remove_prefix(dep_tag.size());
            const auto digest = parse_digest(*dep);
            if (!digest || *digest == unit.predict ||
                (!unit.deps.empty() && !(unit.deps.back() < *digest))) {
                return std::nullopt;
            }
            unit.deps.push_back(*digest);
        }
        file.units.push_back(std::move(unit));
    }
    return file;
}

std::string format_summary_size(const Digest& secret, uint64_t size) {
    return std::string(size_header) + std::to_string(size) + ' ' + to_hex(size_mac(secret, size)) +
           '\n';
}

std::optional<uint64_t> parse_summary_size(const Digest& secret, std::string_view bytes) {
    if (bytes.size() > summary_size_file_bound || !bytes.starts_with(size_header) ||
        !bytes.ends_with('\n')) {
        return std::nullopt;
    }
    bytes.remove_prefix(size_header.size());
    bytes.remove_suffix(1);
    const auto size_text = word(bytes);
    if (!size_text) {
        return std::nullopt;
    }
    const auto size = parse_count(*size_text, summary_size_bound(uint64_t{1} << 41));
    const auto recorded = parse_digest(bytes);
    if (!size || !recorded || !digest_equal(*recorded, size_mac(secret, *size))) {
        return std::nullopt;
    }
    return static_cast<uint64_t>(*size);
}

std::optional<SummaryFile> read_summaries(const Digest& secret, const std::filesystem::path& file,
                                          const std::filesystem::path& size_file) {
    try {
        const auto sized = read_bounded(size_file, summary_size_file_bound);
        if (sized.status != BoundedRead::Ok) {
            return std::nullopt;
        }
        const auto size = parse_summary_size(secret, sized.text);
        if (!size || *size > std::numeric_limits<size_t>::max()) {
            return std::nullopt;
        }
        const auto bound = static_cast<size_t>(*size);
        const auto read = read_bounded(file, bound);
        if (read.status != BoundedRead::Ok || read.text.size() != bound) {
            return std::nullopt;
        }
        return parse_summaries(secret, read.text, bound);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

Digest summary_source_key(const Digest& secret, std::string_view context, const Source& source) {
    Hasher hasher(secret);
    hasher.update("crux-summary-source-1\n");
    hasher.update(std::to_string(context.size()) + "\n").update(context);
    hasher.update(std::to_string(source.path.size()) + "\n").update(source.path);
    hasher.update(std::to_string(source.text.size()) + "\n").update(source.text);
    return hasher.digest();
}

void BodySummaries::index() {
    by_predict.clear();
    by_source.clear();
    std_by_predict.clear();
    std_by_source.clear();
    if (!read) {
        return;
    }
    for (const auto& unit : loaded.units) {
        by_predict.emplace(digest_bytes(unit.predict), &unit);
        by_source.emplace(digest_bytes(unit.source), &unit);
    }
    for (const auto& unit : std_loaded.units) {
        std_by_predict.emplace(digest_bytes(unit.predict), &unit);
        std_by_source.emplace(digest_bytes(unit.source), &unit);
    }
}

void BodySummaries::begin(const Program& program) {
    used.assign(program.units.size(), nullptr);
    predict.assign(program.units.size(), Digest{});
    std_predict.assign(program.units.size(), Digest{});
    used_std.assign(program.units.size(), 0);
    tainted.assign(program.units.size(), 0);
    skipped_units = 0;
    std_skipped_units = 0;
    lazy_parsed = 0;
    taken.clear();
    std_taken.clear();
}

const Digest& BodySummaries::source_key(const Source& source) const {
    {
        const std::lock_guard guard(source_keys_lock);
        const auto found = source_keys.find(&source);
        if (found != source_keys.end()) {
            return found->second;
        }
    }
    // Hashed outside the lock (the whole text): prefetch workers hash their files in parallel.
    // Node-based map: the returned reference survives later inserts.
    const Digest key = summary_source_key(secret, context, source);
    const std::lock_guard guard(source_keys_lock);
    return source_keys.emplace(&source, key).first->second;
}

const Digest& BodySummaries::std_source_key(const Source& source) const {
    {
        const std::lock_guard guard(source_keys_lock);
        const auto found = std_source_keys.find(&source);
        if (found != std_source_keys.end()) {
            return found->second;
        }
    }
    const Digest key = summary_source_key(secret, std_context, source);
    const std::lock_guard guard(source_keys_lock);
    return std_source_keys.emplace(&source, key).first->second;
}

void BodySummaries::forget(const Source& source) const {
    const std::lock_guard guard(source_keys_lock);
    source_keys.erase(&source);
    std_source_keys.erase(&source);
}

void BodySummaries::clear_source_keys() const {
    const std::lock_guard guard(source_keys_lock);
    source_keys.clear();
    std_source_keys.clear();
}

std::vector<Span> BodySummaries::skips(const Source& source) const {
    std::vector<Span> spans;
    if (!read || (by_source.empty() && std_by_source.empty())) {
        return spans;
    }
    const UnitSummary* matched = nullptr;
    if (!by_source.empty()) {
        const auto found = by_source.find(digest_bytes(source_key(source)));
        if (found != by_source.end()) {
            matched = found->second;
        }
    }
    if (!matched && !std_by_source.empty() && !std_context.empty()) {
        const auto found = std_by_source.find(digest_bytes(std_source_key(source)));
        if (found != std_by_source.end()) {
            matched = found->second;
        }
    }
    if (!matched) {
        return spans;
    }
    for (const auto& f : matched->functions) {
        if (f.body_end != 0) {
            spans.push_back({f.body_start, f.body_end});
        }
    }
    // Function order need not be source order; overlapping or out-of-file spans make the
    // loader's lex_skipping refuse them (a full parse follows).
    std::sort(spans.begin(), spans.end(),
              [](const Span& a, const Span& b) { return a.start < b.start; });
    return spans;
}

void BodySummaries::enter_unit(Program& program, std::size_t index) {
    current = index;
    if (index < used.size()) {
        take_summary(program, index);
    }
    if (index >= program.units.size()) {
        return;
    }
    // Every lazy body the taken summary (if any) does not skip runs after all (a4b: a skipped
    // unit's copied functions too). They parsed alone when recorded, from the same bytes; a
    // refusal now means the summary lied (or the parser changed under one compiler identity):
    // rerun with summaries off.
    auto& unit = *program.units[index];
    AstArenaScope arena_scope(ensure_arena(unit.module).get());
    for (auto& f : unit.module.functions) {
        if (f.lazy_body.end == 0 || f.summary_skipped) {
            continue;
        }
        if (!parse_lazy_body(*unit.source, f)) {
            throw SummaryStale();
        }
        ++lazy_parsed;
    }
}

void BodySummaries::take_summary(Program& program, std::size_t index) {
    const std::string unit_digest = unit_input_digest(program, index);
    {
        Hasher hasher(secret);
        hasher.update("crux-summary-predict-1\n");
        hasher.update(std::to_string(context.size()) + "\n").update(context);
        hasher.update(unit_digest);
        predict[index] = hasher.digest();
    }
    const bool is_std = index < program.units.size() && program.units[index]->shipped_std;
    if (is_std && !std_context.empty()) {
        Hasher hasher(secret);
        hasher.update("crux-summary-predict-1\n");
        hasher.update(std::to_string(std_context.size()) + "\n").update(std_context);
        hasher.update(unit_digest);
        std_predict[index] = hasher.digest();
    }
    if (!read) {
        return;
    }
    auto try_apply = [&](const UnitSummary* candidate,
                         const std::unordered_set<std::string>& taken_set, bool from_std) -> bool {
        if (!candidate) {
            return false;
        }
        auto& functions = program.units[index]->module.functions;
        const auto& recorded = candidate->functions;
        for (const auto& r : recorded) {
            if (r.index >= functions.size()) {
                return false;
            }
            const auto& f = functions[r.index];
            if (!summary_plain_function(f) || r.name != f.link_name ||
                (!r.replaces.empty() && r.replaces.size() != f.parameters.size())) {
                return false;
            }
        }
        for (const auto& dep : candidate->deps) {
            if (!taken_set.contains(digest_bytes(dep))) {
                return false;
            }
        }
        used[index] = candidate;
        ++skipped_units;
        if (from_std) {
            used_std[index] = 1;
            ++std_skipped_units;
        }
        taken.insert(digest_bytes(predict[index]));
        if (is_std && !std_context.empty()) {
            std_taken.insert(digest_bytes(std_predict[index]));
        }
        for (const auto& r : recorded) {
            functions[r.index].summary_skipped = true;
        }
        return true;
    };
    if (const auto found = by_predict.find(digest_bytes(predict[index]));
        found != by_predict.end()) {
        if (try_apply(found->second, taken, false)) {
            return;
        }
    }
    if (is_std && !std_context.empty() && !std_by_predict.empty()) {
        if (const auto found = std_by_predict.find(digest_bytes(std_predict[index]));
            found != std_by_predict.end()) {
            (void)try_apply(found->second, std_taken, true);
        }
    }
}

void apply_summary_bits(Program& program) {
    auto* summaries = program.body_summaries;
    if (!summaries) {
        return;
    }
    for (size_t index = 0; index < program.units.size(); ++index) {
        if (!summaries->skips(index)) {
            continue;
        }
        auto& functions = program.units[index]->module.functions;
        for (const auto& recorded : summaries->used[index]->functions) {
            auto& f = functions[recorded.index];
            f.replaces_parameters = recorded.replaces;
            if (f.replaces_parameters.empty()) {
                f.replaces_parameters.assign(f.parameters.size(), false);
            }
            f.replacement_spans.assign(f.parameters.size(), Span{});
            f.replacement_calls.clear();
        }
    }
}

SummaryCopies summary_copies(const Program& program, const Partition& cgus,
                             const std::vector<std::optional<std::vector<std::string>>>& callees) {
    SummaryCopies copies;
    copies.deps.resize(program.units.size());
    if (!cgus.cross_unit_inline) {
        return copies;
    }
    for (size_t i = 0; i < callees.size() && i < cgus.cgus.size(); ++i) {
        if (!callees[i]) {
            continue;
        }
        const size_t unit = cgus.cgus[i].unit;
        for (const auto& name : *callees[i]) {
            const auto found = cgus.functions.find(name);
            if (found == cgus.functions.end()) {
                continue;
            }
            const auto from = copied_from(cgus, *found->second);
            if (!from || *from == unit || *from >= copies.deps.size()) {
                continue;
            }
            copies.copied.push_back(found->second);
            if (unit < copies.deps.size()) {
                copies.deps[unit].push_back(*from);
            }
        }
    }
    for (auto& deps : copies.deps) {
        std::sort(deps.begin(), deps.end());
        deps.erase(std::unique(deps.begin(), deps.end()), deps.end());
    }
    std::sort(copies.copied.begin(), copies.copied.end(), std::less<>{});
    copies.copied.erase(std::unique(copies.copied.begin(), copies.copied.end()),
                        copies.copied.end());
    return copies;
}

bool SummaryCopies::has(const Function* f) const {
    return std::binary_search(copied.begin(), copied.end(), f, std::less<>{});
}

SummaryFile collect_summaries(const Program& program, const std::vector<std::string>& inputs,
                              const SummaryCopies* copies) {
    SummaryFile file;
    const auto* summaries = program.body_summaries;
    if (!summaries || inputs.size() != program.units.size()) {
        return file;
    }
    std::unordered_map<std::string, bool> seen, seen_source;
    for (size_t index = 0; index < program.units.size(); ++index) {
        if (program.units[index]->snapshot_hydrated || summaries->tainted[index] ||
            inputs[index].size() != hash_size ||
            !seen.emplace(digest_bytes(summaries->predict[index]), true).second) {
            continue;
        }
        UnitSummary unit;
        unit.predict = summaries->predict[index];
        std::copy(inputs[index].begin(), inputs[index].end(), unit.input.begin());
        unit.source = summaries->source_key(*program.units[index]->source);
        if (!seen_source.emplace(digest_bytes(unit.source), true).second) {
            continue;
        }
        const auto& functions = program.units[index]->module.functions;
        if (functions.size() > summary_function_limit || file.units.size() >= summary_unit_limit) {
            continue;
        }
        bool fits = true;
        for (size_t i = 0; i < functions.size(); ++i) {
            const auto& f = functions[i];
            if (!summary_plain_function(f)) {
                continue;
            }
            // a4b: another CGU lowered a copy of this body; the next build checks it again.
            if (copies && copies->has(&f)) {
                continue;
            }
            // A record the parser would refuse would refuse the whole file: leave the unit out.
            if (f.parameters.size() > summary_parameter_limit ||
                f.link_name.size() > summary_name_limit ||
                f.link_name.find('\n') != std::string::npos) {
                fits = false;
                break;
            }
            SummaryFunction function;
            function.index = static_cast<uint32_t>(i);
            function.name = f.link_name;
            if (std::find(f.replaces_parameters.begin(), f.replaces_parameters.end(), true) !=
                f.replaces_parameters.end()) {
                function.replaces = f.replaces_parameters;
            }
            // Slice 2: a body still lazy keeps its span; a parsed one records its span when it
            // parses alone exactly as in the file (Function::body_portable).
            Span body{};
            if (f.lazy_body.end != 0) {
                body = f.lazy_body;
            } else if (f.body_portable && f.body) {
                body = f.body->span;
            }
            if (body.start < body.end && body.end <= summary_offset_limit) {
                function.body_start = static_cast<uint32_t>(body.start);
                function.body_end = static_cast<uint32_t>(body.end);
            }
            unit.functions.push_back(std::move(function));
        }
        if (copies && index < copies->deps.size()) {
            for (const size_t dep : copies->deps[index]) {
                if (dep < summaries->predict.size()) {
                    unit.deps.push_back(summaries->predict[dep]);
                }
            }
            std::sort(unit.deps.begin(), unit.deps.end());
            unit.deps.erase(std::unique(unit.deps.begin(), unit.deps.end()), unit.deps.end());
        }
        if (fits) {
            file.units.push_back(std::move(unit));
        }
    }
    return file;
}

void set_summary_hooks(SummaryReadHook read, SummaryWriteHook write) {
    summary_read_hook = read;
    summary_write_hook = write;
}

bool summary_dump_active() {
    return !summary_dump_path().empty();
}

void dump_summaries(Program& program, bool crux_frontend) {
    const auto& path = summary_dump_path();
    if (path.empty() || program.units.empty()) {
        return;
    }
    BodySummaries dump_sum;
    dump_sum.secret = Digest{};
    dump_sum.context = "crux-summary-dump-1";
    dump_sum.read = false;
    struct RestoreSummaries {
        Program& program;
        BodySummaries* prev;
        ~RestoreSummaries() {
            program.body_summaries = prev;
        }
    } restore{program, program.body_summaries};
    program.body_summaries = &dump_sum;
    dump_sum.begin(program);
    program.interface_surfaces.reset();
    program.deep_interface_hashes.reset();
    for (size_t i = 0; i < program.units.size(); ++i) {
        Hasher hasher(dump_sum.secret);
        hasher.update("crux-summary-predict-1\n");
        hasher.update(std::to_string(dump_sum.context.size()) + "\n").update(dump_sum.context);
        hasher.update(unit_input_digest(program, i));
        dump_sum.predict[i] = hasher.digest();
    }
    program.interface_surfaces.reset();
    program.deep_interface_hashes.reset();
    const auto inputs = unit_input_digests(program, 1);
    const auto file = collect_summaries(program, inputs);
    const auto text = format_summaries(dump_sum.secret, file);
    if (crux_frontend) {
        const auto parsed = parse_summaries(dump_sum.secret, text, text.size());
        if (!parsed || format_summaries(dump_sum.secret, *parsed) != text) {
            program.units[0]->source->fail(
                "E9000", "internal compiler error: Crux summary round-trip mismatch; please report",
                {0, 0});
        }
    }
    const auto block = "file " + program.units[0]->source->path + " summaries " +
                       (crux_frontend ? "crux" : "cxx") + '\n' + text;
    static std::mutex lock;
    const std::lock_guard<std::mutex> held(lock);
    std::ofstream out(path, std::ios::binary | std::ios::app);
    out.write(block.data(), static_cast<std::streamsize>(block.size()));
}

void set_program_rehydrate_hooks(PrepareTablesHook prepare, RehydrateProgramHook rehydrate) {
    prepare_tables_hook = prepare;
    rehydrate_program_hook = rehydrate;
}

bool prepare_program_tables(const Program& program, std::string& error) {
    return !prepare_tables_hook || prepare_tables_hook(program, error);
}

bool rehydrate_program_from_crux(Program& program, std::string& error) {
    return !rehydrate_program_hook || rehydrate_program_hook(program, error);
}
} // namespace crux
