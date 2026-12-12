#include "config.hpp"
#include "crux.hpp"
#include "diagnostic_render.hpp"
#include "hash.hpp"
#include "process_tuning.hpp"
#include "progress.hpp"
#include "utf8.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iomanip>
#include <limits>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#ifdef _WIN32
#include <process.h>
// Process wait / kill for the timed process() (no <windows.h>: its macros clash here).
extern "C" {
__declspec(dllimport) unsigned long __stdcall WaitForSingleObject(void*, unsigned long);
__declspec(dllimport) int __stdcall TerminateProcess(void*, unsigned);
__declspec(dllimport) int __stdcall GetExitCodeProcess(void*, unsigned long*);
__declspec(dllimport) int __stdcall CloseHandle(void*);
}
#else
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace crux {
namespace {
thread_local FailureMark failures;
thread_local const std::atomic<bool>* cancellation = nullptr;
thread_local std::function<void()> poll_observer;
} // namespace
PollObserver::PollObserver(std::function<void()> observer) {
    poll_observer = std::move(observer);
}
PollObserver::~PollObserver() {
    poll_observer = nullptr;
}
CancellationScope::CancellationScope(const std::atomic<bool>* flag)
    : previous(std::exchange(cancellation, flag)) {}
CancellationScope::~CancellationScope() {
    cancellation = previous;
}
void poll_cancellation() {
    if (poll_observer) {
        auto observer = std::move(poll_observer);
        poll_observer = nullptr;
        struct Restore {
            std::function<void()>& observer;
            ~Restore() {
                poll_observer = std::move(observer);
            }
        } restore{observer};
        observer();
    }
    if (cancellation && cancellation->load(std::memory_order_relaxed)) {
        throw AnalysisCancelled{};
    }
}
[[noreturn]] void Source::fail(std::string code, std::string message, Span span) {
    fail(Diagnostic{std::move(code), std::move(message), span, locate(span)});
}
[[noreturn]] void Source::fail(Diagnostic diagnostic) {
    diagnostic.sequence = ++failures.count;
    failures.source = this;
    diagnostics.push_back(std::move(diagnostic));
    throw Stop{};
}
namespace {
// D237: identity -> spelling. A request or analysis binds the spellings of its own plan
// (PackageSpellingScope): which package is the entry depends on the open document, so one
// process-wide last-writer map spelled a document's types by another document's plan. The
// process default (register_package_names) serves the CLI, which holds exactly one plan.
struct DefaultSpellings {
    std::mutex lock;
    std::shared_ptr<const PackageSpellings> spellings;
};
DefaultSpellings& default_spellings() {
    static DefaultSpellings names;
    return names;
}
std::shared_ptr<const PackageSpellings>& bound_spellings() {
    thread_local std::shared_ptr<const PackageSpellings> bound;
    return bound;
}
std::shared_ptr<const PackageSpellings> active_spellings() {
    if (auto& bound = bound_spellings()) {
        return bound;
    }
    auto& names = default_spellings();
    std::lock_guard guard(names.lock);
    return names.spellings;
}
bool name_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}
// The package spelling for the identity that `text` starts with at `at` (a whole identifier),
// and its end; nullopt when none.
std::optional<std::pair<PackageSpelling, size_t>>
registered_identity(const PackageSpellings* spellings, std::string_view text, size_t at) {
    if (!spellings || text.compare(at, 2, "p_") != 0 || (at > 0 && name_char(text[at - 1]))) {
        return std::nullopt;
    }
    auto end = at + 2;
    while (end < text.size() && name_char(text[end])) {
        ++end;
    }
    const auto found = spellings->find(text.substr(at, end - at));
    if (found == spellings->end()) {
        return std::nullopt;
    }
    return std::pair{found->second, end};
}
} // namespace
std::shared_ptr<const PackageSpellings> package_spellings(const SourcePlan& plan) {
    // A label equal to the identity (no usable name, or name and version both repeat) gets a
    // readable stand-in, numbered in identity order.
    std::map<std::string, size_t> repeats;
    auto spellings = std::make_shared<PackageSpellings>();
    for (const auto& [id, package] : plan.packages) {
        auto label = package.label;
        if (label.empty() || label == id) {
            auto base = package.name.empty() ? std::string("package") : package.name;
            if (!package.name.empty() && !package.version.empty()) {
                base += '@' + package.version;
            }
            label = base + '#' + std::to_string(++repeats[base]);
        }
        spellings->emplace(id, PackageSpelling{std::move(label), id == plan.entry_package});
    }
    return spellings;
}
void register_package_names(const SourcePlan& plan) {
    auto spellings = package_spellings(plan);
    auto& names = default_spellings();
    std::lock_guard guard(names.lock);
    names.spellings = std::move(spellings);
}
void clear_package_names() {
    auto& names = default_spellings();
    std::lock_guard guard(names.lock);
    names.spellings.reset();
    bound_spellings().reset();
}
void set_package_spellings(std::shared_ptr<const PackageSpellings> spellings) {
    bound_spellings() = std::move(spellings);
}
PackageSpellingScope::PackageSpellingScope(std::shared_ptr<const PackageSpellings> spellings)
    : previous(bound_spellings()) {
    bound_spellings() = std::move(spellings);
}
PackageSpellingScope::~PackageSpellingScope() {
    bound_spellings() = std::move(previous);
}
std::string user_text(std::string_view text) {
    const auto spellings = active_spellings();
    std::string result;
    size_t copied = 0;
    for (auto at = text.find("p_"); at != std::string_view::npos; at = text.find("p_", at + 1)) {
        const auto found = registered_identity(spellings.get(), text, at);
        if (!found) {
            continue;
        }
        const auto& [spelling, end] = *found;
        result.append(text.substr(copied, at - copied));
        const bool colons = text.compare(end, 2, "::") == 0;
        const bool dotted = colons || (end < text.size() && text[end] == '.');
        if (!(spelling.entry && dotted)) {
            result += spelling.label;
            result += dotted ? "::" : "";
        }
        copied = dotted ? end + (colons ? 2 : 1) : end;
        at = copied - 1;
    }
    if (copied == 0) {
        return std::string(text);
    }
    result.append(text.substr(copied));
    return result;
}
std::string display_name(std::string_view internal) {
    const auto spellings = active_spellings();
    std::string result;
    size_t at = 0;
    if (const auto found = registered_identity(spellings.get(), internal, 0)) {
        const auto& [spelling, end] = *found;
        const bool dotted = end < internal.size() && internal[end] == '.';
        if (!(spelling.entry && dotted)) {
            result = spelling.label;
            result += dotted ? "::" : "";
        }
        at = dotted ? end + 1 : end;
    }
    for (; at < internal.size(); ++at) {
        // Parametric instance keys contain declaration identities (see append_parameter_key).
        if (internal[at] == '@' && internal.substr(at, 2) == "@{") {
            if (const auto end = internal.find('}', at + 2); end != std::string_view::npos) {
                at = end;
                continue;
            }
        }
        if (internal[at] == '.') {
            result += "::";
        } else {
            result += internal[at];
        }
    }
    return result;
}
FailureMark last_failure() {
    return failures;
}
bool thread_scopes_bound() {
    return cancellation != nullptr || poll_observer || bound_spellings() != nullptr;
}
void adopt_failures(Source& source, size_t first) {
    for (size_t i = first; i < source.diagnostics.size(); ++i) {
        if (source.diagnostics[i].sequence != 0) {
            source.diagnostics[i].sequence = ++failures.count;
            failures.source = &source;
        }
    }
}
void merge_diagnostics(Source& root, size_t root_start,
                       const std::vector<std::pair<const Source*, size_t>>& others) {
    for (const auto& [source, start] : others) {
        if (source != &root && start < source->diagnostics.size()) {
            root.diagnostics.insert(root.diagnostics.end(),
                                    source->diagnostics.begin() + static_cast<ptrdiff_t>(start),
                                    source->diagnostics.end());
        }
    }
    std::stable_sort(
        root.diagnostics.begin() + static_cast<ptrdiff_t>(root_start), root.diagnostics.end(),
        [](const Diagnostic& a, const Diagnostic& b) { return a.sequence < b.sequence; });
}
std::pair<size_t, size_t> Source::position(size_t byte) const {
    const size_t end = std::min(byte, text.size());
    size_t line = 1;
    size_t start = 0;
    if (!line_starts.empty() && indexed_size == text.size()) {
        // Last line start <= end; a '\n' at end - 1 starts the line at end, as the scan below does.
        auto it = std::upper_bound(line_starts.begin(), line_starts.end(), end);
        line = static_cast<size_t>(it - line_starts.begin());
        start = *(it - 1);
    } else {
        // Not validated (or text replaced since): diagnostics-only path, scan from the start.
        for (size_t i = 0; i < end; ++i) {
            if (text[i] == '\n') {
                ++line;
                start = i + 1;
            }
        }
    }
    size_t column = 1;
    for (size_t i = start; i < end; ++i) {
        if ((static_cast<unsigned char>(text[i]) & 0xc0) != 0x80) {
            ++column;
        }
    }
    return {line, column};
}
void Source::index_lines() {
    line_starts.assign(1, 0);
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\n') {
            line_starts.push_back(static_cast<uint32_t>(i + 1));
        }
    }
    indexed_size = text.size();
}
std::optional<std::string> environment_value(const char* name) {
#ifdef _WIN32
    char* value = nullptr;
    size_t size = 0;
    auto status = _dupenv_s(&value, &size, name);
    std::unique_ptr<char, decltype(&std::free)> storage(value, &std::free);
    if (status) {
        throw std::runtime_error("cannot inspect compiler environment");
    }
#else
    const char* value = std::getenv(name);
#endif
    return value ? std::optional<std::string>{value} : std::nullopt;
}
Location Source::locate(Span span) const {
    return {path, span, position(span.start), position(span.end)};
}
size_t internal_lowered_limit(const char* name, size_t ceiling) {
    const auto raw = environment_value(name);
    if (!raw || raw->empty()) {
        return ceiling;
    }
    size_t value = 0;
    for (char c : *raw) {
        if (c < '0' || c > '9' || value > ceiling / 10) {
            return ceiling;
        }
        value = value * 10 + static_cast<size_t>(c - '0');
    }
    return std::min(value, ceiling);
}
namespace {
std::atomic<size_t> configured_error_limit{default_error_limit};
std::atomic<size_t> configured_borrow_work_scale{default_borrow_work_scale};
} // namespace
void set_borrow_work_scale(size_t scale) {
    configured_borrow_work_scale.store(scale, std::memory_order_relaxed);
}
size_t borrow_work_scale() {
    return configured_borrow_work_scale.load(std::memory_order_relaxed);
}
void set_error_limit(size_t limit) {
    configured_error_limit.store(limit, std::memory_order_relaxed);
}
size_t error_limit() {
    return configured_error_limit.load(std::memory_order_relaxed);
}
std::string error_limit_note(size_t limit) {
    return "stopped after " + std::to_string(limit) +
           " errors in this file; raise or disable the cutoff with --error-limit N "
           "(0 = unlimited)";
}
std::optional<size_t> parse_count(const std::string& text) {
    if (text.empty()) {
        return std::nullopt;
    }
    size_t value = 0;
    for (char c : text) {
        const auto digit = static_cast<size_t>(c - '0');
        if (c < '0' || c > '9' || value > (SIZE_MAX - digit) / 10) {
            return std::nullopt;
        }
        value = value * 10 + digit;
    }
    return value;
}
size_t source_size_limit() {
    static const size_t limit =
        internal_lowered_limit("CRUX_INTERNAL_SOURCE_LIMIT", source_size_representation_limit);
    return limit;
}
size_t embed_size_limit() {
    static const size_t limit =
        internal_lowered_limit("CRUX_INTERNAL_EMBED_LIMIT", embed_size_representation_limit);
    return limit;
}
size_t embed_dir_size_limit() {
    static const size_t limit =
        internal_lowered_limit("CRUX_INTERNAL_EMBED_DIR_LIMIT", embed_dir_size_ceiling);
    return limit;
}
size_t embed_dir_file_limit() {
    static const size_t limit =
        internal_lowered_limit("CRUX_INTERNAL_EMBED_DIR_MAX_FILES", embed_dir_file_ceiling);
    return limit;
}
size_t metadata_size_limit() {
    static const size_t limit =
        internal_lowered_limit("CRUX_INTERNAL_METADATA_LIMIT", metadata_size_ceiling);
    return limit;
}
std::string metadata_size_limit_text() {
    return "the " + std::to_string(metadata_size_limit()) + "-byte metadata limit";
}
std::string source_size_limit_text() {
    return "the per-file source limit of " + std::to_string(source_size_limit()) +
           " bytes (line and column are 32-bit)";
}
void Source::validate() {
    if (text.size() > source_size_limit()) {
        fail("E0002", "source exceeds " + source_size_limit_text(), {0, 0});
    }
    const auto validation =
        crux_utf8_validate(reinterpret_cast<const unsigned char*>(text.data()), text.size());
    if (!validation.valid) {
        fail("E0001", "source is not valid UTF-8",
             {validation.error_offset, validation.error_offset + 1});
    }
    index_lines();
}
std::string json_string(const std::string& value) {
    std::ostringstream out;
    out << '"';
    for (char raw : value) {
        auto c = static_cast<unsigned char>(raw);
        switch (c) {
        case '"':
            out << "\\\"";
            break;
        case '\\':
            out << "\\\\";
            break;
        case '\n':
            out << "\\n";
            break;
        case '\r':
            out << "\\r";
            break;
        case '\t':
            out << "\\t";
            break;
        default:
            if (c < 32) {
                out << "\\u00" << std::hex << std::setw(2) << std::setfill('0')
                    << static_cast<int>(c) << std::dec;
            } else {
                out << static_cast<char>(c);
            }
        }
    }
    return out.str() + '"';
}
// Raw literal `"""..."""` (C# 11 rules, string-format.md F0; the lexer found the extent). No
// escapes. Single-line: opening and closing run on one line, content between. Multi-line: the
// opening run ends its line, the closing run starts its own line after whitespace W; every
// content line starts with W (blank lines may be shorter), W is removed, the first and last
// newline are not part of the value, CRLF reads as LF (D561).
static std::string decode_raw(Source& source, const Token& token,
                              const std::vector<RawHoleMark>* marks = nullptr) {
    const std::string_view text = token.text;
    const size_t quotes = text.find_first_not_of('"');
    // A text offset past a masked hole's marker stands `length - 1` source bytes further on.
    const auto source_offset = [&](size_t at) {
        size_t shifted = at;
        if (marks) {
            for (const auto& mark : *marks) {
                if (mark.at < at) {
                    shifted += mark.length - 1;
                }
            }
        }
        return token.span.start + shifted;
    };
    const auto fail = [&](size_t from, size_t to, const std::string& message) {
        source.fail("E0007", message, {source_offset(from), source_offset(to)});
    };
    if (quotes == std::string_view::npos || text.size() < 2 * quotes) {
        fail(0, text.size(), "expected a complete raw text literal");
    }
    const std::string_view body = text.substr(quotes, text.size() - 2 * quotes);
    const size_t first_break = body.find_first_of("\r\n");
    if (first_break == std::string_view::npos) {
        if (body.empty()) {
            fail(0, text.size(), "a single-line raw text literal needs content");
        }
        return std::string(body);
    }
    if (body.substr(0, first_break).find_first_not_of(" \t") != std::string_view::npos) {
        fail(quotes, quotes + first_break,
             "a multi-line raw text literal starts on the line after its opening quotes");
    }
    // D561: a lone CR anywhere in a multi-line raw literal is an error (CRLF reads as LF).
    for (size_t at = body.find('\r'); at != std::string_view::npos; at = body.find('\r', at + 1)) {
        if (body.compare(at, 2, "\r\n") != 0) {
            fail(quotes + at, quotes + at + 1, "a multi-line raw text literal holds a lone CR");
        }
    }
    // Split into lines (LF or CRLF), each with its offset in `text`.
    std::vector<std::pair<size_t, std::string_view>> lines;
    for (size_t at = first_break; at < body.size();) {
        at += body.compare(at, 2, "\r\n") == 0 ? 2 : 1;
        size_t end = body.find_first_of("\r\n", at);
        if (end == std::string_view::npos) {
            end = body.size();
        }
        lines.push_back({quotes + at, body.substr(at, end - at)});
        at = end;
        if (at == body.size()) {
            break;
        }
    }
    const auto [closing_at, indent] = lines.back();
    if (indent.find_first_not_of(" \t") != std::string_view::npos) {
        fail(closing_at, closing_at + indent.size(),
             "the closing quotes of a multi-line raw text literal start their own line");
    }
    if (lines.size() < 2) {
        // C# rejects `"""` + newline + `"""` too: a multi-line literal needs a content line.
        fail(0, text.size(), "a multi-line raw text literal needs at least one content line");
    }
    std::string result;
    for (size_t i = 0; i + 1 < lines.size(); ++i) {
        const auto [at, line] = lines[i];
        if (line.starts_with(indent)) {
            result.append(line.substr(indent.size()));
        } else if (line.find_first_not_of(" \t") != std::string_view::npos ||
                   !indent.starts_with(line)) {
            fail(at, at + line.size(),
                 "each raw text line starts with the closing line's indentation");
        }
        if (i + 2 < lines.size()) {
            result += '\n';
        }
    }
    return result;
}
std::string decode_raw_masked(Source& source, const Token& token,
                              const std::vector<RawHoleMark>& marks) {
    return decode_raw(source, token, &marks);
}
std::string decode_text(Source& source, const Token& token) {
    if (token.kind == Token::Text && token.text.starts_with("\"\"\"")) {
        return decode_raw(source, token);
    }
    if (token.kind != Token::Text || token.text.size() < 2 || token.text.front() != '"' ||
        token.text.back() != '"') {
        source.fail("E0007", "expected a complete text literal", token.span);
    }
    // A token whose span covers exactly its text (a source literal, an interpolation segment
    // without `{{` / `}}`) reports an escape error at the escape; else at the whole token.
    const bool exact = token.span.end - token.span.start == token.text.size();
    size_t escape = 0;
    const auto where = [&](size_t end) {
        return exact ? Span{token.span.start + escape,
                            token.span.start + std::min(end + 1, token.text.size() - 1)}
                     : token.span;
    };
    std::string result;
    for (size_t i = 1; i + 1 < token.text.size(); ++i) {
        char c = token.text[i];
        if (c != '\\') {
            result += c;
            continue;
        }
        escape = i;
        if (++i + 1 >= token.text.size()) {
            source.fail("E0007", "incomplete text escape", where(i));
        }
        c = token.text[i];
        if (c == 'n') {
            result += '\n';
        } else if (c == 'r') {
            result += '\r';
        } else if (c == 't') {
            result += '\t';
        } else if (c == '0') {
            result += '\0';
        } else if (c == '\\' || c == '"' || c == '\'') {
            result += c;
        } else if (c == 'u') {
            ++i;
            if (i + 1 >= token.text.size() || token.text[i] != '{') {
                source.fail("E0007", "Unicode escapes require \\u{HEX}", where(i));
            }
            uint32_t point = 0;
            size_t digits = 0;
            ++i;
            while (i + 1 < token.text.size() && token.text[i] != '}') {
                c = token.text[i];
                uint32_t digit = c >= '0' && c <= '9'   ? static_cast<uint32_t>(c - '0')
                                 : c >= 'a' && c <= 'f' ? static_cast<uint32_t>(c - 'a' + 10)
                                 : c >= 'A' && c <= 'F' ? static_cast<uint32_t>(c - 'A' + 10)
                                                        : 16;
                if (digit == 16 || ++digits > 6) {
                    source.fail("E0007", "invalid Unicode escape", where(i));
                }
                point = point * 16 + digit;
                ++i;
            }
            std::array<unsigned char, 4> encoded{};
            const auto width = crux_utf8_encode(point, encoded.data());
            if (!digits || i + 1 >= token.text.size() || width == 0) {
                source.fail("E0007", "Unicode escape must contain a valid scalar", where(i));
            }
            result.append(reinterpret_cast<const char*>(encoded.data()), width);
        } else {
            source.fail("E0007", "unknown text escape", where(i));
        }
    }
    return result;
}
std::string decode_c_text(Source& source, const Token& token) {
    if (token.kind != Token::Text || token.text.size() < 3 ||
        (token.text.front() != 'c' && token.text.front() != 'w')) {
        source.fail("E0007", "expected a complete C string literal", token.span);
    }
    const Token body{token.text.substr(1), {token.span.start + 1, token.span.end}, Token::Text};
    auto result = decode_text(source, body);
    if (const auto nul = result.find('\0'); nul != std::string::npos) {
        source.fail("E0010",
                    "a C string literal cannot contain a NUL (`\\0`): C reads it as the end; "
                    "pass a byte slice and a length instead",
                    token.span);
    }
    return result;
}
static uint32_t hex_digit(char d) {
    return d >= '0' && d <= '9'   ? static_cast<uint32_t>(d - '0')
           : d >= 'a' && d <= 'f' ? static_cast<uint32_t>(d - 'a' + 10)
           : d >= 'A' && d <= 'F' ? static_cast<uint32_t>(d - 'A' + 10)
                                  : 16;
}
std::string decode_byte_text(Source& source, const Token& token) {
    const std::string_view text = token.text;
    if (token.kind != Token::Text || text.size() < 3 || !text.starts_with("b\"") ||
        text.back() != '"') {
        source.fail("E0007", "expected a complete byte string literal", token.span);
    }
    const bool exact = token.span.end - token.span.start == text.size();
    const auto where = [&](size_t from, size_t to) {
        return exact ? Span{token.span.start + from, token.span.start + std::min(to, text.size())}
                     : token.span;
    };
    std::string result;
    for (size_t i = 2; i + 1 < text.size(); ++i) {
        const char c = text[i];
        if (static_cast<unsigned char>(c) >= 0x80) {
            source.fail("E0009", "byte string literal must be ASCII; write other bytes as \\xNN",
                        where(i, i + 1));
        }
        if (c != '\\') {
            result += c;
            continue;
        }
        const size_t escape = i;
        if (++i + 1 >= text.size()) {
            source.fail("E0007", "incomplete byte string escape", where(escape, i + 1));
        }
        const char e = text[i];
        if (e == 'n') {
            result += '\n';
        } else if (e == 'r') {
            result += '\r';
        } else if (e == 't') {
            result += '\t';
        } else if (e == '0') {
            result += '\0';
        } else if (e == '\\' || e == '"' || e == '\'') {
            result += e;
        } else if (e == 'x') {
            const uint32_t high = i + 2 < text.size() ? hex_digit(text[i + 1]) : 16;
            const uint32_t low = i + 3 < text.size() ? hex_digit(text[i + 2]) : 16;
            if (high == 16 || low == 16) {
                source.fail("E0007", "a byte escape is \\x and exactly two hex digits",
                            where(escape, i + 3));
            }
            result += static_cast<char>(high * 16 + low);
            i += 2;
        } else if (e == 'u') {
            source.fail("E0007",
                        "a byte string literal has no \\u{...}; write UTF-8 bytes as \\xNN",
                        where(escape, i + 1));
        } else {
            source.fail("E0007", "unknown escape in byte string literal", where(escape, i + 1));
        }
    }
    return result;
}
uint32_t scan_char_literal(Source& source, size_t& at) {
    const std::string& text = source.text;
    const size_t start = at;
    const bool byte = text[at] == 'b';
    at += byte ? 2 : 1;
    const char* what = byte ? "byte literal" : "char literal";
    auto fail = [&](const std::string& message) {
        source.fail("E0008", message, {start, std::min(at + 1, text.size())});
    };
    if (at >= text.size() || text[at] == '\n' || text[at] == '\r') {
        fail(std::string("unterminated ") + what);
    }
    if (text[at] == '\'') {
        fail(std::string("empty ") + what + "; it holds exactly one scalar");
    }
    uint32_t value = 0;
    bool escaped_scalar = false;
    bool hex_byte = false;
    if (text[at] == '\\') {
        if (++at >= text.size()) {
            fail(std::string("unterminated ") + what);
        }
        const char c = text[at++];
        if (c == 'n') {
            value = '\n';
        } else if (c == 'r') {
            value = '\r';
        } else if (c == 't') {
            value = '\t';
        } else if (c == '0') {
            value = 0;
        } else if (c == '\\' || c == '\'' || c == '"') {
            value = static_cast<unsigned char>(c);
        } else if (c == 'x' && byte) {
            // R6a.9g (D-C281): `b'\xNN'` names any byte, 0x00..=0xFF.
            const uint32_t high = at < text.size() ? hex_digit(text[at]) : 16;
            const uint32_t low = at + 1 < text.size() ? hex_digit(text[at + 1]) : 16;
            if (high == 16 || low == 16) {
                fail("a byte escape is \\x and exactly two hex digits");
            }
            value = high * 16 + low;
            hex_byte = true;
            at += 2;
        } else if (c == 'u') {
            escaped_scalar = true;
            if (at >= text.size() || text[at] != '{') {
                fail("Unicode escapes require \\u{HEX}");
            }
            ++at;
            size_t digits = 0;
            while (at < text.size() && text[at] != '}') {
                const uint32_t digit = hex_digit(text[at]);
                if (digit == 16 || ++digits > 6) {
                    fail("invalid Unicode escape: 1 to 6 hex digits inside \\u{...}");
                }
                value = value * 16 + digit;
                ++at;
            }
            if (at >= text.size() || digits == 0) {
                fail("invalid Unicode escape: 1 to 6 hex digits inside \\u{...}");
            }
            ++at;
            if (value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff)) {
                fail("Unicode escape is not a scalar value (surrogate or above 0x10FFFF)");
            }
        } else {
            fail(std::string("unknown escape in ") + what);
        }
    } else {
        const auto decoded =
            crux_utf8_decode(reinterpret_cast<const unsigned char*>(&text[at]), text.size() - at);
        if (decoded.width == 0) {
            fail(std::string(what) + " is not valid UTF-8");
        }
        value = decoded.value;
        at += decoded.width;
    }
    if (at >= text.size() || text[at] != '\'') {
        // AX (D-C250): `'a` followed by a non-quote reads as a Rust lifetime: name the Crux form.
        auto word = [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                   c == '_';
        };
        size_t end = at;
        while (end < text.size() && word(text[end])) {
            ++end;
        }
        if (!byte && !escaped_scalar && value < 0x80 && word(static_cast<char>(value)) &&
            (end >= text.size() || text[end] != '\'')) {
            const Span span{start, std::min(at + 1, text.size())};
            Diagnostic diagnostic{
                "E0008", "char literal holds exactly one scalar; use a text literal for more", span,
                source.locate(span)};
            diagnostic.related.push_back(
                {source.locate(span), "Crux has no lifetime parameters (`'a`); a returned borrow "
                                      "names its source with `from param` after the result type"});
            source.fail(std::move(diagnostic));
        }
        fail(std::string(what) + " holds exactly one scalar; use a text literal for more");
    }
    ++at;
    if (byte && !hex_byte && (value > 0x7f || escaped_scalar)) {
        source.fail("E0009", "byte literal must be ASCII (0..=0x7F); write other bytes as b'\\xNN'",
                    {start, at});
    }
    return value;
}
void Source::report(bool json, const std::map<std::string, std::string>& checks,
                    const std::string& command, const std::string& target, std::ostream& out,
                    std::ostream& err, bool deny_warnings) const {
    // The final report to the terminal: the progress line is cleared for good first, so no
    // diagnostic lands mid-line (a report formatted into a buffer keeps progress running).
    if (&err == &std::cerr) {
        progress::stop();
    }
    // Errors first, then warnings (same shape, severity from the list).
    std::vector<std::pair<const Diagnostic*, const char*>> all;
    all.reserve(diagnostics.size() + warnings.size());
    for (const auto& d : diagnostics) {
        all.emplace_back(&d, "error");
    }
    for (const auto& d : warnings) {
        all.emplace_back(&d, "warning");
    }
    if (!json) {
        const bool to_cerr = &err == &std::cerr;
        render_diagnostics_human(*this, all, err, to_cerr && diagnostic_color(),
                                 to_cerr && diagnostic_rich());
        return;
    }
    bool unsupported = std::any_of(diagnostics.begin(), diagnostics.end(), [](const auto& d) {
        return d.code == "E0901" || d.code == "E0902";
    });
    const bool denied_warnings = deny_warnings && !warnings.empty();
    out << "{\"schema_version\":\"1.1\",\"language_version\":\"" CRUX_LANGUAGE_VERSION
           "\",\"compiler_version\":\"" CRUX_COMPILER_VERSION "\",\"command\":"
        << json_string(command) << ",\"status\":"
        << json_string(diagnostics.empty() && !denied_warnings ? "success"
                       : unsupported                           ? "unsupported"
                                                               : "error")
        << ",\"target\":" << json_string(target) << ",\"checks\":{";
    size_t count = 0;
    for (const auto& [name, status] : checks) {
        out << (count++ ? "," : "") << json_string(name) << ':' << json_string(status);
    }
    out << "},\"diagnostics\":[";
    std::unordered_map<std::string, std::string> file_sha_cache;
    const auto file_sha256 = [&](const std::string& file) -> const std::string* {
        if (file.empty()) {
            return nullptr;
        }
        if (const auto it = file_sha_cache.find(file); it != file_sha_cache.end()) {
            return it->second.empty() ? nullptr : &it->second;
        }
        if (file == path || (!path.empty() &&
                             same_path(std::filesystem::path(file), std::filesystem::path(path)))) {
            auto [it, ok] = file_sha_cache.emplace(file, sha256_hex(text));
            (void)ok;
            return &it->second;
        }
        const auto read = read_bounded(std::filesystem::path(file), source_size_limit());
        if (read.status != BoundedRead::Ok) {
            file_sha_cache.emplace(file, std::string{});
            return nullptr;
        }
        auto [it, ok] = file_sha_cache.emplace(file, sha256_hex(read.text));
        (void)ok;
        return &it->second;
    };
    for (size_t i = 0; i < all.size(); ++i) {
        const auto& d = *all[i].first;
        auto location = d.location.value_or(locate(d.span));
        auto [line, col] = location.start;
        auto [endline, endcol] = location.end;
        out << (i ? "," : "") << "{\"code\":" << json_string(d.code) << ",\"severity\":\""
            << all[i].second << "\",\"message\":" << json_string(user_text(d.message))
            << ",\"primary_span\":{\"file\":" << json_string(location.file)
            << ",\"start_byte\":" << d.span.start << ",\"end_byte\":" << d.span.end
            << ",\"start_line\":" << line << ",\"start_column\":" << col
            << ",\"end_line\":" << endline << ",\"end_column\":" << endcol << "},\"related\":[";
        for (size_t j = 0; j < d.related.size(); ++j) {
            const auto& [related, message] = d.related[j];
            out << (j ? "," : "") << "{\"message\":" << json_string(user_text(message))
                << ",\"span\":{\"file\":" << json_string(related.file)
                << ",\"start_byte\":" << related.bytes.start
                << ",\"end_byte\":" << related.bytes.end
                << ",\"start_line\":" << related.start.first
                << ",\"start_column\":" << related.start.second
                << ",\"end_line\":" << related.end.first << ",\"end_column\":" << related.end.second
                << "}}";
        }
        out << "],\"notes\":[],\"fixes\":[";
        if (d.fix) {
            if (const auto* sha = file_sha256(location.file)) {
                const Span fix_span = (location.bytes.start != 0 || location.bytes.end != 0)
                                          ? location.bytes
                                          : d.span;
                out << "{\"title\":" << json_string(user_text(d.message))
                    << ",\"applicability\":\"machine_applicable\",\"edits\":[{\"file\":"
                    << json_string(location.file) << ",\"original_sha256\":" << json_string(*sha)
                    << ",\"start_byte\":" << fix_span.start << ",\"end_byte\":" << fix_span.end
                    << ",\"replacement\":" << json_string(*d.fix) << "}]}";
            }
        }
        out << "]}";
    }
    out << "]}\n";
}
bool same_path(const std::filesystem::path& a, const std::filesystem::path& b) {
    if (a == b) {
        return true;
    }
    std::error_code a_err, b_err, eq_err;
    if (std::filesystem::exists(a, a_err) && !a_err && std::filesystem::exists(b, b_err) &&
        !b_err) {
        const bool eq = std::filesystem::equivalent(a, b, eq_err);
        if (!eq_err) {
            return eq;
        }
    }
    return std::filesystem::weakly_canonical(a) == std::filesystem::weakly_canonical(b);
}
void write_file(const std::filesystem::path& path, std::string_view text) {
    if (!path.parent_path().empty()) {
        std::filesystem::create_directories(path.parent_path());
    }
    std::ofstream out(path, std::ios::binary);
    out << text;
    // Buffered data reaches the file only at close; a failed flush must not pass silently.
    out.close();
    if (!out) {
        throw std::runtime_error("cannot write " + path.string());
    }
}
void publish_file(const std::filesystem::path& staged, const std::filesystem::path& destination) {
    std::error_code error;
    std::filesystem::rename(staged, destination, error);
#ifdef _WIN32
    // Windows refuses to replace a file another process still holds open without delete
    // sharing: an executable that has just exited, an antivirus scan, an indexer. Those holds
    // are brief, so retry for up to about 3 s before reporting the output as unreplaceable.
    for (int attempt = 0; error == std::errc::permission_denied && attempt < 30; ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        error.clear();
        std::filesystem::rename(staged, destination, error);
    }
#endif
    if (error) {
        std::error_code ignored;
        std::filesystem::remove(staged, ignored);
        throw std::runtime_error("cannot replace " + destination.string() + ": " + error.message());
    }
}
void replace_file(const std::filesystem::path& path, const std::string& text) {
    auto staged = path;
    staged += ".staged";
    // The name is predictable and may sit in an untrusted tree's cache slot: stage_file unlinks
    // a planted link there and creates the file exclusively, never writing through it.
    if (!path.parent_path().empty()) {
        std::filesystem::create_directories(path.parent_path());
    }
    stage_file(staged, text, path);
    publish_file(staged, path);
}
namespace {
// The timeout warning: whole seconds as "N s", anything else in milliseconds (500 ms is not
// "0 s", 1500 ms is not "1 s").
std::string timeout_text(unsigned timeout_ms) {
    return timeout_ms >= 1000 && timeout_ms % 1000 == 0 ? std::to_string(timeout_ms / 1000) + " s"
                                                        : std::to_string(timeout_ms) + " ms";
}
} // namespace
int process(const std::vector<std::string>& arguments, unsigned timeout_ms, bool tool) {
    // Direct argv invocation: source paths are never interpreted by a shell.
    std::vector<const char*> argv;
    argv.reserve(arguments.size() + 1);
    for (const auto& a : arguments) {
        argv.push_back(a.c_str());
    }
    argv.push_back(nullptr);
#ifdef _WIN32
    // MS CRT spawn joins argv without quoting: protect whitespace and quotes.
    std::vector<std::string> quoted;
    quoted.reserve(arguments.size());
    for (const auto& a : arguments) {
        std::string q = "\"";
        size_t slashes = 0;
        for (char c : a) {
            if (c == '\\') {
                ++slashes;
                continue;
            }
            q.append(slashes * (c == '"' ? 2 : 1), '\\');
            slashes = 0;
            if (c == '"') {
                q += '\\';
            }
            q += c;
        }
        q.append(slashes * 2, '\\');
        q += '"';
        quoted.push_back(q);
    }
    argv.clear();
    for (const auto& a : quoted) {
        argv.push_back(a.c_str());
    }
    argv.push_back(nullptr);
    if (timeout_ms == 0 && !tool) {
        auto status = _spawnv(_P_WAIT, arguments[0].c_str(), argv.data());
        if (status == -1) {
            throw std::runtime_error("cannot launch " + arguments[0]);
        }
        return static_cast<int>(status);
    }
    // H1.6b (D524): bounded wait; a child past the deadline is terminated.
    const auto handle = _spawnv(_P_NOWAIT, arguments[0].c_str(), argv.data());
    if (handle == -1) {
        throw std::runtime_error("cannot launch " + arguments[0]);
    }
    // _spawnv(_P_NOWAIT) returns the process HANDLE as an intptr_t: the cast is the documented API.
    auto* const child = reinterpret_cast<void*>(handle); // NOLINT(performance-no-int-to-ptr)
    if (tool) {
        // P2 a6: Windows infers EcoQoS per process; a child of a high-QoS build is not exempt.
        tune_child(child);
    }
    const bool late = WaitForSingleObject(child, timeout_ms == 0 ? 0xFFFFFFFFul : timeout_ms) !=
                      0; // WAIT_OBJECT_0
    unsigned long code = 0;
    if (late) {
        TerminateProcess(child, 1);
        WaitForSingleObject(child, 0xFFFFFFFFul);
    } else {
        GetExitCodeProcess(child, &code);
    }
    CloseHandle(child);
    if (late) {
        throw std::runtime_error(arguments[0] + " timed out after " + timeout_text(timeout_ms));
    }
    return static_cast<int>(code);
#else
    auto pid = fork();
    if (pid < 0) {
        throw std::runtime_error("fork failed");
    }
    if (pid == 0) {
        if (tool) {
            tune_child(nullptr);
        }
        execv(argv[0], const_cast<char* const*>(argv.data()));
        _exit(127);
    }
    int status = 0;
    if (timeout_ms != 0) {
        // H1.6b (D524): poll until the deadline, then SIGKILL + reap.
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        for (;;) {
            const auto done = waitpid(pid, &status, WNOHANG);
            if (done < 0) {
                throw std::runtime_error("waitpid failed");
            }
            if (done == pid) {
                break;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                kill(pid, SIGKILL);
                waitpid(pid, &status, 0);
                throw std::runtime_error(arguments[0] + " timed out after " +
                                         timeout_text(timeout_ms));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    }
    if (waitpid(pid, &status, 0) < 0) {
        throw std::runtime_error("waitpid failed");
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
#endif
}
namespace {
constexpr uint64_t fnv_seed_a = 14695981039346656037ull, fnv_seed_b = 7809847782465536322ull;
void fnv_update(uint64_t& a, uint64_t& b, const char* data, size_t size) {
    for (size_t i = 0; i < size; ++i) {
        auto c = static_cast<unsigned char>(data[i]);
        a = (a ^ c) * 1099511628211ull;
        b = (b ^ c) * 14029467366897019727ull;
    }
}
} // namespace
std::pair<uint64_t, uint64_t> fnv_pair(std::string_view text) {
    uint64_t a = fnv_seed_a, b = fnv_seed_b;
    fnv_update(a, b, text.data(), text.size());
    return {a, b};
}
std::string fingerprint(std::string_view text) {
    // BLAKE3 content fingerprint (D39): 64 lower-case hex digits, fixed width, so concatenated
    // fingerprints stay unambiguous.
    return hash_hex(text);
}
std::string file_fingerprint(const std::filesystem::path& path) {
    // Streams the file, so artifacts of any size (large executables) can be fingerprinted
    // without a read limit; equals fingerprint() of the file's bytes.
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        throw std::runtime_error("cannot read " + path.string());
    }
    Hasher hasher;
    std::vector<char> buffer(size_t{1} << 16);
    while (in) {
        in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        hasher.update(buffer.data(), static_cast<size_t>(in.gcount()));
    }
    if (in.bad()) {
        throw std::runtime_error("cannot read " + path.string());
    }
    return hasher.hex_digest();
}
std::string lock_fingerprint(const std::string& text) {
    // Unpadded legacy spelling, frozen by crux.lock format_version 1 package ids/declarations.
    const auto [a, b] = fnv_pair(text);
    std::ostringstream s;
    s << std::hex << a << b;
    return s.str();
}
std::filesystem::path executable_path() {
#ifdef _WIN32
    char* path = nullptr;
    if (_get_pgmptr(&path) || !path) {
        throw std::runtime_error("cannot locate compiler executable");
    }
    // The path the process was started by, which may be a symlink: resolved, so tools beside
    // the executable (crux -> cruxc) are found beside the real file, as /proc/self/exe does.
    std::error_code error;
    auto resolved = std::filesystem::canonical(path, error);
    return error ? std::filesystem::absolute(path) : resolved;
#else
    return std::filesystem::read_symlink("/proc/self/exe");
#endif
}
namespace {
// Composite types interned by the identity of their parts' names: building `Result<A, B>`,
// `A[4]`, `A?` or `&A` again from the same parts returns the first Type (sharing its name and
// children) instead of spelling the name once more. Resolved types reach here with shared
// names (alias expansions, nominal types, canonical primitives), so each use of a long alias
// costs O(1); only a new distinct type spells a new name, and those bytes are counted.
// The parts' alias spellings are part of the key: the stored Type keeps its parts, and a
// diagnostic about `B?` must name `B`, not the alias of whichever use built it first.
struct TypePartKey {
    uint64_t name = 0;
    SymbolId spelling = kEmptySymbolId;
    Type::Form form = Type::Named;
    bool self_spelled = false;
    SymbolId parameter_scope = kEmptySymbolId;
    const TypeTraits* traits = nullptr;
    const Type* element = nullptr;
    const Type* error = nullptr;
    const std::vector<TypeArgument>* args = nullptr;
    const std::vector<Type>* params = nullptr;
    const Expr* length_expr = nullptr;
    uint64_t length = 0;
    SymbolId length_text = kEmptySymbolId;
    bool operator==(const TypePartKey&) const = default;
};
inline TypePartKey make_part_key(const Type& t) noexcept {
    return {t.name.memo_key(), t.spelling.id(),        t.form,
            t.self_spelled,    t.parameter_scope.id(), t.traits.get(),
            t.element.get(),   t.error.get(),          t.args.get(),
            t.params.get(),    t.length_expr.get(),    t.length,
            t.length_text.id()};
}
inline size_t hash_part_key(const TypePartKey& p) noexcept {
    size_t h = std::hash<uint64_t>{}(p.name);
    h = h * 1000003u ^ std::hash<SymbolId>{}(p.spelling);
    h = h * 1000003u ^ std::hash<SymbolId>{}(p.parameter_scope);
    h = h * 1000003u ^ (static_cast<size_t>(p.form) + (p.self_spelled ? 256u : 0u));
    h = h * 1000003u ^ std::hash<const void*>{}(p.traits);
    h = h * 1000003u ^ std::hash<const void*>{}(p.element);
    h = h * 1000003u ^ std::hash<const void*>{}(p.error);
    h = h * 1000003u ^ std::hash<const void*>{}(p.args);
    h = h * 1000003u ^ std::hash<const void*>{}(p.params);
    h = h * 1000003u ^ std::hash<const void*>{}(p.length_expr);
    h = h * 1000003u ^ std::hash<uint64_t>{}(p.length);
    return h * 1000003u ^ std::hash<SymbolId>{}(p.length_text);
}
struct TypeKey {
    Type::Form form;
    TypePartKey element;
    TypePartKey error;
    uint64_t length;
    bool operator==(const TypeKey&) const = default;
};
struct TypeKeyHash {
    size_t operator()(const TypeKey& key) const noexcept {
        size_t h = hash_part_key(key.element);
        h = h * 1000003u ^ hash_part_key(key.error);
        h = h * 1000003u ^ std::hash<uint64_t>{}(key.length);
        return h * 1000003u ^ static_cast<size_t>(key.form);
    }
};
struct TypeTable {
    std::unordered_map<TypeKey, Type, TypeKeyHash> composites;
    std::unordered_map<uint64_t, Type> primitives;
    size_t name_bytes = 0;
};
// Per thread: parsing may run on worker threads; the checker runs on one. Function-local so a
// throwing first construction reaches the caller (not thread start-up).
TypeTable& type_table() {
    thread_local TypeTable table;
    return table;
}
template <class Build> Type interned(const TypeKey& key, Build build) {
    auto found = type_table().composites.find(key);
    if (found != type_table().composites.end()) {
        return found->second;
    }
    Type made = build();
    type_table().name_bytes += made.name.size();
    return type_table().composites.emplace(key, std::move(made)).first->second;
}
} // namespace
size_t interned_type_name_bytes() {
    return type_table().name_bytes;
}
void reset_type_interning() {
    // Swapped with empty maps, not cleared: clear() keeps the bucket arrays.
    auto& table = type_table();
    decltype(table.composites){}.swap(table.composites);
    decltype(table.primitives){}.swap(table.primitives);
    table.name_bytes = 0;
}
Type canonical_type(const TypeName& name) {
    auto found = type_table().primitives.find(name.memo_key());
    if (found == type_table().primitives.end()) {
        found = type_table().primitives.emplace(name.memo_key(), Type{name}).first;
    }
    return found->second;
}
Type Type::simd_of(const Type& lane, uint64_t lanes) {
    const std::string spelled = "Simd<" + lane.name.str() + ", " + std::to_string(lanes) + ">";
    const TypeName key_name(spelled);
    auto found = type_table().primitives.find(key_name.memo_key());
    if (found == type_table().primitives.end()) {
        Type made{key_name};
        made.element = std::make_shared<const Type>(canonical_type(lane.name));
        made.length = lanes;
        found = type_table().primitives.emplace(key_name.memo_key(), std::move(made)).first;
    }
    return found->second;
}
StorageLayout simd_layout(const Type& simd) {
    const uint64_t lane = static_cast<uint64_t>((simd.element->bits() + 7) / 8);
    return {std::bit_ceil(lane * simd.length), std::bit_ceil(lane * simd.length)};
}
Type Type::result(Type value, Type error) {
    return interned({Result, make_part_key(value), make_part_key(error), 0},
                    [&] { return make_result(std::move(value), std::move(error)); });
}
Type Type::array(Type element, uint64_t length, std::string_view length_text) {
    if (!length_text.empty()) {
        // Unresolved parser spelling: carries its own length expression, never shared.
        return make_array(std::move(element), length, length_text);
    }
    return interned({Array, make_part_key(element), {}, length},
                    [&] { return make_array(std::move(element), length, {}); });
}
// Per thread, for one check_borrows run (crux.hpp TypeFlags): each distinct composite type's
// facts once, built from its parts' entries, so a deep alias costs its depth once per thread
// instead of once per question. A new run (or another program) starts the memo afresh.
struct TypeFlagsMemo {
    struct Entry {
        TypeName name; // keeps LongTypeName* alive while in the memo (zero ABA)
        TypeFlags flags;
        bool cached = false; // false: the type holds a parameter (never answered from here)
    };
    std::unordered_map<uint64_t, Entry> entries;
    uint64_t run = 0;
};
thread_local TypeFlagsMemo* active_type_flags = nullptr;
namespace {
// Whether `type`'s own node is the same in every body (not a parameter or a parametric
// instance, whose spelling names different parameters in different bodies).
bool body_independent(const Type& type) {
    return type.form != Type::Parameter &&
           !(type.form == Type::Named && type.traits && type.traits->parametric);
}
} // namespace
const TypeFlags* memoized_type_flags(const Type& type) {
    auto& entries = active_type_flags->entries;
    if (auto found = entries.find(type.name.memo_key()); found != entries.end()) {
        return found->second.cached ? &found->second.flags : nullptr;
    }
    // Parts first (a leaf part answers in O(1)); then this node's walk reads their entries.
    bool cached = body_independent(type);
    for (const auto* part : {type.element.get(), type.error.get()}) {
        if (part) {
            cached = cached && (part->element ? memoized_type_flags(*part) != nullptr
                                              : body_independent(*part));
        }
    }
    TypeFlagsMemo::Entry entry{type.name, {}, cached};
    if (cached) {
        entry.flags = {type.contains_result_walk(), type.contains_linear_walk(),
                       type.contains_borrow_walk()};
    }
    const auto& stored = entries.emplace(type.name.memo_key(), std::move(entry)).first->second;
    return stored.cached ? &stored.flags : nullptr;
}
TypeFlagsMemo* type_flags_for_run(uint64_t run) {
    thread_local TypeFlagsMemo memo;
    if (memo.run != run) {
        memo.entries.clear();
        memo.run = run;
    }
    return &memo;
}
uint64_t type_flags_run(const TypeFlagsMemo& memo) {
    return memo.run;
}
Type Type::compose(Form form, Type element) {
    return interned({form, make_part_key(element), {}, 0},
                    [&] { return make_composite(form, std::move(element)); });
}
// The normal spelling retains the shape. Append the opaque leaves in traversal order, with
// their capabilities at this point in checking. Named instances and Results carry their keys.
void append_parameter_key(std::string& name, const Type& t, std::string_view owner) {
    if (t.form == Type::Named || t.form == Type::Result) {
        return;
    }
    if (t.form == Type::Parameter) {
        const auto* traits = t.traits.get();
        const unsigned bits =
            traits ? 1u | (traits->copyable ? 2u : 0u) | (traits->borrows ? 4u : 0u) |
                         (traits->mutable_borrows ? 8u : 0u) | (traits->linear ? 16u : 0u) |
                         (traits->linear_root ? 32u : 0u)
                   : 0u;
        // Same-module instances already start with the fully qualified owner. Keep just
        // the site in that case. Cross-module parameters retain the full module name.
        std::string_view scope = t.parameter_scope;
        if (!owner.empty() && scope.size() > owner.size() && scope[owner.size()] == ':' &&
            scope.starts_with(owner)) {
            scope.remove_prefix(owner.size() + 1);
        }
        name.append("@{").append(scope).append(":").append(std::to_string(bits)).append("}");
        return;
    }
    if (t.element) {
        append_parameter_key(name, *t.element, owner);
    }
    if (t.error) {
        append_parameter_key(name, *t.error, owner);
    }
    if (t.params) {
        for (const auto& p : *t.params) {
            append_parameter_key(name, p, owner);
        }
    }
}
Type Type::make_result(Type value, Type error) {
    Type result;
    result.form = Result;
    // result_shape registers the payloads by this name before any enclosing instance
    // is formed. Both the explicit Result<T, E> and the T fails E spelling come here.
    std::string name = "Result<" + value.name;
    append_parameter_key(name, value);
    name += ',';
    name += error.name.str();
    append_parameter_key(name, error);
    name += '>';
    result.name = name;
    result.element = std::make_shared<const Type>(std::move(value));
    result.error = std::make_shared<const Type>(std::move(error));
    result.traits = std::make_shared<TypeTraits>();
    result.traits->enumeration = true;
    return result;
}
Type Type::make_array(Type element, uint64_t length, std::string_view length_text) {
    Type result;
    result.form = Array;
    result.length = length;
    result.length_text = length_text;
    const std::string count = result.length_text.empty() && length != unsized
                                  ? std::to_string(length)
                                  : result.length_text.str();
    result.name = (element.form == Optional || element.reference() || element.form == Owner ||
                           element.form == FnPointer
                       ? '(' + element.name + ')'
                       : element.name.str()) +
                  '[' + (length == unsized ? std::string{} : count) + ']';
    result.element = std::make_shared<const Type>(std::move(element));
    return result;
}
Type Type::make_composite(Form form, Type element) {
    Type result;
    result.form = form;
    if ((form == SharedReference || form == MutableReference) && element.form == Array &&
        element.length == unsized) {
        result.name =
            (form == SharedReference ? "Slice<" : "SliceMut<") + element.element->name + '>';
    } else if (form == Optional) {
        result.name =
            element.form == Optional || element.form == ConstPointer || element.form == FnPointer
                ? '(' + element.name + ")?"
                : element.name + '?';
    } else if (form == Pointer || form == ConstPointer) {
        // `T*`, `const T*`; `const` qualifies the innermost pointee (spec grammar notes).
        const bool group = element.form == Optional || element.reference() ||
                           element.form == Owner || (form == ConstPointer && element.pointer());
        result.name = std::string(form == ConstPointer ? "const " : "") +
                      (group ? '(' + element.name + ')' : element.name.str()) + '*';
    } else {
        result.name = std::string(form == SharedReference    ? "&("
                                  : form == MutableReference ? "&mut ("
                                                             : "own (") +
                      element.name + ')';
    }
    result.element = std::make_shared<const Type>(std::move(element));
    return result;
}
Abi Type::fn_abi() const {
    if (!c_fn_pointer()) {
        return Abi::C;
    }
    const std::string& spelled = name.str();
    const size_t start = std::string_view("extern ").size();
    return parse_abi(std::string_view(spelled).substr(start, spelled.find(' ', start) - start))
        .value_or(Abi::C);
}
Type Type::function_pointer(std::vector<Type> params, Type result, bool c_abi, bool variadic,
                            Abi abi) {
    Type made;
    made.form = FnPointer;
    std::string name = c_abi ? std::string("extern ") + abi_name(abi) + " fn(" : "fn(";
    for (size_t i = 0; i < params.size(); ++i) {
        name += (i ? "," : "") + params[i].name;
    }
    if (variadic) {
        name += params.empty() ? "..." : ",...";
    }
    name += ')';
    if (result.name != "void") {
        name += ':' + result.name;
    }
    made.name = name;
    made.params = std::make_shared<const std::vector<Type>>(std::move(params));
    made.element = std::make_shared<const Type>(std::move(result));
    return made;
}
bool Type::c_variadic() const {
    if (!c_fn_pointer()) {
        return false;
    }
    // The parameter list's own closing parenthesis (a parameter may be a fn type itself).
    const std::string_view spelled = name.str();
    size_t depth = 0;
    for (size_t i = spelled.find(" fn(") + 3; i < spelled.size(); ++i) {
        if (spelled[i] == '(') {
            ++depth;
        } else if (spelled[i] == ')' && --depth == 0) {
            return spelled.substr(0, i).ends_with("...");
        }
    }
    return false;
}
Type Type::map_signature(const std::function<Type(const Type&)>& map) const {
    if (!signature_leaf()) {
        return *this;
    }
    std::vector<Type> mapped;
    mapped.reserve(params->size());
    for (const auto& p : *params) {
        mapped.push_back(map(p));
    }
    Type result = element ? map(*element) : Type{"void"};
    if (form == Interface) {
        const std::string spelled = name.str();
        return fn_interface_type(spelled.substr(0, spelled.find('(')), std::move(mapped),
                                 std::move(result));
    }
    return function_pointer(std::move(mapped), std::move(result), c_fn_pointer(), c_variadic(),
                            fn_abi());
}
Type Type::fn_interface_type(const std::string& kind, std::vector<Type> params, Type result) {
    Type made = function_pointer(std::move(params), std::move(result));
    made.form = Interface;
    made.name = kind + made.name.str().substr(2); // `fn(..)` -> `Fn(..)`
    return made;
}
Type Type::tuple(std::vector<Type> elements) {
    Type made;
    made.form = Tuple;
    std::string name = "(";
    for (size_t i = 0; i < elements.size(); ++i) {
        if (i) {
            name += ", ";
        }
        name += elements[i].name.str();
    }
    name += ')';
    made.name = name;
    made.params = std::make_shared<const std::vector<Type>>(std::move(elements));
    return made;
}
// Hot in lowering (every IR type query): dispatch on the length first, then compare against
// fixed-length views, instead of a chain of strlen + compare calls.
int Type::bits() const {
    using namespace std::string_view_literals;
    const std::string_view n = name.str();
    switch (n.size()) {
    case 2:
        return n == "i8"sv || n == "u8"sv ? 8 : 0;
    case 3:
        if (n == "i16"sv || n == "u16"sv || n == "f16"sv) {
            return 16;
        }
        if (n == "i32"sv || n == "u32"sv || n == "f32"sv) {
            return 32;
        }
        return n == "i64"sv || n == "u64"sv || n == "f64"sv ? 64 : 0;
    case 4:
        if (n == "i128"sv || n == "u128"sv) {
            return 128;
        }
        if (n == "char"sv) {
            return 32;
        }
        if (n == "bf16"sv) {
            return 16;
        }
        return n == "bool"sv ? 1 : 0;
    case 5:
        return n == "isize"sv || n == "usize"sv ? 64 : 0;
    default:
        return 0;
    }
}
Wide minimum(const Type& t) {
    int bits = t.bits();
    if (bits < 1 || bits > 128 || (!t.integer() && t.name != "bool")) {
        throw std::logic_error("integer range queried for a non-integer type");
    }
    return t.signed_int() ? -(Wide{1} << (bits - 1)) : 0;
}
Wide maximum(const Type& t) {
    int bits = t.bits();
    if (bits < 1 || bits > 128 || (!t.integer() && t.name != "bool")) {
        throw std::logic_error("integer range queried for a non-integer type");
    }
    return (Wide{1} << (bits - (t.signed_int() ? 1 : 0))) - 1;
}
// |v| >= 2^128 - 2^103 rounds to +-inf as f32 (halfway past FLT_MAX). One threshold for the
// double path (round_floating) and the constant integer path (checker, D51).
const Wide& f32_overflow_integer() {
    static const Wide threshold = (Wide{1} << 128) - (Wide{1} << 103);
    return threshold;
}
namespace {
// H7.2: binary16 (precision 11, min normal exponent -14) and bfloat16 (8, -126) with their
// largest finite value (f16 65504, bf16 0x7F7F = 255 * 2^120).
struct HalfFormat {
    int precision;
    int min_exponent;
    double max;
};
std::optional<HalfFormat> half_format(const Type& type) {
    if (type.name == "f16") {
        return HalfFormat{11, -14, 65504.0};
    }
    if (type.name == "bf16") {
        return HalfFormat{8, -126, std::ldexp(255.0, 120)};
    }
    return std::nullopt;
}
// The spacing of the format's values around finite nonzero |v| (subnormals share the
// smallest one); every quantum is an exact double.
double half_quantum(double magnitude, const HalfFormat& format) {
    const int exponent = std::max(std::ilogb(magnitude), format.min_exponent);
    return std::ldexp(1.0, exponent - format.precision + 1);
}
} // namespace
std::optional<double> half_max(const Type& type) {
    if (const auto format = half_format(type)) {
        return format->max;
    }
    return std::nullopt;
}
bool half_midpoint(double value, const Type& type) {
    const auto format = half_format(type);
    if (!format || !std::isfinite(value) || value == 0) {
        return false;
    }
    const double scaled = std::abs(value) / half_quantum(std::abs(value), *format);
    return scaled - std::floor(scaled) == 0.5;
}
double round_floating(double value, const Type& type) {
    if (const auto format = half_format(type)) {
        // One RNE rounding of the double (D-H7.5 / D900): the quotient by a power of two is
        // exact, nearbyint rounds ties to even, past max (incl. the tie at max) is +-inf.
        if (!std::isfinite(value) || value == 0) {
            return value;
        }
        const double quantum = half_quantum(std::abs(value), *format);
        const double rounded = std::nearbyint(value / quantum) * quantum;
        return std::abs(rounded) > format->max
                   ? std::copysign(std::numeric_limits<double>::infinity(), value)
                   : rounded;
    }
    if (type.name != "f32") {
        return value;
    }
    if (std::isfinite(value) && std::abs(value) > std::numeric_limits<float>::max()) {
        const double threshold = std::ldexp(1.0, 128) - std::ldexp(1.0, 103);
        double rounded = std::abs(value) >= threshold ? std::numeric_limits<double>::infinity()
                                                      : std::numeric_limits<float>::max();
        return std::copysign(rounded, value);
    }
    return static_cast<double>(static_cast<float>(value));
}
double integer_to_floating(Wide value, const Type& type) {
    if (half_format(type)) {
        // D900: round to odd at 53 bits (sticky bit), exact as a double, then one RNE
        // rounding: 53 >= 8 + 2, so no double rounding even for 128-bit values.
        Wide magnitude = value < 0 ? -value : value;
        int shift = 0;
        while ((magnitude >> 53) != 0) {
            const bool sticky = (magnitude & 1) != 0;
            magnitude >>= 1;
            magnitude |= sticky ? 1 : 0;
            ++shift;
        }
        const double exact = std::ldexp(static_cast<double>(magnitude), shift);
        return round_floating(value < 0 ? -exact : exact, type);
    }
    return type.name == "f32" ? static_cast<double>(static_cast<float>(value))
                              : static_cast<double>(value);
}
// Casts truncate toward zero, then check: valid iff trunc(value) lies in [min, max]. min is 0 or
// -2^k and the bound past max is 2^value_bits, all exact doubles, so the compares are exact.
// Lowering's runtime check (Backend::cast) accepts exactly the same set.
bool floating_in_integer_range(double value, const Type& type) {
    if (!std::isfinite(value)) {
        return false;
    }
    const double truncated = std::trunc(value);
    const int value_bits = type.bits() - (type.signed_int() ? 1 : 0);
    return truncated >= static_cast<double>(minimum(type)) &&
           truncated < std::ldexp(1.0, value_bits);
}
std::string floating_bits(double value) {
    std::ostringstream out;
    out << "0x" << std::hex << std::uppercase << std::setw(16) << std::setfill('0')
        << std::bit_cast<uint64_t>(value);
    return out.str();
}
} // namespace crux
