#pragma once
#include "arena.hpp"
#include "build_cache.hpp"
#include "interner.hpp"
#include "target.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace crux {
struct StringHash {
    using is_transparent = void;
    size_t operator()(std::string_view sv) const noexcept {
        return std::hash<std::string_view>{}(sv);
    }
    size_t operator()(const std::string& s) const noexcept {
        return std::hash<std::string_view>{}(s);
    }
    size_t operator()(const char* s) const noexcept {
        return std::hash<std::string_view>{}(s);
    }
    size_t operator()(InternedString s) const noexcept {
        return std::hash<std::string_view>{}(s.str());
    }
};
template <typename Value>
using StringUnorderedMap = std::unordered_map<std::string, Value, StringHash, std::equal_to<>>;
struct Span {
    size_t start = 0, end = 0;
};
struct Location {
    std::string file;
    Span bytes;
    std::pair<size_t, size_t> start, end;
};
struct Diagnostic {
    std::string code, message;
    Span span;
    std::optional<Location> location;
    std::vector<std::pair<Location, std::string>> related = {};
    // Report order on this thread (Source::fail numbers each diagnostic); merges across units
    // keep it, so the first diagnostic is the first one reported (editor-tooling-r3.md D202).
    uint64_t sequence = 0;
    // A machine-applicable rewrite of `span` (lint quick fixes, D-C219): the replacement text.
    std::optional<std::string> fix = {};
};
struct Stop final : std::exception {
    const char* what() const noexcept override {
        return "compilation stopped";
    }
};
// A use of a declaration that failed to check (`poisoned`): the using declaration stops
// without a diagnostic of its own (D201). Never escapes check(); recover() absorbs it.
struct Poisoned final : std::exception {
    const char* what() const noexcept override {
        return "use of a declaration that failed to check";
    }
};
struct Source {
    std::string path, text;
    std::vector<Diagnostic> diagnostics;
    [[noreturn]] void fail(std::string code, std::string message, Span span);
    [[noreturn]] void fail(Diagnostic diagnostic);
    std::pair<size_t, size_t> position(size_t byte) const;
    Location locate(Span span) const;
    void validate();
    // JSON goes to `out`, human diagnostics to `err` (the driver preformats crash reports, D24).
    void report(bool json, const std::map<std::string, std::string>& checks,
                const std::string& command, const std::string& target,
                std::ostream& out = std::cout, std::ostream& err = std::cerr,
                bool deny_warnings = false) const;
    // Line-start index for position(), built eagerly by validate() (text is final from then on;
    // re-validate after replacing it), so position() is a const read, safe to share across
    // threads, costing O(log lines + column). Offsets fit u32: validate() bounds text to
    // source_size_limit() first. Without an index (unvalidated source, or a text-size change),
    // position() scans from the file start - diagnostics only, never on a hot path.
    std::vector<uint32_t> line_starts = {};
    size_t indexed_size = 0;
    void index_lines();
    // Warnings (`W` codes, e.g. `cruxc check --doc-check`): reported after the errors with
    // severity "warning"; they never change the status or exit code.
    std::vector<Diagnostic> warnings = {};
};
// Value of an environment variable, or nullopt when unset; throws if it cannot be inspected.
std::optional<std::string> environment_value(const char* name);
// Value of `CLYNX_<suffix>`, falling back to legacy `CRUX_<suffix>` when unset.
std::optional<std::string> clynx_env(const char* suffix);
// Program-invocation brand tracking (`clynx`/`clynxc` vs legacy `crux`/`cruxc`).
void set_invoked_program(const char* argv0);
bool invoked_as_legacy_crux();
std::string_view invoked_brand_cli();
std::string_view invoked_brand_compiler();
bool stderr_is_terminal();
void set_stderr_is_terminal_override(std::optional<bool> value);
bool should_warn_legacy_binary();
// `ceiling`, or a lower decimal count from the test-only variable `name`; garbage, empty or larger
// values leave `ceiling`, so the override can only tighten a bound.
size_t internal_lowered_limit(const char* name, size_t ceiling);
// Parser recovery reports at most this many diagnostics per file, then stops with E0002: a UX
// cutoff like clang's -ferror-limit, not a capacity bound. `--error-limit N` (0 = unlimited) on
// cruxc and the crux build commands sets it once, before any parse starts.
constexpr size_t default_error_limit = 32;
void set_error_limit(size_t limit);
size_t error_limit();
// Borrow-check work budget multiplier (borrow-stopgap.md D53): each function body may spend
// scale x max(F, k x body source bytes) analysis units, then stops with E0002; 0 = unlimited.
// A user cutoff, not a cap. `--borrow-work-scale N` on cruxc and the crux build commands sets it
// once, before checking starts; it joins the no-op input-manifest context.
constexpr size_t default_borrow_work_scale = 1;
void set_borrow_work_scale(size_t scale);
size_t borrow_work_scale();
// The E0002 note that ends a file's diagnostics at `limit` (parser and semantic recovery).
std::string error_limit_note(size_t limit);
// Failures this thread reported through Source::fail, and the source of the last one.
struct FailureMark {
    uint64_t count = 0;
    Source* source = nullptr;
};
FailureMark last_failure();
// Cooperative cancellation of one editor analysis (editor-tooling-r3.md D212). A
// CancellationScope binds a flag to the calling thread; poll_cancellation() throws
// AnalysisCancelled once that flag is set. Polled at declaration boundaries: every recover()
// call (checker declarations, borrow-checked functions), each module step of the loader and the
// start of an analysis. recover() lets it through (it is neither Stop nor Poisoned); a catch of
// std::exception on its way out must rethrow it first. A thread with no bound flag (the CLI,
// codegen workers) never stops.
struct AnalysisCancelled final : std::exception {
    const char* what() const noexcept override {
        return "analysis cancelled";
    }
};
class CancellationScope {
  public:
    explicit CancellationScope(const std::atomic<bool>* flag);
    ~CancellationScope();
    CancellationScope(const CancellationScope&) = delete;
    CancellationScope& operator=(const CancellationScope&) = delete;

  private:
    const std::atomic<bool>* previous;
};
void poll_cancellation();
// Test-only observer of this thread's polls (the editor's CRUX_INTERNAL_ANALYSIS_STALL hold inside
// a root recheck): while alive it runs at the start of every poll_cancellation(), itself unbound
// for the call so it may poll in turn. A thread with none pays one null test per poll.
class PollObserver {
  public:
    explicit PollObserver(std::function<void()> observer);
    ~PollObserver();
    PollObserver(const PollObserver&) = delete;
    PollObserver& operator=(const PollObserver&) = delete;
};
// Per-declaration recovery (editor-tooling-r3.md D201, D204). Runs `body`; returns true when it
// completes. A Poisoned use, or an error `source` reported since entry, returns false: the
// caller poisons the declaration and moves on. Everything else stays fatal and propagates: a
// bare Stop (nothing reported), an error reported in another source, an E0002 limit, and the
// file reaching error_limit() (which first appends the E0002 note).
template <typename Body> bool recover(Source& source, Body&& body) {
    poll_cancellation();
    const auto before = last_failure().count;
    try {
        body();
        return true;
    } catch (const Poisoned&) {
        return false;
    } catch (const Stop&) {
        const auto mark = last_failure();
        if (mark.count == before || mark.source != &source || source.diagnostics.empty() ||
            source.diagnostics.back().code == "E0002") {
            throw;
        }
    }
    if (const size_t limit = error_limit(); limit != 0 && source.diagnostics.size() >= limit) {
        source.fail("E0002", error_limit_note(limit), source.diagnostics.back().span);
    }
    return false;
}
// Appends each `others` source's diagnostics from its start index to `root`, then orders
// root's diagnostics from `root_start` on by report order (Diagnostic::sequence). Sources equal
// to `root` are skipped.
void merge_diagnostics(Source& root, size_t root_start,
                       const std::vector<std::pair<const Source*, size_t>>& others);
// P2 b3: re-numbers `source`'s reported diagnostics (sequence != 0) from `first` on in this
// thread's report order, as if this thread had reported them now. Work done on a pool worker
// numbers them on the worker's counter; the thread that adopts the result calls this, so the
// merge order (and last_failure) equals the serial run's.
void adopt_failures(Source& source, size_t first = 0);
// P2 b3: true when this thread has a cancellation flag, a poll observer or bound package
// spellings (an editor analysis or a test hook). Pool workers see none of them, so work that
// must honour them stays on this thread.
bool thread_scopes_bound();
// Runs `work`, then moves what it reported into `units`' sources over to `root`
// (merge_diagnostics) whether it returns or stops; a Stop is rethrown after the merge. A pass
// that reports into several units' sources (instance placement, the borrow check) goes through
// this so no path drops a unit's diagnostic.
template <typename Units, typename Work>
void with_merged_diagnostics(Source& root, const Units& units, Work&& work) {
    const size_t root_start = root.diagnostics.size();
    std::vector<std::pair<const Source*, size_t>> starts;
    starts.reserve(units.size());
    for (const auto& unit : units) {
        starts.emplace_back(unit->source, unit->source->diagnostics.size());
    }
    try {
        work();
    } catch (const Stop&) {
        merge_diagnostics(root, root_start, starts);
        throw;
    }
    merge_diagnostics(root, root_start, starts);
}
// Decimal count without sign or separators; nullopt when malformed or above SIZE_MAX.
std::optional<size_t> parse_count(const std::string& text);
std::string json_string(const std::string& value);
// Per-file source bound (entry file, every imported module, `crux fmt` input and output). Not a
// size policy - a program may hold any number of files - but a representation limit: runtime
// panics and allocation traces pass a source line and column as i32 (`crux_panic`), and both are
// at most the file's byte count + 1 (Source::position, end-of-file spans included), so a file of
// at most INT32_MAX - 1 bytes always fits.
constexpr size_t source_size_representation_limit = size_t{INT32_MAX} - 1;
// The per-file bound in effect: source_size_representation_limit, unless the test-only
// CRUX_INTERNAL_SOURCE_LIMIT (decimal bytes) lowers it, so boundary tests need no 2 GiB files.
// The override can never raise the bound.
size_t source_size_limit();
// "the per-file source limit of N bytes", for diagnostics.
std::string source_size_limit_text();
// L4 (D-C231): bound on one `@build::embed` file. No policy cap (no-arbitrary-limits): the file
// is held in memory and emitted as one constant, so the bound is a representation one, 4 GiB - 1
// bytes. The test-only CRUX_INTERNAL_EMBED_LIMIT (decimal bytes) lowers it, never raises it.
constexpr size_t embed_size_representation_limit = size_t{UINT32_MAX};
size_t embed_size_limit();
// Bound on one `@build::embed_dir` directory: 64 MiB total bytes and 4096 files by default,
// lowered (never raised) by test-only CRUX_INTERNAL_EMBED_DIR_LIMIT /
// CRUX_INTERNAL_EMBED_DIR_MAX_FILES.
constexpr size_t embed_dir_size_ceiling = size_t{64} * 1024 * 1024;
size_t embed_dir_size_limit();
constexpr size_t embed_dir_file_ceiling = 4096;
size_t embed_dir_file_limit();
// Bound on project metadata: crux.toml, crux.lock and the compiler source plan. The lock and plan
// are written by `crux` and grow with the package count (~250 B per package), so the bound sits
// far above any real graph and is checked on write too: crux never writes what it would refuse.
constexpr size_t metadata_size_ceiling = size_t{256} * 1024 * 1024;
// metadata_size_ceiling, unless the test-only CRUX_INTERNAL_METADATA_LIMIT lowers it.
size_t metadata_size_limit();
// "the N-byte metadata limit", for diagnostics.
std::string metadata_size_limit_text();
struct BoundedRead {
    enum Status { Ok, TooLarge, NotRegular, Unreadable, Outside, HardLink } status = Unreadable;
    std::string text;
};
// Reads a regular file of at most `limit` bytes. The type is checked before and after opening
// (no FIFOs, devices or directories) and at most limit + 1 bytes are ever read, so neither a
// huge nor a growing/swapped file can force an unbounded allocation.
BoundedRead read_bounded(const std::filesystem::path& path, size_t limit);
// P2 b3: what std::filesystem::equivalent compares, from one open (Windows: volume serial +
// file id; POSIX: st_dev + st_ino of the followed path); nothing when it cannot be read. Two
// identities are equal exactly when equivalent() of their paths is true.
struct FileIdentity {
    uint64_t volume = 0;
    std::array<unsigned char, 16> id{};
    bool operator==(const FileIdentity&) const = default;
};
std::optional<FileIdentity> file_identity(const std::filesystem::path& path);
// HX1.7 (L1346 / L1348): read_bounded of a file checked to lie under the canonical `root`,
// re-checked on the opened handle: its final path (GetFinalPathNameByHandle, /proc/self/fd,
// F_GETPATH; unreadable = refused) must still be under `root` (Outside: a component swapped
// for a link / junction after the caller's check, or a final-component link), and it must have
// exactly one name (HardLink: a second name can sit outside the root).
BoundedRead read_bounded_confined(const std::filesystem::path& path, size_t limit,
                                  const std::filesystem::path& root);
// Test seam (HX1.7): when the environment variable `name` holds `A|B`, renames A to `A.gone`
// and B onto A, once per process: replays a link swapped in between a path check and its use.
void internal_race_hook(const char* name);
// read_bounded that throws on any failure; the default limit only guards against pathological
// inputs (cache records, build products, manifests).
std::string read_file(const std::filesystem::path& path, size_t limit = size_t{256} * 1024 * 1024);
bool same_path(const std::filesystem::path& a, const std::filesystem::path& b);
void write_file(const std::filesystem::path& path, std::string_view text);
// Writes a sibling staging file and renames it over `path`: readers see old or new, never partial.
void replace_file(const std::filesystem::path& path, const std::string& text);
// Renames a fully written staging file over `destination` (same directory/volume).
void publish_file(const std::filesystem::path& staged, const std::filesystem::path& destination);
// Creates `staged` exclusively (never following a link: a leftover non-directory entry is
// unlinked first, anything that reappears fails closed), writes `text`, and on POSIX copies the
// permission bits of `like` when it is a regular file. A failed write removes `staged`.
void stage_file(const std::filesystem::path& staged, const std::string& text,
                const std::filesystem::path& like);
// Best-effort removal of a directory tree (cleanup paths): on failure prints a warning naming
// the path and the reason to stderr and returns false instead of throwing.
bool remove_tree_or_warn(const std::filesystem::path& path);
// Refuses (std::runtime_error naming the entry and `what`) a tool-managed directory reached
// through a link: each existing entry from `base / <first component of relative>` down to
// `base / relative` must not be a symlink or a Windows name-surrogate reparse point (junction,
// mount point, symlink). `base` itself is trusted and never inspected (empty = the working
// directory); the walk stops at the first missing entry, since the caller creates the rest as
// real directories. Guards build-tree paths inside a possibly untrusted checkout
// (`.crux/compiler/...`, `.crux/build/...`) before anything is removed, written or read there.
void require_no_links(const std::filesystem::path& base, const std::filesystem::path& relative,
                      std::string_view what);
// Exclusive OS advisory lock (LockFileEx / flock) on a persistent lock file, held until
// destruction; the OS releases it if the process dies. Lock files are never deleted. A holder
// that waits more than about 2 s says so on stderr ("waiting for lock <path>").
class FileLock {
  public:
    explicit FileLock(const std::filesystem::path& path);
    ~FileLock();
    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;

  private:
#ifdef _WIN32
    void* handle = nullptr; // HANDLE
#else
    int handle = -1;
#endif
};
// `timeout_ms` 0 = wait forever; else a child still running at the deadline is killed and this
// throws "<tool> timed out" (H1.6b, D524).
// `tool` (P2 a6): a toolchain child the build waits on (lld): Windows opts it out of EcoQoS
// like this process (tune_child); never set for the user's own program.
int process(const std::vector<std::string>& arguments, unsigned timeout_ms = 0, bool tool = false);
struct ProcessOutput {
    int exit_code;
    std::string out, err;
    bool truncated = false;
};
// Captures stdout and stderr, each up to `limit` bytes (then `truncated`). Unbounded by default:
// the children are the compiler (diagnostic JSON grows with the project, and a cut envelope is
// unparseable) and the user's own program. Callers that excerpt output pass a limit. `tail` keeps
// the last `limit` bytes instead of the first (a fuzzer's final crash report ends its output).
// `input` (when given) is the child's whole standard input, handed over through a temporary file.
// `unset_environment` (when given) names variables the child must not inherit, and
// `set_environment` (when given) variables it sees with the given values; built for the child
// alone so this process's environment is never mutated (safe under parallel worker threads).
// `watch` (when given) sees the child's stdout as it is written, in chunks, on a helper thread
// (polled every 50 ms; the last chunk before this returns): live progress (`crux test`).
// `tune_priority`: apply the active `--priority` / EcoQoS policy to the child via `tune_child`;
// for toolchain children only (the linker). Never set for the user's programs (`crux run` /
// `test` / `bench`, the unit-test binary): a lowered test program starves under host load and
// its timing tests fail.
// `user_program`: the child is the user's own program (run / test / bench / fuzz binary): it is
// started at this process's own priority even from a lowered pool worker thread
// (run_at_process_priority). Other children (clang, git, llvm-symbolizer, ...) inherit the
// calling thread's priority as before, so --priority keeps lowering them.
ProcessOutput
capture_process(const std::vector<std::string>& arguments, size_t limit = SIZE_MAX,
                bool tail = false, unsigned timeout_ms = 0, const std::string* input = nullptr,
                const std::vector<std::string>* unset_environment = nullptr,
                const std::vector<std::pair<std::string, std::string>>* set_environment = nullptr,
                const std::function<void(std::string_view)>* watch = nullptr,
                bool tune_priority = false, bool user_program = false);
// Two FNV-1a lanes: a deterministic partition parameter (CGU buckets, D36), not a security hash.
std::pair<uint64_t, uint64_t> fnv_pair(std::string_view text);
// BLAKE3 of `text` as 64 lower-case hex digits (hash.hpp, D39): content identity for caches.
std::string fingerprint(std::string_view text);
// fingerprint() of a file's bytes, streamed (no size limit); throws if it cannot be read.
std::string file_fingerprint(const std::filesystem::path& path);
// Legacy variable-width spelling persisted in crux.lock (format_version 1); do not change.
std::string lock_fingerprint(const std::string& text);
std::filesystem::path executable_path();

struct Token {
    std::string text;
    Span span;
    enum Kind { Word, Number, FloatNumber, Symbol, End, Text, Char } kind;
};
// Decodes the char / byte literal starting at `at` (`'x'` or `b'x'`), reporting E0008 / E0009;
// `at` moves past the closing quote. The lexer and the parser share it (R2 step 1).
uint32_t scan_char_literal(Source& source, size_t& at);
std::string decode_text(Source& source, const Token& token);
// R6a.9f: decodes a `c"..."` / `w"..."` token (text keeps the prefix) like a plain literal;
// an interior NUL (`\0`) is E0010, since C would see the string end there (D-C262).
std::string decode_c_text(Source& source, const Token& token);
// R6a.9g (D-C280): decodes a `b"..."` token (text keeps the prefix) to raw bytes: ASCII source
// bytes plus `\n \r \t \0 \\ \' \" \xNN`; non-ASCII is E0009, any other escape E0007.
std::string decode_byte_text(Source& source, const Token& token);
// Interpolated raw literal `"""..."""` (token.text) with each hole masked to one U+0001 byte:
// mark i sits at text offset `at` and stands for `length` source bytes, so error offsets map
// back to the source (a hole costs one byte per level, not its whole nested extent).
struct RawHoleMark {
    size_t at, length;
};
std::string decode_raw_masked(Source& source, const Token& token,
                              const std::vector<RawHoleMark>& marks);
// One build condition (spec 16 "Build conditions"). A leaf tests `predicate("value")`: a target
// predicate (`os`, `arch`, `family`, `abi`, `env`, `endian`, `pointer_width`) or a build one
// (`build::profile`, `build::feature`). H5.1: `any` / `all` / `not` nodes hold their operands in
// `children`. A declaration's list of conditions = its stacked annotations, ANDed.
struct TargetPredicate {
    enum Kind : uint8_t { Leaf, Any, All, Not };
    std::string predicate, value;
    Span span;
    std::vector<TargetPredicate> children = {};
    Kind kind = Leaf;
};
// H3.1a: one non-target built-in directive (`@layout::align(16)`), checked against the
// src/annotations.hpp registry at parse; number / text = its literal argument, if any.
struct BuiltinAnnotation {
    std::string space, name;
    std::optional<unsigned long long> number;
    std::optional<std::string> text;
    Span span;
    // H7.4: the texts after the first (`@codegen::target_feature("avx2", "fma")`).
    std::vector<std::string> more_texts = {};
    // H3.1b3 (D692 leftover): a named const argument (`PAGE`, `m.PAGE`), folded into `number`
    // by the checker before any layout reads it (E0802 when it is no fitting const).
    std::optional<std::string> constant = std::nullopt;
    Span constant_span = {};
};
// UA.1 (docs/architecture/user-annotations.md): one user annotation `@m::X [{ ... }]` attached to
// a struct, enum, field, variant, or fn declaration.
struct Expr;
struct UserAnnotation {
    std::string path;
    std::vector<Span> segment_spans = {};
    Span path_span = {};
    Span span = {};
    std::shared_ptr<Expr> init;
    // Populated by the checker after resolving and evaluating against `@meta::annotation`:
    std::string resolved_struct; // `<defining_module>.<Struct>`
    std::string canonical_value; // injective text for interface_text and layout_text
    std::string display_value;   // human-readable text for LSP hover
    std::shared_ptr<Expr> evaluated;
};
struct Trivia {
    enum Kind { Whitespace, LineComment, BlockComment, ByteOrderMark } kind;
    Span span;
};
std::vector<Token> lex(Source& source, std::vector<Trivia>* trivia = nullptr);
// One `{expr[,alignment][:format]}` hole of an interpolated literal (string-format.md Syntax):
// `open` / `close` index its braces, the expression is [open + 1, split), the alignment /
// format text (if any) [split, close).
struct InterpolationHole {
    size_t open, split, close;
};
// Editor reads of an interpolated literal (c-lsp-interp): the holes of the `$"` / `$"""`
// literal whose `$` is at `start`, and the tokens of one hole expression [from, to) (a nested
// `$"` token keeps only its opener as text: read it by span). Both fail like the lexer.
std::vector<InterpolationHole> interpolation_holes(Source& source, size_t start);
std::vector<Token> lex_interpolation_hole(Source& source, size_t from, size_t to);
struct SyntaxLayout {
    enum Role {
        None,
        Prefix,
        Suffix,
        AngleOpen,
        AngleClose,
        Block,
        Members,
        Enum,
        Match,
        List,
        Control,
        Tight,
        IfArm // an `if` expression arm: one line when the whole chain fits as values only
    };
    // Logical tokens include parser splits such as nested generic closers and '> ='.
    std::vector<Token> tokens;
    std::vector<std::pair<size_t, Role>> roles;
    // Byte spans of every parsed type path (identifier segments joined by '::').
    std::vector<Span> type_paths = {};
    void mark(size_t byte, Role role) {
        if (roles.empty() || roles.back().first < byte) {
            roles.push_back({byte, role});
            return;
        }
        auto at = std::lower_bound(
            roles.begin(), roles.end(), byte,
            [](const auto& entry, size_t position) { return entry.first < position; });
        if (at != roles.end() && at->first == byte) {
            at->second = role;
        } else {
            roles.insert(at, {byte, role});
        }
    }
    Role role_at(size_t byte) const {
        auto at = std::lower_bound(
            roles.begin(), roles.end(), byte,
            [](const auto& entry, size_t position) { return entry.first < position; });
        return at != roles.end() && at->first == byte ? at->second : None;
    }
};
struct TypeTraits {
    bool copyable = true, cleanup = false;
    bool destructor = false;
    bool enumeration = false;
    bool results = false;
    // R4c c5: a generic struct / enum instance over type parameters (check-only shape).
    bool parametric = false;
    // H2.3c (spec 15 Raw memory rule 8): a `std::memory::Uninit<T>` instance: never dropped
    // (no cleanup whatever T holds) and never Linear (D589).
    bool never_drops = false;
    // GE.1b (spec 12 Atomics rule 6): `interior_root` = a `std::memory::InteriorMut<T>` instance;
    // `interior` = the value holds one (root or any field / payload, settled with the traits).
    bool interior_root = false;
    bool interior = false;
    // R4b b6 (spec 6 Borrowed structs): a `ref struct` (marker, set at declaration) holds the
    // loans of its borrowed fields; `mutable_borrows` = some field holds an exclusive one.
    bool borrows = false;
    bool mutable_borrows = false;
    // DF.3b K20 (D763): some field's drop may read the loans it holds (`Type::drop_reads_loans`);
    // settled with the traits, so a value drops its loans without an own destructor.
    bool loan_drop = false;
    // DF.4a (spec 9 Linear, D-DF1): `linear_root` = the value itself is a must-consume obligation
    // (a `linear struct`, or an instance whose `<linear T>` argument is linear, D869); `linear` =
    // the value holds one (root or any field / payload, settled with the traits).
    bool linear_root = false;
    bool linear = false;
    // RF2.d.6 F-044 (D1092): a `drop fn` struct holds a linear value through an optional field and
    // so stays non-linear (`linear` false); `released_linear` marks it (and what holds it) so a
    // no-drop sink (`memory::forget`, a safe `Uninit.write`) refuses it like a linear value.
    bool released_linear = false;
};
struct Expr;
// Hybrid 8-byte immutable spelling of a type.
// - Bit 0 == 1: interned SymbolId ((id << 1) | 1) in StringInterner for names <= 512 bytes
//   (zero heap allocation, zero atomic refcount, O(1) equality).
// - Bit 0 == 0: intrusive refcounted heap LongTypeName* for huge names > 512 bytes (e.g. from
//   doubling aliases) so long temporary/alias spellings never accumulate in the global interner
//   and are freed deterministically when Types / memos drop.
class TypeName {
    struct LongTypeName {
        std::atomic<uint32_t> refs{1};
        std::string text;
    };
    static_assert(alignof(LongTypeName) >= 8,
                  "LongTypeName alignment must leave TypeName tag bit 0 clear");

    static constexpr size_t kMaxInternedBytes = 512;
    static constexpr uintptr_t kInternedTag = uintptr_t{1};
    static constexpr uintptr_t kEmptyBits =
        (static_cast<uintptr_t>(kEmptySymbolId) << 1) | kInternedTag;

    uintptr_t bits_ = kEmptyBits;

    struct RawTag {};
    TypeName(RawTag, uintptr_t bits) noexcept : bits_(bits) {}

    LongTypeName* long_ptr() const noexcept {
        // NOLINTNEXTLINE(performance-no-int-to-ptr): bit-0 tagged 8-byte hybrid TypeName
        return reinterpret_cast<LongTypeName*>(bits_);
    }

    static uintptr_t make_bits(std::string_view value) {
        if (value.empty()) {
            return kEmptyBits;
        }
        if (value.size() <= kMaxInternedBytes) {
            return (static_cast<uintptr_t>(StringInterner::instance().intern(value)) << 1) |
                   kInternedTag;
        }
        auto* p = new LongTypeName{1, std::string(value)};
        assert((reinterpret_cast<uintptr_t>(p) & kInternedTag) == 0);
        return reinterpret_cast<uintptr_t>(p);
    }

    void release() noexcept {
        if (!is_interned()) {
            LongTypeName* p = long_ptr();
            if (p && p->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                delete p;
            }
        }
    }

  public:
    TypeName() noexcept = default;
    TypeName(std::string_view value) : bits_(make_bits(value)) {}
    TypeName(const std::string& value) : bits_(make_bits(std::string_view(value))) {}
    TypeName(const char* value) : bits_(value ? make_bits(std::string_view(value)) : kEmptyBits) {}
    TypeName(const TypeName& other) noexcept : bits_(other.bits_) {
        if (!is_interned()) {
            long_ptr()->refs.fetch_add(1, std::memory_order_relaxed);
        }
    }
    TypeName(TypeName&& other) noexcept : bits_(other.bits_) {
        other.bits_ = kEmptyBits;
    }
    TypeName& operator=(const TypeName& other) noexcept {
        if (this != &other) {
            if (!other.is_interned()) {
                other.long_ptr()->refs.fetch_add(1, std::memory_order_relaxed);
            }
            release();
            bits_ = other.bits_;
        }
        return *this;
    }
    TypeName& operator=(TypeName&& other) noexcept {
        if (this != &other) {
            release();
            bits_ = other.bits_;
            other.bits_ = kEmptyBits;
        }
        return *this;
    }
    ~TypeName() {
        release();
    }

    static TypeName from_symbol_id(SymbolId id) noexcept {
        return TypeName(RawTag{}, (static_cast<uintptr_t>(id) << 1) | kInternedTag);
    }
    static const TypeName& void_name() noexcept {
        static const TypeName v = from_symbol_id(kVoidSymbolId);
        return v;
    }
    constexpr bool is_interned() const noexcept {
        return (bits_ & kInternedTag) != 0;
    }
    constexpr std::optional<SymbolId> symbol_id() const noexcept {
        return is_interned() ? std::optional<SymbolId>(static_cast<SymbolId>(bits_ >> 1))
                             : std::nullopt;
    }
    // Disjoint 64-bit identity key for caches/memos: odd for interned SymbolId, even aligned
    // pointer for LongTypeName* (callers must keep TypeName alive in the memo to prevent ABA).
    uint64_t memo_key() const noexcept {
        return static_cast<uint64_t>(bits_);
    }
    operator const std::string&() const noexcept {
        return str();
    }
    const std::string& str() const noexcept {
        if (is_interned()) {
            return StringInterner::instance().str(static_cast<SymbolId>(bits_ >> 1));
        }
        return long_ptr()->text;
    }
    // Same interned id or shared LongTypeName allocation: O(1) without comparing text.
    constexpr bool shares(const TypeName& other) const noexcept {
        return bits_ == other.bits_;
    }
    const std::string* identity() const noexcept {
        return &str();
    }
    void swap(TypeName& other) noexcept {
        std::swap(bits_, other.bits_);
    }
    size_t size() const noexcept {
        return str().size();
    }
    constexpr bool empty() const noexcept {
        return bits_ == kEmptyBits;
    }
    char operator[](size_t index) const noexcept {
        return str()[index];
    }
    const char* c_str() const noexcept {
        return str().c_str();
    }
    bool starts_with(std::string_view prefix) const noexcept {
        return str().starts_with(prefix);
    }
    bool starts_with(char prefix) const noexcept {
        return str().starts_with(prefix);
    }
    bool ends_with(std::string_view suffix) const noexcept {
        return str().ends_with(suffix);
    }
    bool ends_with(char suffix) const noexcept {
        return str().ends_with(suffix);
    }
    size_t find(std::string_view needle, size_t from = 0) const noexcept {
        return str().find(needle, from);
    }
    size_t find(char needle, size_t from = 0) const noexcept {
        return str().find(needle, from);
    }
    size_t rfind(char needle, size_t from = std::string::npos) const noexcept {
        return str().rfind(needle, from);
    }
    std::string substr(size_t from, size_t count = std::string::npos) const {
        return str().substr(from, count);
    }
    auto begin() const noexcept {
        return str().begin();
    }
    auto end() const noexcept {
        return str().end();
    }
    friend bool operator==(const TypeName& a, const TypeName& b) noexcept {
        if (a.bits_ == b.bits_) {
            return true;
        }
        if (a.is_interned() != b.is_interned() || a.is_interned()) {
            return false;
        }
        return a.long_ptr()->text == b.long_ptr()->text;
    }
    friend bool operator==(const TypeName& a, InternedString b) noexcept {
        if (a.is_interned()) {
            return static_cast<SymbolId>(a.bits_ >> 1) == b.id();
        }
        return a.long_ptr()->text == b.str();
    }
    friend bool operator==(const TypeName& a, std::string_view b) noexcept {
        return std::string_view(a.str()) == b;
    }
    friend bool operator==(const TypeName& a, const char* b) noexcept {
        return b ? a.str() == b : a.empty();
    }
    friend bool operator==(const TypeName& a, const std::string& b) noexcept {
        return a.str() == b;
    }
    friend auto operator<=>(const TypeName& a, const TypeName& b) noexcept {
        return a.bits_ == b.bits_ ? std::strong_ordering::equal
                                  : (std::string_view(a.str()) <=> std::string_view(b.str()));
    }
    friend auto operator<=>(const TypeName& a, const std::string& b) noexcept {
        return std::string_view(a.str()) <=> std::string_view(b);
    }
    friend auto operator<=>(const TypeName& a, std::string_view b) noexcept {
        return std::string_view(a.str()) <=> b;
    }
    friend auto operator<=>(const TypeName& a, const char* b) noexcept {
        return std::string_view(a.str()) <=> (b ? std::string_view(b) : std::string_view{});
    }
    friend std::string operator+(const TypeName& a, const std::string& b) {
        return a.str() + b;
    }
    friend std::string operator+(const std::string& a, const TypeName& b) {
        return a + b.str();
    }
    friend std::string operator+(const TypeName& a, const char* b) {
        return a.str() + (b ? b : "");
    }
    friend std::string operator+(const char* a, const TypeName& b) {
        return std::string(a ? a : "") + b.str();
    }
    friend std::string operator+(const TypeName& a, char b) {
        return a.str() + b;
    }
    friend std::string operator+(char a, const TypeName& b) {
        return a + b.str();
    }
    friend std::string operator+(const TypeName& a, const TypeName& b) {
        return a.str() + b.str();
    }
    friend std::ostream& operator<<(std::ostream& out, const TypeName& name) {
        return out << name.str();
    }
};
static_assert(sizeof(TypeName) == sizeof(uintptr_t), "TypeName must remain 8 bytes");
// 4-byte interned string replacing cold heap strings in Type and Stmt while remaining drop-in
// compatible with read/assign/compare operations.
using CompactString = InternedString;
struct TypeArgument;
struct Type;
// The recursive facts of one composite type (contains_result / _linear / _borrow), memoized
// per distinct type while check_borrows runs (borrowing.cpp, TypeFlagsScope): the borrow
// checker asks them of every value's type, and a deep alias chain (`type A4000 = A3999[1]`)
// would cost its depth per question, D x U over U uses. Null outside that scope and for a type
// holding a type parameter (the same spelling names other parameters in other bodies).
struct TypeFlags {
    bool result = false, linear = false, borrow = false;
};
struct TypeFlagsMemo;
extern thread_local TypeFlagsMemo* active_type_flags;
const TypeFlags* memoized_type_flags(const Type& type);
// This thread's memo for check_borrows run `run` (emptied when the run changes).
TypeFlagsMemo* type_flags_for_run(uint64_t run);
uint64_t type_flags_run(const TypeFlagsMemo& memo);
struct Type {
    enum Form : uint8_t {
        Named,
        Optional,
        SharedReference,
        MutableReference,
        Owner,
        Result,
        Array,
        // R4c c3 (D114, D115): a generic fn's type parameter inside its own signature / body: a
        // leaf named after the parameter, opaque (not copyable, no cleanup) until bounds say more.
        Parameter,
        // H2.1a (raw-memory.md Types): `T*` / `const T*` raw pointers; `element` = pointee.
        // Copyable, no cleanup, never a borrow (raw pointers are not lifetime-tracked).
        Pointer,
        ConstPointer,
        // R4d d1 (spec 11 Object safety): the referent of an interface reference `&I` /
        // `&mut I`; `name` = the interface's canonical `module.Name`. Unsized: only ever the
        // element of a reference (a fat `{data, vtable}` pair, interface_reference()).
        Interface,
        // R4d d2 (spec 11 Function pointers): `fn(A, B): R`, a thin copyable code pointer;
        // `params` = the parameter types, `element` = the result (`void` when none written).
        // `name` spells the whole signature, so equality is by name.
        FnPointer,
        // L2.1 (core-ergonomics.md D633): parsed `(A, B, ...)` tuple type (`params` = elements);
        // resolve_type_shape lowers it to a canonical structural Named tuple struct.
        Tuple
    } form = Named;
    // R4c c5 slice 5: the parser's `Self` substitution in an impl method (written `Self`, not
    // the target's name): only these become the parametric `Holder<T>` of a generic target.
    bool self_spelled = false;
    // Array length; `unsized` marks the internal `T[]` referent of a `Slice<T>` view.
    static constexpr uint64_t unsized = UINT64_MAX;
    TypeName name = TypeName::void_name();
    uint64_t length = 0;
    // Unresolved array length spelling (display only) from the parser.
    CompactString length_text;
    // Type alias spelling of this (top-level) type, display only; identity is `name`.
    CompactString spelling;
    // Unresolved array length: a constant expression folded during type resolution.
    std::shared_ptr<const Expr> length_expr;
    std::shared_ptr<const Type> element;
    std::shared_ptr<const Type> error;
    std::shared_ptr<TypeTraits> traits;
    // R4c c1 (D114): `Name<A, B>` type arguments as parsed; the checker refuses them (E0901)
    // until generics are checked, so no resolved type carries them.
    std::shared_ptr<const std::vector<TypeArgument>> args;
    // R4d d2: a FnPointer's parameter types (null for every other form).
    std::shared_ptr<const std::vector<Type>> params;
    Type() = default;
    explicit Type(TypeName name) : name(std::move(name)) {}
    Type(const Type&) = default;
    Type(Type&&) noexcept = default;
    Type& operator=(Type value) noexcept {
        std::swap(form, value.form);
        std::swap(self_spelled, value.self_spelled);
        name.swap(value.name);
        std::swap(length, value.length);
        length_text.swap(value.length_text);
        spelling.swap(value.spelling);
        length_expr.swap(value.length_expr);
        element.swap(value.element);
        error.swap(value.error);
        traits.swap(value.traits);
        args.swap(value.args);
        params.swap(value.params);
        return *this;
    }
    // R4d d2: `fn(params): result` (not interned: equality is by the spelled name).
    // R6a.7: `c_abi` = `extern C fn(params): result`, called with the C convention (the name
    // starts with "extern C ", so a C and a native pointer of one signature differ).
    // H9.1a (D-C78): `variadic` = `extern C fn(A, ...)` (C only), spelled with a `...` row.
    // H6.1: `abi` names the convention (`extern win64 fn(..)`); pointers of two ABIs differ.
    static Type function_pointer(std::vector<Type> params, Type result, bool c_abi = false,
                                 bool variadic = false, Abi abi = Abi::C);
    // L2.1 (D633): parsed `(A, B, ...)` tuple type (2+ elements).
    static Type tuple(std::vector<Type> elements);
    bool is_tuple_type() const {
        return (form == Named || form == Tuple) && params != nullptr;
    }
    // R4d d3 slice 3: the `Fn(params): result` interface leaf (`kind` = Fn / FnMut / FnOnce).
    static Type fn_interface_type(const std::string& kind, std::vector<Type> params, Type result);
    // RF2.d.2 (F-035): a `fn(..)` pointer or `Fn(..)` interface leaf with each parameter and
    // the result mapped by `map` (the name re-spelled); any other type unchanged.
    Type map_signature(const std::function<Type(const Type&)>& map) const;
    // RF2.d.2 (F-035): a signature leaf (`fn(..)` / `Fn(..)`) whose parameter types matter.
    bool signature_leaf() const {
        return params && (form == FnPointer || form == Interface);
    }
    bool fn_pointer() const {
        return form == FnPointer;
    }
    bool c_fn_pointer() const {
        return form == FnPointer && name.str().starts_with("extern ");
    }
    // H6.1: the convention of an `extern <abi> fn(..)` pointer (C for any other type).
    Abi fn_abi() const;
    // H9.1a (D-C78): an `extern C fn(A, ...)` pointer: its own parameter list ends in `...`.
    bool c_variadic() const;
    // H4.2c (D889): `T*?` / `(const T*)?` / `(extern C fn ..)?` is one pointer word with a null
    // niche (None = null; a `T*` / C code pointer is never null by type), as C stores it.
    bool null_niche() const {
        return form == Optional && element &&
               (element->form == Pointer || element->form == ConstPointer ||
                element->c_fn_pointer());
    }
    // Composite builders. Without an unresolved length spelling they are interned per thread by
    // the identity of the parts' names (see interned_type_name_bytes): the same parts return the
    // same shared Type.
    static Type compose(Form form, Type element);
    static Type array(Type element, uint64_t length, std::string_view length_text = {});
    static Type result(Type value, Type error);
    static Type make_composite(Form form, Type element);
    static Type make_array(Type element, uint64_t length, std::string_view length_text);
    static Type make_result(Type value, Type error);
    // Whether a value of this type carries result obligations. A reference does not: the
    // obligation stays with the owner of the referent (R4a.7, D148).
    bool contains_result() const {
        if (element && active_type_flags) {
            if (const auto* flags = memoized_type_flags(*this)) {
                return flags->result;
            }
        }
        return contains_result_walk();
    }
    bool contains_result_walk() const {
        return !reference() && !pointer() && !fn_pointer() &&
               (form == Result || (traits && traits->results) ||
                (element && element->contains_result()));
    }
    // DF.4a (spec 9 Linear): whether a value of this type holds a linear value (a must-consume
    // obligation that only a move ends). References and pointers never own their referent.
    bool contains_linear() const {
        if (element && active_type_flags) {
            if (const auto* flags = memoized_type_flags(*this)) {
                return flags->linear;
            }
        }
        return contains_linear_walk();
    }
    bool contains_linear_walk() const {
        return !reference() && !pointer() && !fn_pointer() &&
               ((traits && traits->linear) || (element && element->contains_linear()) ||
                (error && error->contains_linear()));
    }
    // D1092: whether a value of this type holds a linear value its `drop fn` can release
    // (`TypeTraits::released_linear`): not linear itself, but it must not end without drop glue.
    bool contains_released_linear() const {
        return !reference() && !pointer() && !fn_pointer() &&
               ((traits && traits->released_linear) ||
                (element && element->contains_released_linear()) ||
                (error && error->contains_released_linear()));
    }
    // The borrow checker's obligation positions: results (E0301) and linear values (E0208).
    bool contains_obligation() const {
        return contains_result() || contains_linear();
    }
    // GE.1b: whether a value of this type holds an InteriorMut (mutable behind `&`), so its
    // storage may change while only shared borrows exist: never `readonly` / `noalias`. A
    // reference or raw pointer does not (its own slot is not written through it).
    bool contains_interior_mut() const {
        return !reference() && !pointer() && !fn_pointer() &&
               ((traits && traits->interior) || (element && element->contains_interior_mut()) ||
                (error && error->contains_interior_mut()));
    }
    bool reference() const {
        return form == SharedReference || form == MutableReference;
    }
    bool pointer() const {
        return form == Pointer || form == ConstPointer;
    }
    // R4d d1: `&I` / `&mut I`, a fat `{data, vtable}` borrow (dynamic dispatch).
    bool interface_reference() const {
        return reference() && element && element->form == Interface;
    }
    // R4d d3 slice 3 (D748): the referent of `&Fn(A): R` / `&mut FnMut(A): R`, an Interface
    // leaf carrying the signature like a FnPointer (`params`, `element` = result); `name`
    // spells `Fn(..)` / `FnMut(..)` / `FnOnce(..)`. Its vtable has one call slot.
    bool fn_interface() const {
        return form == Interface && params != nullptr;
    }
    bool fn_interface_mutable() const {
        return fn_interface() && name.str().starts_with("FnMut(");
    }
    bool fn_interface_once() const {
        return fn_interface() && name.str().starts_with("FnOnce(");
    }
    // R4d d4 slice 3 (D753): `own Fn(A): R` (FnMut / FnOnce), an owned fat {env, vtable}; the
    // only Owner that is not one thin pointer.
    bool owned_closure() const {
        return form == Owner && element && element->fn_interface();
    }
    bool contains_borrow() const {
        if (element && active_type_flags) {
            if (const auto* flags = memoized_type_flags(*this)) {
                return flags->borrow;
            }
        }
        return contains_borrow_walk();
    }
    bool contains_borrow_walk() const {
        if (pointer() || fn_pointer()) {
            return false;
        }
        if (reference() || ref_struct() || (element && element->contains_borrow()) ||
            (error && error->contains_borrow())) {
            return true;
        }
        if (form == Tuple && params) {
            for (const auto& p : *params) {
                if (p.contains_borrow()) {
                    return true;
                }
            }
        }
        return false;
    }
    // DF.3b K20 (D763): dropping the value may run a destructor that reads the loans it holds: an
    // own `drop fn`, or a field whose drop does (`loan_drop`); an owned field without one cannot
    // reach the loans. A generic body is checked once for all instances, so a non-Copy type
    // parameter (`ref T`) or a generic struct over one counts as reading (conservative there only).
    bool drop_reads_loans() const {
        if (!contains_borrow()) {
            return false;
        }
        switch (form) {
        case Parameter:
            return !(traits && traits->copyable);
        case Named:
            return traits && (traits->destructor || traits->loan_drop || traits->parametric);
        case Optional:
        case Array:
        case Owner:
            return element && element->drop_reads_loans();
        case Result:
            return (element && element->drop_reads_loans()) || (error && error->drop_reads_loans());
        default:
            return false;
        }
    }
    // R4b b6: a `ref struct` value (borrowed fields; storage limited, spec 6). DF.3a (D122):
    // a `<ref T>` parameter's value counts as one too (an opaque loan set, same storage sites).
    bool ref_struct() const {
        return (form == Named || form == Parameter) && traits && traits->borrows;
    }
    // DF.3a (D122): a `<ref T>` parameter's value; its loans have no field structure.
    bool borrow_parameter() const {
        return form == Parameter && traits && traits->borrows;
    }
    bool contains_ref_struct() const {
        return ref_struct() ||
               (!pointer() && !fn_pointer() && element &&
                (element->contains_ref_struct() || (error && error->contains_ref_struct())));
    }
    bool contains_mutable_borrow() const {
        return !pointer() && !fn_pointer() &&
               (form == MutableReference || (ref_struct() && traits->mutable_borrows) ||
                (element && element->contains_mutable_borrow()) ||
                (error && error->contains_mutable_borrow()));
    }
    bool slice() const {
        // Any view: Slice<T> (shared) or SliceMut<T> (mutable) reference to an unsized array.
        return reference() && element->form == Array && element->length == unsized;
    }
    bool copyable() const {
        if (form == Array) {
            return element->copyable();
        }
        if (form == Result) {
            return element->copyable() && error->copyable();
        }
        if (form == Named) {
            return !traits || traits->copyable;
        }
        if (form == Parameter) {
            return traits && traits->copyable; // opaque unless bounded by `Copy` (D458)
        }
        return form != MutableReference && form != Owner &&
               (form != Optional || element->copyable());
    }
    bool needs_cleanup() const {
        if (form == Array) {
            return element->needs_cleanup();
        }
        if (form == Result) {
            return element->needs_cleanup() || error->needs_cleanup();
        }
        return form == Owner || (form == Optional && element->needs_cleanup()) ||
               (form == Named && traits && traits->cleanup);
    }
    int bits() const;
    bool floating() const {
        return name == "f32" || name == "f64" || name == "f16" || name == "bf16";
    }
    // H7.2: `f16` / `bf16`, stored as IR half / bfloat, computed in f32 per operation.
    bool half() const {
        return name == "f16" || name == "bf16";
    }
    // H7.3 (simd.md): `Simd<T, N>` (alias `TxN`), a compiler-known Named leaf spelled
    // "Simd<T, N>" with `element` = the lane type and `length` = N; IR `<N x T>`.
    static Type simd_of(const Type& lane, uint64_t lanes);
    bool simd() const {
        return form == Named && element && name.str().starts_with("Simd<");
    }
    // `char`: a Unicode scalar value held as u32 (R2 step 1); compares only, no arithmetic (D534).
    bool character() const {
        return form == Named && name == "char";
    }
    // `std::string::StringView` (R2 step 3; D780 lang item): `pub ref struct StringView { data:
    // Slice<u8> }` (D781) in the leaf `std::string::view`, marked
    // `@runtime::lang_item("StringView")`. The compiler names it as a text literal's type; its
    // loans follow the generic ref struct rules. `string_view_path` is the spelling users import
    // (`std::string::StringView`).
    static constexpr const char* string_view_name = "std.string.view.StringView";
    static constexpr const char* string_view_path = "std.string.StringView";
    bool string_view() const {
        return form == Named && name == string_view_name;
    }
    // R6a.9f (D-C262): `c"..."` is a `std::ffi::CStr` (NUL-terminated bytes, `.ptr(): const
    // c_char*`) and `w"..."` a `std::ffi::WStr` (NUL-terminated UTF-16 units, `.ptr(): const
    // u16*`). SA.5 (D785): lang item ref structs `{ data: Slice<u8> / Slice<u16> }` (len
    // without the NUL) in the leaf std::ffi::cstr, like StringView; their accessors are std
    // source. `*_path` is the spelling users import (`std::ffi::CStr`).
    static constexpr const char* cstr_name = "std.ffi.cstr.CStr";
    static constexpr const char* wstr_name = "std.ffi.cstr.WStr";
    static constexpr const char* cstr_path = "std.ffi.CStr";
    static constexpr const char* wstr_path = "std.ffi.WStr";
    bool c_string() const {
        return form == Named && (name == cstr_name || name == wstr_name);
    }
    bool integer() const {
        return bits() != 0 && name != "bool" && !floating() && !character();
    }
    bool numeric() const {
        return integer() || floating();
    }
    bool signed_int() const {
        return integer() && name[0] == 'i';
    }
    bool operator==(const Type& other) const {
        return form == other.form &&
               (form == Named || form == Parameter || form == Interface || form == FnPointer
                    ? name == other.name
                    // Shared children (interned resolved types) compare by identity, so a
                    // doubling alias chain is not walked as a tree.
                    : (element == other.element || *element == *other.element) &&
                          (form != Result || error == other.error || *error == *other.error) &&
                          (form != Array || (!length_expr && !other.length_expr
                                                 ? length == other.length
                                                 : length_expr && other.length_expr &&
                                                       length_text == other.length_text)));
    }
};
// 8-byte boxed optional<Type>: avoids embedding a full ~144-byte Type when absent
// (Stmt::annotation, Function::method_type / receiver_path / conformance_qualifier, GenericParam,
// etc.).
class OptionalType {
    std::unique_ptr<Type> ptr;

  public:
    OptionalType() noexcept = default;
    OptionalType(std::nullopt_t) noexcept {}
    OptionalType(const Type& v) : ptr(std::make_unique<Type>(v)) {}
    OptionalType(Type&& v) : ptr(std::make_unique<Type>(std::move(v))) {}
    OptionalType(const OptionalType& o) : ptr(o.ptr ? std::make_unique<Type>(*o.ptr) : nullptr) {}
    OptionalType(OptionalType&&) noexcept = default;
    OptionalType(const std::optional<Type>& o) : ptr(o ? std::make_unique<Type>(*o) : nullptr) {}
    OptionalType(std::optional<Type>&& o)
        : ptr(o ? std::make_unique<Type>(std::move(*o)) : nullptr) {}
    OptionalType& operator=(std::nullopt_t) noexcept {
        ptr.reset();
        return *this;
    }
    OptionalType& operator=(const std::optional<Type>& o) {
        if (o) {
            *this = *o;
        } else {
            ptr.reset();
        }
        return *this;
    }
    OptionalType& operator=(std::optional<Type>&& o) {
        if (o) {
            *this = std::move(*o);
        } else {
            ptr.reset();
        }
        return *this;
    }
    operator std::optional<Type>() const {
        if (ptr) {
            return *ptr;
        }
        return std::nullopt;
    }
    OptionalType& operator=(const Type& v) {
        if (ptr) {
            *ptr = v;
        } else {
            ptr = std::make_unique<Type>(v);
        }
        return *this;
    }
    OptionalType& operator=(Type&& v) {
        if (ptr) {
            *ptr = std::move(v);
        } else {
            ptr = std::make_unique<Type>(std::move(v));
        }
        return *this;
    }
    OptionalType& operator=(const OptionalType& o) {
        if (this != &o) {
            if (o.ptr) {
                if (ptr) {
                    *ptr = *o.ptr;
                } else {
                    ptr = std::make_unique<Type>(*o.ptr);
                }
            } else {
                ptr.reset();
            }
        }
        return *this;
    }
    OptionalType& operator=(OptionalType&&) noexcept = default;
    explicit operator bool() const noexcept {
        return ptr != nullptr;
    }
    bool has_value() const noexcept {
        return ptr != nullptr;
    }
    Type& operator*() & noexcept {
        return *ptr;
    }
    const Type& operator*() const& noexcept {
        return *ptr;
    }
    Type&& operator*() && noexcept {
        return std::move(*ptr);
    }
    Type* operator->() noexcept {
        return ptr.get();
    }
    const Type* operator->() const noexcept {
        return ptr.get();
    }
    Type& value() & {
        if (!ptr) {
            throw std::bad_optional_access{};
        }
        return *ptr;
    }
    const Type& value() const& {
        if (!ptr) {
            throw std::bad_optional_access{};
        }
        return *ptr;
    }
    template <class... Args> Type& emplace(Args&&... args) {
        ptr = std::make_unique<Type>(std::forward<Args>(args)...);
        return *ptr;
    }
    void reset() noexcept {
        ptr.reset();
    }
    friend bool operator==(const OptionalType& a, const OptionalType& b) {
        return (!a.ptr && !b.ptr) || (a.ptr && b.ptr && *a.ptr == *b.ptr);
    }
    friend bool operator==(const OptionalType& a, std::nullopt_t) noexcept {
        return a.ptr == nullptr;
    }
};
// 8-byte boxed Type defaulting to plain `void` when null: saves ~136 bytes per Expr node on
// Expr::cast_type, which is only populated on Cast / Simd / bound-call nodes (<2% of Exprs).
class CompactType {
    std::unique_ptr<Type> ptr;
    static const Type& default_type() noexcept {
        static const Type t;
        return t;
    }
    static bool is_plain_default(const Type& v) noexcept {
        return v.form == Type::Named && v.name == "void" && !v.self_spelled && v.length == 0 &&
               v.length_text.empty() && v.spelling.empty() && !v.length_expr && !v.element &&
               !v.error && !v.traits && !v.args && !v.params;
    }

  public:
    CompactType() noexcept = default;
    CompactType(const Type& v) : ptr(is_plain_default(v) ? nullptr : std::make_unique<Type>(v)) {}
    CompactType(Type&& v)
        : ptr(is_plain_default(v) ? nullptr : std::make_unique<Type>(std::move(v))) {}
    CompactType(const CompactType& o) : ptr(o.ptr ? std::make_unique<Type>(*o.ptr) : nullptr) {}
    CompactType(CompactType&&) noexcept = default;
    CompactType& operator=(const Type& v) {
        if (is_plain_default(v)) {
            ptr.reset();
        } else if (ptr) {
            *ptr = v;
        } else {
            ptr = std::make_unique<Type>(v);
        }
        return *this;
    }
    CompactType& operator=(Type&& v) {
        if (is_plain_default(v)) {
            ptr.reset();
        } else if (ptr) {
            *ptr = std::move(v);
        } else {
            ptr = std::make_unique<Type>(std::move(v));
        }
        return *this;
    }
    CompactType& operator=(const CompactType& o) {
        if (this != &o) {
            if (o.ptr) {
                if (ptr) {
                    *ptr = *o.ptr;
                } else {
                    ptr = std::make_unique<Type>(*o.ptr);
                }
            } else {
                ptr.reset();
            }
        }
        return *this;
    }
    CompactType& operator=(CompactType&&) noexcept = default;
    bool present() const noexcept {
        return ptr != nullptr;
    }
    const Type& get() const noexcept {
        return ptr ? *ptr : default_type();
    }
    operator const Type&() const noexcept {
        return get();
    }
    const Type* operator->() const noexcept {
        return &get();
    }
    void reset() noexcept {
        ptr.reset();
    }
};
// One argument of a parsed `<...>` list (D559): a type, or a constant expression (an integer
// literal or a braced `{ expr }`) for a `const` parameter. A bare name parses as a type; the
// checker decides later whether it names a const parameter.
struct TypeArgument {
    Type type;
    std::shared_ptr<const Expr> value;
    Span span;
    // RF2.d.6 (F-031): a checker-made argument already resolved (canonical `mod.Name`, which
    // the calling unit may not be able to spell); instantiate_type takes it as is.
    bool resolved = false;
};
using TypeArguments = std::vector<TypeArgument>;
// `<T: A + B, const N: usize>` on a fn / struct / enum / alias (R4c c1, D114): parsed and kept
// for the formatter / tools. R4c c3: free generic fns check once (D115); other generic
// declarations stay E0901 until c5 / c6.
struct Interface;
struct Unit;
struct GenericParam {
    std::string name;
    Span span;
    std::vector<std::string> bounds; // interface paths, `+`-joined in source
    OptionalType const_type;         // set for `const N: T`
    bool linear = false;             // D-C216: the `<linear T>` prefix
    bool ref = false;                // DF.3a (D122): the `<ref T>` prefix (borrowed args)
    OptionalType default_type;       // R4c c7: `<Rhs = Self>` (interface params only)
    // Checker (c3): the opaque Type::Parameter type, and each bound's interface + its unit.
    Type type = {};
    std::vector<std::pair<Unit*, const Interface*>> interfaces = {};
    // c3 slice 2 (D458): the builtin marker bounds `Copy` / `Linear` (std_ops.cx waits for c7).
    bool copy_bound = false, linear_bound = false;
    // H2.3b (D575): the builtin marker bound `Plain` (spec section 15 Raw memory rule 7).
    bool plain_bound = false;
    // H4.1: the builtin marker bounds `Share` / `Transfer` (spec 12 rule 7), structural.
    bool share_bound = false, transfer_bound = false, reload_safe_bound = false;
    // UA.2: `std::meta::Record` builtin marker bound (all user `struct` and `c struct` types).
    bool record_bound = false;
    // UA.5: `std::meta::Enum` builtin marker bound (all user `enum` types).
    bool enum_bound = false;
    // c7 slice 5 (D737): a bound's written interface args (`T: ops::Mul<f32>`), parallel to
    // `bounds` (null = none written); the checker's resolved ones parallel `interfaces`
    // (leading written args only; the rest take the interface defaults, `Self` = the type).
    std::vector<std::shared_ptr<const TypeArguments>> bound_args = {};
    std::vector<std::vector<Type>> interface_args = {};
    // R4d d3 slice 2 (D747): `F: Fn(A): R` / `FnMut(A): R` = the written signature as a
    // `fn(A): R` type (parser), resolved into `fn_signature` by the checker. A call `f(a)` on
    // `f: F` checks against it; each instance calls the closure type's fn directly.
    OptionalType fn_bound = {};
    OptionalType fn_signature = {};
    bool fn_bound_mutable = false;
    // R4d d4 slice 2 (D752): `F: FnOnce(A): R`: `f(a)` passes `move f` (one call).
    bool fn_bound_once = false;
    // R4-2 (D1013): a function parameter `T: I` gets one parameter `T.Name` per bounded
    // associated type of its bounds (type = the projection leaf, interfaces = Name's bounds);
    // scope lookups of a projection find it here. One level (never a projection's own).
    std::vector<GenericParam> projections = {};
};
// Bytes of distinct composite type names this thread has spelled (the interning cache's text).
size_t interned_type_name_bytes();
// Empties this thread's interning cache (types already built stay valid: they own their names
// and parts). check() calls it so the cache holds one compilation's types, not every
// compilation a long-lived thread (fuzzer, editor service) ever ran.
void reset_type_interning();
// The shared Type of a primitive or other leaf name, so composites built on it intern.
Type canonical_type(const TypeName& name);
// Host integer for constants (D44): operands lie in [-2^127, 2^128 - 1] (i128 min .. u128 max),
// so every fold intermediate (sums < 2^129, bounded products, `(a & mask) << 127` < 2^255) fits
// and the final range check is exact. Clang C++ extension (warns only under -pedantic).
using Wide = _BitInt(256);
// Compact host constant (16 bytes instead of 48 bytes, preserving 16-byte alignment):
// values fitting in int64_t (99.99% of constants) are stored inline with zero heap allocation;
// wider 128/256-bit constants spill to a 16-byte-aligned heap Wide.
class alignas(16) WideConstant {
    struct alignas(16) HeapWide {
        Wide value;
    };
    union {
        int64_t small_value = 0;
        HeapWide* big_value;
    };
    uint8_t state = 0; // 0 = absent, 1 = inline int64_t, 2 = heap HeapWide*

    void assign_wide(Wide v) {
        if (v >= static_cast<Wide>(INT64_MIN) && v <= static_cast<Wide>(INT64_MAX)) {
            if (state == 2) {
                delete big_value;
            }
            small_value = static_cast<int64_t>(v);
            state = 1;
        } else {
            if (state == 2) {
                big_value->value = v;
            } else {
                big_value = new HeapWide{v};
                state = 2;
            }
        }
    }

  public:
    WideConstant() noexcept = default;
    WideConstant(Wide value) {
        assign_wide(value);
    }
    WideConstant(const WideConstant& other) {
        if (other.state == 1) {
            small_value = other.small_value;
            state = 1;
        } else if (other.state == 2) {
            big_value = new HeapWide{other.big_value->value};
            state = 2;
        }
    }
    WideConstant(WideConstant&& other) noexcept : state(other.state) {
        if (state == 1) {
            small_value = other.small_value;
        } else if (state == 2) {
            big_value = other.big_value;
            other.big_value = nullptr;
            other.state = 0;
        }
    }
    ~WideConstant() {
        if (state == 2) {
            delete big_value;
        }
    }
    WideConstant& operator=(const WideConstant& other) {
        if (this != &other) {
            if (other.state == 0) {
                reset();
            } else if (other.state == 1) {
                if (state == 2) {
                    delete big_value;
                }
                small_value = other.small_value;
                state = 1;
            } else {
                assign_wide(other.big_value->value);
            }
        }
        return *this;
    }
    WideConstant& operator=(WideConstant&& other) noexcept {
        if (this != &other) {
            if (state == 2) {
                delete big_value;
            }
            state = other.state;
            if (state == 1) {
                small_value = other.small_value;
            } else if (state == 2) {
                big_value = other.big_value;
                other.big_value = nullptr;
                other.state = 0;
            }
        }
        return *this;
    }
    WideConstant& operator=(Wide next) {
        assign_wide(next);
        return *this;
    }
    explicit operator bool() const noexcept {
        return state != 0;
    }
    Wide operator*() const noexcept {
        return state == 2 ? big_value->value : static_cast<Wide>(small_value);
    }
    void reset() noexcept {
        if (state == 2) {
            delete big_value;
        }
        small_value = 0;
        state = 0;
    }
};
Wide minimum(const Type& type);
Wide maximum(const Type& type);
const Wide& f32_overflow_integer();
double round_floating(double value, const Type& type);
// H7.2: the largest finite f16 / bf16 (nothing for other types); whether `value` lies exactly
// halfway between two neighbouring values of that format (a literal needs its decimal there).
std::optional<double> half_max(const Type& type);
bool half_midpoint(double value, const Type& type);
double integer_to_floating(Wide value, const Type& type);
bool floating_in_integer_range(double value, const Type& integer_type);
std::string floating_bits(double value);
struct MatchArm;
struct Function;
struct Structure;
// R4c c4 (D116): a call to a generic fn and its bound type arguments (concrete outside generic
// bodies; inside one they may mention the caller's own parameters until the instance clone
// substitutes them).
struct InstanceCall {
    const Function* generic;
    std::vector<Type> args;
};
// H2.2a: the pointer methods that need a sized pointee (GEP element / size_of divisor); a `void*`
// receiver is E0102 (D653), also after a generic instance substitutes `T = void`.
inline bool pointer_arithmetic_method(std::string_view name) {
    return name == "add" || name == "sub" || name == "offset" || name == "wrapping_add" ||
           name == "wrapping_sub" || name == "wrapping_offset" || name == "diff";
}
// D665: `p.read*` copies the pointee out with no loan, so a pointee holding a borrow
// (`&T`, `&mut T`, a view, StringView, or an optional / result / array of one) is E0102: the
// copy would be a reference with no lifetime tie. Struct fields and generic type
// arguments never hold borrows (no `ref struct` yet, E0204), so the element chain is the
// whole walk; generic fns are re-checked per instance (codegen/instances.cpp clone).
inline bool pointer_read_method(std::string_view name) {
    return name == "read" || name == "read_unaligned" || name == "read_volatile";
}
// A raw pointer is never a borrow (H2.1a): its pointee is not lifetime-tracked. One walk:
// a 4000-deep alias array costs O(depth), not O(depth^2) (no contains_borrow() per level).
inline bool stores_borrow(const Type& type) {
    if (type.pointer()) {
        return false;
    }
    return type.reference() || type.ref_struct() ||
           (type.element && stores_borrow(*type.element)) ||
           (type.error && stores_borrow(*type.error));
}
// D776: a result whose only borrows are shared ref struct values (`StringView`, `StringView?`,
// a Result of one): with no borrowed input it can only hold static loans (text literals), so
// it needs no borrow source. Slice 2c (D780): keyed on the ref struct, not the StringView name.
// RF1.c (D1029): a shared reference whose referent holds no loans (`Slice<u8>`, `&T`) too; the
// borrow checker (verify_return) admits only static-text loans in it.
inline bool static_text_result(const Type& type) {
    if ((type.form == Type::Named && type.ref_struct() && !type.traits->mutable_borrows) ||
        !type.contains_borrow() ||
        (type.form == Type::SharedReference && type.element &&
         (type.element->form == Type::Array && type.element->length == Type::unsized
              ? static_text_result(*type.element->element)
              : !type.element->contains_borrow()))) {
        return true;
    }
    if (type.form != Type::Optional && type.form != Type::Result) {
        return false;
    }
    return type.element && static_text_result(*type.element) &&
           (!type.error || static_text_result(*type.error));
}
// R4d d3 slice 2 (D747): the link-name marker of a call `f(a)` on a Fn-bounded `f: F` in a
// generic body (args[0] = `&f` / `&mut f`); each instance rewrites it to a direct call.
inline constexpr std::string_view closure_bound_call = "crux_closure_bound$";
// R4d d3 slice 6 (D754): the link-name marker of a `&p` (p: `fn(A): R`) -> `&Fn(A): R` Cast;
// lowering names the real vtable + thunk after the pointer's IR signature.
inline constexpr std::string_view fn_pointer_vtable = "crux_vt$fnptr";
// D116: link name of a generic fn's instance = base + `$g` + 32 hex of BLAKE3(canonical args).
std::string instance_link_name(const std::string& base, const std::vector<Type>& args);
// SA.12 (sa12-store-loans.md, D-C314): a `d: &mut T` parameter (`T` a `ref` type parameter)
// the callee may store any `T` it receives into, and the parameters that can deliver one.
// `Value` sources are `T` (their loans), `Referent` ones `&T` / `&mut T` (their referent's
// carried loans), `Other` ones mention `T` otherwise (no position map, D-C315). A dest whose
// referent only mentions `T` (`&mut T?`) is not `exact`: every source is `Other` for it.
struct StoreInto {
    enum Kind : uint8_t { Value, Referent, Other };
    struct Source {
        size_t index;
        Kind kind;
    };
    std::vector<Source> sources;
    size_t dest;
    bool exact;
    // R4-5 (D1018, D1023): the `Value` sources' loans may land anywhere in `*d` (position
    // unknown): `ArenaList.push` (sealed, `opaque`) or a container store (`d: &mut R`, `R` a
    // borrow-carrying type other than `T`, by-value sources mentioning `T`). A local dest takes
    // them at its root (`opaque`) or at every borrow position of its referent (D1024).
    bool whole = false;
    // R4-5 (D1018): the sealed `ArenaList.push`: the referent's fields are private to its
    // module, so the caller reaches stored values only through `pop_front` (all list loans).
    bool opaque = false;
};
using StorePlan = std::shared_ptr<const std::vector<StoreInto>>;
struct Expr {
    enum Kind {
        Integer,
        Float,
        Boolean,
        Name,
        Call,
        Unary,
        Binary,
        Cast,
        Initializer,
        Member,
        Null,
        Present,
        OptionalTest,
        Borrow,
        Dereference,
        Move,
        MethodCall,
        Temporary,
        PlaceValue,
        New,
        Variant,
        Match,
        Try,
        // R9 step 3: `await op`, args = {op}; the operation's result (`R` / `R fails E`).
        Await,
        ArrayLiteral,
        ArrayRepeat,
        Index,
        Length,
        // `base.slice(start, end)`: args = {base place, start, end}; the result is a view.
        Subslice,
        // `&raw place` / `&raw mut place` (spec 15 Raw memory rule 2): text "&raw" or
        // "&raw mut"; args = {place}. The place's address as `const T*` / `T*`, never a loan.
        RawAddress,
        // H2.2a built-in pointer method (raw-memory.md Provenance lowering): text = the method
        // (`add`, `wrapping_sub`, `diff`, `addr`, `with_addr`, `expose_provenance`, `cast`, ..);
        // args = {receiver pointer, operand?}. Made by the checker from a MethodCall.
        PointerMethod
    } kind;
    Span span;
    std::string text;
    std::vector<AstPtr<Expr>> args;
    std::vector<AstPtr<MatchArm>> arms;
    // `[v; count]` repeat count: a constant expression kept outside `args` so value walkers
    // (borrowing, liveness, lowering) never evaluate it.
    std::shared_ptr<const Expr> count;
    // cast_type: a Cast's target; on a `T.name(..)` bound Call (R4-1) the type parameter T.
    Type type;
    CompactType cast_type;
    WideConstant constant;
    std::optional<double> floating_constant;
    int symbol = -1;
    int dyn_slot = -1; // R4d d1: see dyn_interface; R4d d2: fn_pointer_slot below
    // R4d d2: dyn_slot == fn_pointer_slot marks a Name that is a named function's address
    // (link_name = the function, type = its `fn(..)` pointer type) and a Call through a
    // function pointer (args[0] = the pointer value, then the arguments; link_name empty).
    static constexpr int fn_pointer_slot = -2;
    // (Small fields sit beside `symbol` so Expr carries no padding hole: clang-analyzer Padding.)
    bool parenthesized = false;
    // D667: a value read of a place rooted at a raw `*p` (`let r = *p`, `(*p)[i]` as a value);
    // a generic instance re-checks that the copied type holds no borrow.
    bool raw_value_read = false;
    // L1 (D632): an Index written with a range, `xs[a..b]` (args base, start [, end]); the
    // checker makes it a Subslice. Two args = no end (`xs[a..]`, to the length).
    bool range_index = false;
    // RF1.a (D1026): an Initializer ending in `..` (`{ width: 1280, .. }`): every omitted
    // field takes its default (omission works without it too; `..` documents it).
    bool rest_defaults = false;
    // Integer spelled as a char literal (`'a'`: char) or byte literal (`b'a'`: u8); `text` is
    // then the decimal scalar value.
    // Text: a string literal (`"..."`, R2 step 3) typed `StringView`; `text` holds the decoded
    // UTF-8 bytes and there is no integer constant. `@build::embed_text` is one too.
    // Bytes: `@build::embed("file")` typed `Slice<u8>`; `text` holds the file's bytes (L4).
    // CText / WText: `c"..."` / `w"..."` (R6a.9f) typed CStr / WStr; `text` holds the decoded
    // UTF-8 bytes without the NUL (lowering appends it; WText encodes UTF-16 there).
    // DirEntries: `@build::embed_dir("dir")` typed `Slice<(StringView, Slice<u8>)>`; `args` holds
    // pairs of (Text path, Bytes content) expressions populated by the loader.
    enum class Literal : uint8_t {
        Number,
        Char,
        Byte,
        Text,
        Bytes,
        CText,
        WText,
        DirEntries
    } literal = Literal::Number;
    // The `type_args` (below) were written before a later `.member` (`Pair<u8>.make()`): they
    // belong to the type, not to a generic method (`Holder.pick<i32>()`, D468).
    bool type_args_on_type = false;
    // The parser wrote the impl target for `Self` here (impl method body): a generic target
    // becomes its parametric instance in adopt_owner_generics (c5 slice 7).
    bool self_spelled = false;
    // R5.8a (D615): a Borrow the checker built around an ArrayLiteral of a `params` call's
    // trailing arguments: the literal types itself from the view's element and the result is
    // always the `Slice<T>` view of a caller temp array.
    bool params_pack = false;
    size_t tree_depth = 1;
    size_t module_segments = 0;
    // `size_of<T>()`, `ArrayList<u8>.create()`: explicit type arguments on a Name (spec section
    // 11 expression rule, D560); refused by the checker (E0901) until generics are checked.
    std::shared_ptr<const TypeArguments> type_args;
    std::shared_ptr<const InstanceCall> instance_call; // R4c c4: set on a generic fn's call
    InternedString link_name;
    // IS1 A6 slice 2: a bound call's interface (Function::bound_interface), else nullptr.
    const Interface* bound_interface = nullptr;
    // R4d d1: a dynamic call through `&I` / `&mut I` (args[0] = the fat receiver): the
    // interface and the requirement's vtable slot; link_name is empty. A coercion `&T` ->
    // `&I` is a Cast typed interface_reference() whose link_name = the vtable symbol and
    // field_names = the slot functions' link names ("" = a slot not callable through `&I`).
    // (dyn_slot sits beside `symbol` so Expr carries no padding hole.)
    const Interface* dyn_interface = nullptr;
    // R4d d1b: on such a Cast from a generic instance, the instance each slot links to
    // (index-aligned with field_names; nullptr = a plain fn). A Cast whose link_name is empty
    // coerces a type parameter: the instance clone resolves the vtable (codegen/instances.cpp).
    std::shared_ptr<const std::vector<std::shared_ptr<const InstanceCall>>> dyn_slot_calls;
    // c7 slice 5 (D737): the bound's written interface args (Function::bound_arguments).
    std::shared_ptr<const std::vector<Type>> bound_arguments;
    std::optional<size_t> borrow_source;
    std::vector<size_t> borrow_field; // R4b b7: `from p.field` path of the callee
    // R4-14 (D949): the callee's further `from a, b` sources (Function::borrow_sources_more).
    std::shared_ptr<const std::vector<size_t>> borrow_sources_more;
    // H3.2a: a place inside a packed record whose guaranteed alignment is below its type's
    // natural one (0 = naturally aligned); a reference to it is E0833.
    uint64_t packed_align = 0;
    // H3.3a: a Member naming a `@layout::bits(W)` field: its W (0 = not a bitfield); no
    // `&` / `&mut` / `&raw` (E0833).
    uint64_t bit_width = 0;
    // SA.12 (D-C314): the callee's store plan (Function::store_into) and its `T from d` result
    // (Function::store_result).
    StorePlan store_into;
    // R4b b3 (spec 8): a `try` whose error becomes this variant (`cause`) of the enclosing
    // function's error enum; -1 = the error passes through unchanged.
    int wrap = -1;
    // Packed boolean flags (contiguous to eliminate padding holes).
    bool borrow_carried = false; // DF.3b slice 8 (D770): Function::borrow_carried
    bool is_place = false, mutable_place = false;
    // R9 step 8 (D652): an Await that is a `yield e;` statement of a `gen fn` (args[0] = e).
    bool yield_value = false;
    // SO.2 slice 2: a written `x as T` at a call argument / `return` that expects T where x
    // already is T or widens to it (D935); `cruxc check --lint` reports it (W0921).
    bool redundant_cast = false;
    bool union_member = false; // H3.1b3: Member of a `c union` (a borrow takes the whole union)
    bool terminates = false;
    bool statement_match = false;
    // R4c c7 slice 4 (D736): a call whose arguments after the first are evaluated before the
    // first: `a.index_mut(i)` (the index before the `&mut a` receiver borrow, a two-phase
    // borrow in effect) and the operator call of `a[i] op= v` (the right side before the place).
    bool operands_first = false;
    // R5.6a (D838): a call to a sealed fresh-loan fn (Function::fresh_loan).
    bool fresh_loan = false;
    // R4-5 slice 3c (D1034): a call to the sealed `ArenaList.get` (Function::carried_view).
    bool carried_view = false;
    bool store_result = false;
    // R8.3 (concurrency.md S1-S2): a call to the shipped `thread::Scope.start`
    // (Function::scoped_spawn): its closure's loans must be the scope body's inputs and stay
    // live until the body ends.
    bool scoped_spawn = false;
    // Binary `+` built from `$"..."` (string-format.md F0): folded or refused per D600 / D607.
    bool interpolation = false;
    // R5.9a: a hole the handler lowering already checked before placing it in a step call;
    // the step's own check takes it as is.
    bool prechecked = false;
    bool result_constructor = false;
    // The checker folded a `memory::size_of` / `align_of` / `offset_of` query here (the LSP
    // hovers its value; an offset_of becomes a plain Integer, so the kind alone cannot tell).
    bool layout_query = false;
    // L4 (core-ergonomics.md section 4): a `@build::embed` / `@build::embed_text` literal whose
    // file the loader has not read yet; `text` holds the written path until then.
    bool embed_pending = false;
    std::vector<std::string> field_names;
    std::vector<size_t> field_indices;
};
using E = AstPtr<Expr>;
struct Stmt {
    enum Kind : uint8_t {
        Block,
        Binding,
        Expression,
        Assign,
        If,
        IfLet,
        While,
        For,
        Return,
        Break,
        Continue,
        Defer,
        Match,
        Discard,
        ConstFor
    } kind;
    bool mutable_binding = false;
    // R4c c7 slice 4 (D736): an assignment whose place holds an `a.index_mut(i)` call: the right
    // side is evaluated before the place (Rust's order for `a[i] = v`), so the `&mut a` loan
    // starts only after the operands are computed and `b[0] = b[1]` borrow-checks.
    bool value_first = false;
    // `unsafe { ... }` (R2 step 5, D556): a Block whose statements may perform unsafe operations.
    bool unsafe_block = false;
    // L8 (D-C221): a Match statement the parser built from `if let PATTERN = v { } else { }`;
    // the formatter lays it out as the `if` statement it was written as.
    bool if_let_pattern = false;
    // L1: the Block a range `for` became (parser range_for): its second hidden binding takes
    // the first one's type, so `0..n` counts in n's type.
    bool range_for = false;
    // L1 slice 2: the Block a `for (x in xs)` became (view form); `for_exclusive` = written
    // `&mut xs`. The checker swaps in the Iterator protocol form for a non-view iterable.
    bool for_in = false;
    bool for_exclusive = false;
    bool for_enumerate = false;
    // R4-4: the statements a destructuring `let` became after its hidden binding (one field
    // binding per listed field, then the end marker: a Discard naming the hidden binding that
    // drops the rest fields and never runs the destructor).
    bool destructure_part = false;
    bool destructure_end = false;
    int symbol = -1;
    // L5: a labeled `break` / `continue`: the index of its target loop in the enclosing-loop
    // stack (0 = outermost loop of the function); -1 = the innermost loop.
    int loop_depth = -1;
    Span span;
    InternedString name;
    CompactString op;
    // L5 (core-ergonomics.md section 5): `outer: while (...)` names its loop; `break outer;` /
    // `continue outer;` name their target. The checker resolves a named jump to `loop_depth`.
    CompactString label;
    // R4-4: `let T { a, b: x, .. } = v;` is the hidden binding `let $dN = v;` carrying the
    // written pattern, then `let a = move $dN.a; let x = move $dN.b;` and the end marker.
    struct Destructure {
        Type type;
        std::vector<std::string> fields, names;
        std::vector<Span> spans;
        std::vector<size_t> indices;
        size_t arity = 0;
        bool rest = false;
        bool tuple = false;
        bool allow_ref = false;
    };
    std::shared_ptr<const Destructure> destructure;
    // UA.2 / UA.5 / M3: `const for [<F: Bounds>] (f in meta::fields<T>() | meta::variants<E>() |
    // v.fields() | meta::methods<T>() | m.match_fn*<...>()) { body }`.
    struct ConstForInfo {
        enum class Kind : uint8_t { Fields, Variants, VariantFields, Methods, MethodSig };
        Kind kind = Kind::Fields;
        std::string var_name;
        Span var_span;
        std::string param_name;
        std::vector<GenericParam> bounds;
        std::vector<Type> prefix_types;
        Type target_type;
        Type field_type;
        int parent_variant_symbol = -1;
    };
    std::shared_ptr<ConstForInfo> const_for;
    OptionalType annotation;
    Type type;
    E expr, condition, place;
    std::vector<AstPtr<Stmt>> statements;
    AstPtr<Stmt> body, otherwise, init, increment;
};
using S = AstPtr<Stmt>;
// L8 (D-C220): value pattern range (inclusive or half-open).
struct MatchValuePattern {
    E low, high;
    Span span;
    bool exclusive = false;
    Wide last() const {
        return high ? Wide(*high->constant) - (exclusive ? 1 : 0) : Wide(*low->constant);
    }
};
// L2.2c: recursive tuple/struct/literal/bool pattern tree inside a `match` / `if let` arm.
// Variant (tuple-variant fix): `.v` / `.v { f: p, g }` / `ok(p)` / `err(p)` as a sub-pattern;
// `name` = the variant as written (`.v`, or `ok` / `err` without a dot = the positional
// result form); `entries` = the payload fields (`payload` for `ok` / `err`).
struct MatchPattern {
    enum class Kind { Wildcard, Binding, Tuple, Struct, Value, Bool, Variant };
    Kind kind = Kind::Wildcard;
    Span span;
    std::string name;
    OptionalType struct_type;
    struct Entry {
        std::string key;
        Span span;
        std::shared_ptr<MatchPattern> sub;
    };
    std::vector<Entry> entries;
    std::vector<MatchValuePattern> values;
    bool bool_val = false;
    size_t arity = 0;
    bool rest = false;
};
struct MatchArm {
    Span span;
    std::string variant;
    std::vector<std::string> fields, bindings;
    std::vector<size_t> field_indices;
    std::vector<int> symbols;
    std::vector<Type> types;
    size_t variant_index = 0;
    bool wildcard = false, terminates = false;
    bool positional = false;
    bool is_struct_pattern = false;
    // Integer / char arm (R2.2): `low` alone = literal, `low..=high` = inclusive range; several
    // = an or-pattern. The checker folds both bounds into `constant`. No bindings.
    // L8 (D-C220): `low..high` is half-open (`exclusive`); `last()` is the inclusive last matched
    // value, so exhaustiveness, overlap and lowering see an inclusive interval. The AST keeps the
    // written bound (no fold into `high->constant`), so a re-check of a cloned instance is exact.
    using ValuePattern = MatchValuePattern;
    std::vector<ValuePattern> values;
    std::shared_ptr<MatchPattern> pattern;
    std::vector<std::shared_ptr<MatchPattern>> payload_patterns;
    std::vector<std::vector<size_t>> field_paths;
    struct FieldTest {
        struct Range {
            Wide low = 0;
            Wide high = 0;
        };
        std::vector<size_t> path;
        std::vector<Range> ranges;
        Type type;
        bool is_bool = false;
        bool bool_val = false;
        Span span;
        // A nested variant pattern: the enum at `path` holds variant `tag`.
        bool is_tag = false;
        size_t tag = 0;
    };
    // A path step `match_variant_step | v` followed by `i` = payload field `i` of variant `v`
    // of the enum reached so far (a variant sub-pattern inside a tuple / struct / payload).
    static constexpr size_t match_variant_step = size_t{1} << (sizeof(size_t) * 8 - 1);
    std::vector<FieldTest> field_tests;
    std::vector<std::pair<std::vector<size_t>, Type>> drop_paths;
    // L8 (D649): `pattern if cond =>`; evaluated after the bindings, never counts for
    // exhaustiveness; a false guard re-dispatches to the later arms. No moves (E0313).
    E guard;
    E expr;
    S body;
    // H5.4b: a gated arm (selection removes it when inactive); one naming a gated variant
    // repeats that variant's conditions (E0122, D-H5.11).
    std::vector<TargetPredicate> target_conditions = {};
};
struct Parameter {
    std::string name;
    Type type;
    Span span;
    bool mutable_binding;
    int symbol = -1;
    // H2.1b: the body takes `&raw` of this parameter (any projection), so an Indirect one may
    // escape: lowering drops `captures(none)` (raw-memory.md Attribute audit, catalogue A23).
    bool raw_address = false;
    // R5.8a (variadics.md D615): `params name: Slice<T>`, the last parameter; a call packs its
    // trailing arguments into a caller temp array viewed as the Slice.
    bool params = false;
};
struct ReceiverViewEntry {
    std::vector<std::string> field_names;
    std::vector<size_t> field_indices;
    bool exclusive = false;
    Span span;
};
struct ReceiverView {
    bool active = false;
    std::vector<ReceiverViewEntry> entries;
};
struct ReplacementCall {
    std::string callee;
    size_t callee_parameter, parameter;
    Span span;
    bool operator==(const ReplacementCall& other) const {
        return callee == other.callee && callee_parameter == other.callee_parameter &&
               parameter == other.parameter;
    }
    bool operator<(const ReplacementCall& other) const {
        if (callee != other.callee) {
            return callee < other.callee;
        }
        return callee_parameter != other.callee_parameter
                   ? callee_parameter < other.callee_parameter
                   : parameter < other.parameter;
    }
};
struct Function {
    std::string name;
    std::string link_name;
    // R6a.8: an `extern` / `export C fn`'s directives (`@link::name`).
    std::vector<BuiltinAnnotation> annotations;
    // UA.1: user annotations attached to this function declaration.
    std::vector<UserAnnotation> user_annotations;
    std::string inline_hint;
    std::string destructor_target;
    std::string borrow_from;
    // R4b b7: `from p.a.b` field names, resolved to field indices in borrow_field.
    std::vector<std::string> borrow_from_fields;
    std::vector<size_t> borrow_field;
    // DF.3b slice 8 (D770): a bound `Self.X` (X `ref`) requirement result lies in the loans the
    // `&Self` receiver's referent holds (impls are `from self.field`), like an empty field path.
    bool borrow_carried = false;
    // H9.1a (spec 14, native-interop.md D-C65): `extern C fn f(a: A, ...)`, a C variadic
    // import; calls pass extra arguments checked by the promotion table (E0870).
    bool c_variadic = false;
    // H6.1: the calling convention of an `extern` / `export` / body-form fn (`c_abi` below);
    // here, not next to `c_abi`, so it fills padding (clang-analyzer Padding).
    Abi abi = Abi::C;
    // R4d d1: the slot of a `&I` call (see dyn_interface); here so it fills padding.
    int dyn_slot = -1;
    std::optional<size_t> borrow_source;
    // R4-14 (D949): `from a, b, ..` names after the first (borrow_from) and their parameter
    // indices; the result carries the union of every listed input's loans.
    std::vector<std::string> borrow_from_more;
    std::shared_ptr<const std::vector<size_t>> borrow_sources_more;
    // GE.2 (D-C118): optional field-scoped receiver view written on `self` (`self: &mut T.{...}`).
    // Entries are canonicalized AST tokens `"mut:a.b"` or `"&:a.b"`; `exported_receiver_view` holds
    // the validated field paths seen by cross-module callers, and `inferred_receiver_view` holds
    // the body-inferred view seen by same-module callers.
    Span receiver_view_span;
    std::vector<std::string> receiver_view_entries;
    ReceiverView exported_receiver_view;
    ReceiverView inferred_receiver_view;
    Span span;
    bool public_symbol = false;
    bool receiver = false;
    // DF.4a (D-DF2): a by-value `self` method of a `linear struct` in its defining module: its
    // success exits end `self` normally (destructor, then fields) instead of requiring a move.
    bool linear_consumer = false;
    // R5.6a (D838, spec 6 audited APIs): `Arena.create` / `try_create` of the shipped
    // std::memory::arena only (sealed by path, no user annotation): `&self -> &mut T`, each result
    // a fresh place.
    bool fresh_loan = false;
    // R4-5 slice 3c (D1034): the shipped `ArenaList.get` (sealed by path): its `&T? from self`
    // result also carries every loan the list holds (the elements' borrows).
    bool carried_view = false;
    // H9.2 (spec 14): the shipped std::dylib `Library.symbol<F>` (sealed by path): F must be an
    // `extern C fn` pointer type or a raw pointer at each call (E0872).
    bool foreign_symbol = false;
    // H9.2b (D-C69): `Library.load_table<T>` / `dylib::resolve_table<T>` (sealed by path): T
    // must be a `reflect c struct` of pub C code / raw pointers at each call, also per generic
    // instance (E0872 names the bad field).
    bool foreign_table = false;
    // L-7 slice 1: std::reflect `info<T>` / `fields<T>` (sealed by path): T must be a
    // `reflect struct` at each call (E0102).
    bool reflect_query = false;
    // SA.12 (D-C314, replaces D775's sealed `replace`): from the signature, every `d: &mut T`
    // parameter (`T` ref) with parameters that can deliver a `T`; each call stores their loans
    // into `*d` (a caller local takes them, else the same-loan store, D758). `store_result`: a
    // result typed `T` declared `from d` holds the loans `*d` held (the old value) and the ones
    // the call stores (it may return the new value).
    StorePlan store_into;
    bool store_result = false;
    // R8.3 (sealed by path, std::thread): `Scope.start` (scoped_spawn), `thread::scope`
    // (scope_entry); scope_body marks the closure literal given to `thread::scope`, the one
    // function whose inputs a scoped start may borrow (S1).
    bool scoped_spawn = false;
    bool scope_entry = false;
    bool scope_body = false;
    // `unsafe fn` (D556): every call needs an `unsafe` block; the body is not one (spec 15).
    bool unsafe_function = false;
    // L-7 slice 3: `const fn`; const_ready once its checked body passed the v1 subset
    // (const_eval::refused_construct), so constant contexts may run it.
    bool const_fn = false;
    bool const_ready = false;
    bool package_only = false; // D1106: declared `pub(pkg)` (public_symbol is set too)
    // H7.4 (spec 15 SIMD rule 7): `@codegen::target_feature(..)` names, as written (checked
    // E0802 by the checker); a call outside a context enabling them is E0851.
    std::vector<std::string> target_features = {};
    // H7.4 slice 2: a closure literal's body may call what its literal's context enables (the
    // enclosing fn's features + has_feature guards): its value exists only once that context
    // ran on this CPU. Set when the literal checks (closures check after their enclosing fn).
    std::vector<std::string> inherited_target_features = {};
    // R6a.1 (spec 14): `extern C fn` (no body, unsafe to call) / `export C fn`: unmangled
    // symbol, C calling convention (lowering/c_abi.cpp), C ABI elements only (E0609).
    // H6.1: Local = the body form `extern <abi> fn f(..) {..}`: a Crux fn (mangled, internal,
    // safe to call) whose own signature uses the foreign convention (`abi`), so its address is
    // an `extern <abi> fn(..)` pointer C code can call.
    enum class CAbi : uint8_t { None, Extern, Export, Local } c_abi = CAbi::None;
    // H2.1d (spec 7 "`never` result"): written `: never`; `result` is then `void` (lowering
    // and ABI see a void fn), calls end reachability, the body must not reach its end (E0815).
    bool never_result = false;
    // R4c c4 (D116): a monomorphized clone of a generic fn (codegen::partition owns it).
    bool instance = false;
    // R9 step 3: `async fn`: a call returns an operation (Structure::async_fn), `await` inside.
    bool async_function = false;
    // R9 step 8 (D652): `gen fn f(): T`: also `async_function` (same frame transform), but a
    // call returns an iterator (`next(): T?`, std::iter::Iterator) and the body `yield`s.
    bool generator = false;
    std::vector<GenericParam> generics; // R4c c1: parsed only, E0901 in the checker
    // R5c.1 (D-R5c.11): a bounded member `fn Owner<T: B>.m` re-spells the owner's params (all,
    // in order, same names) to add bounds; adopt_owner_generics merges them (else E0419).
    // RF2.d.3 (D1071): a bare re-spell `fn Owner<T>.m` (no bounds at all) lands here too, to
    // narrow a `linear` param; its errors are reject_explicit_owner_args's (E0419).
    std::vector<GenericParam> owner_bounds;
    Span owner_bounds_span;
    // R4c c5 slice 3 (D476): a method of a generic struct `fn Pair.m(..)` takes the template's
    // parameters as its first `owner_generics` generics (copied in at declare).
    size_t owner_generics = 0;
    OptionalType method_type;
    // IS1 A3 / A5: a method meeting a statement `T impl I;` (index in
    // Module::statement_records; desugar_statements).
    std::optional<size_t> conformance_statement;
    // IS1 A6 (spec 11): further statements of the same target whose interface also requires
    // this name; one `fn T.m` meets every same-named requirement, like the list form.
    std::vector<size_t> also_implements;
    // IS1 A1 (spec 20 `receiver`): `fn q::Sq.m` keeps the module-qualified receiver path
    // (`q.Sq`); `fn Vec3.Mul<f32>.mul` keeps the interface qualifier. Plain `fn T.m` sets
    // neither. A3: `fn q::Sq.m` meets a statement's requirement (else E0003, D707); the
    // qualifier stays E0901 until A6.
    OptionalType receiver_path;
    OptionalType conformance_qualifier;
    // IS1 A6 slice 2: a bound method (`x.m()` on `T: I`) names its bound interface, so an
    // instance dispatches through Program::conformance_methods (qualified members too).
    const Interface* bound_interface = nullptr;
    // R4d d1: the checker's synthetic callee of a `&I` call (Expr::dyn_interface / dyn_slot).
    const Interface* dyn_interface = nullptr;
    // R9 step 4 (docs/architecture/async.md 2.1): an `async fn`'s operation type (the frame
    // struct a call returns) and its synthesized `poll` method (Program::async_polls); on that
    // poll fn, `async_body` = the async fn whose body it lowers as a state machine.
    Structure* async_op = nullptr;
    Function* async_poll = nullptr;
    const Function* async_body = nullptr;
    // c7 slice 5 (D737): that bound's written interface args (`T: ops::Mul<f32>`), else null.
    std::shared_ptr<const std::vector<Type>> bound_arguments;
    Type result;
    std::vector<Parameter> parameters;
    std::vector<bool> replaces_parameters;
    std::vector<Span> replacement_spans;
    std::vector<ReplacementCall> replacement_calls;
    S body;
    // P2 b4 slice 2 (lazy bodies): `lazy_body` non-empty = the lexer skipped this `{..}` body
    // (its module summary named it) and `body` is an empty block over the same bytes until
    // parse_lazy_body() parses it. `body_portable` = the body parses alone exactly as in the
    // file parse (a free, non-generic fn whose body left no parser or module state behind), so
    // a summary may record its span.
    Span lazy_body = {};
    bool body_portable = false;
    // P2 a4b: a module summary this build took skips checking this body (summary.hpp); it is
    // never checked or borrow-checked, so lowering must not copy it into another CGU.
    bool summary_skipped = false;
    std::vector<TargetPredicate> target_conditions = {};
    // The declaration failed to check (editor-tooling-r3.md D201): a use of it aborts the using
    // declaration silently, so one error never cascades.
    bool poisoned = false;
    // R5c.1 (D-R5c.10): `fn Slice.m` / `fn u32.m` in a shipped std unit, a sealed method on a
    // built-in type (method_type = the receiver with references stripped).
    bool sealed_builtin = false;
    // SA.6 slice 3 (D-C296): `@runtime::builtin fn f(..);` in shipped std: no body, the
    // compiler provides the semantics (std::memory intrinsics); calls bind by this flag.
    bool builtin = false;
    // UA.4 (L7 / D648): generic `$default$I.m` body template synthesized from an interface method
    // with `{ .. }`, and per-conformance `default_needs_record` when `Self` hits `meta::Record`.
    bool default_body_template = false;
    bool default_needs_record = false;
    bool default_needs_enum = false;
    bool has_default_body = false;
    Function* default_template = nullptr;
    // Parser recovery (R3b.2, D227). placeholder: the signature failed to parse; the name is
    // kept (poisoned) so uses abort silently instead of reporting an unknown name. partial_body:
    // the body needed a resync; the signature checks and stays callable, the body is not checked.
    bool placeholder = false;
    bool partial_body = false;
    // R4b b2 (spec 4): written `=> expr;`; `body` is the desugared `{ return expr; }` (or
    // `{ expr; }` for a plain void result). Tooling only: semantics read `body`.
    bool expression_body = false;
    // R4d d2: a lifted closure literal (`$closure<N>`); `closure_outer` = the enclosing params /
    // locals it may capture.
    bool closure = false;
    std::vector<std::string> closure_outer;
    // R4d d4 (D751): the `[move x]` capture list, in source order.
    std::vector<std::string> closure_moves;
    // R4d d3 (D746): the outer names the body uses (computed once, before the body is
    // rewritten); `mutated` = assigned / `&mut`-borrowed / a method receiver of a `var`.
    // A capturing closure gets a hidden first param `$env: &Env` (Fn) or `&mut Env` (FnMut),
    // and each captured `x` in its body reads `*$env.x`.
    struct Capture {
        std::string name;
        bool assigned = false, receiver = false, called = false;
        bool by_copy = false;         // d3 slice 3 (D748): a shared borrow held as-is (`$env.x`)
        bool written_through = false; // d3 slice 4: `*x = v` (x itself is not assigned)
        // d3 slice 4 (D749): a `&mut T` capture reborrowed into the env: 1 = `&*x`, 2 = `&mut *x`.
        uint8_t reborrow = 0;
        // d4 (D751): `[move x]`: the env owns the value (field type T, initializer `move x`);
        // `consumed` = the body moves it out (`move x`), so the closure is FnOnce.
        bool moved = false, consumed = false;
        std::vector<std::string> methods; // `x.m(..)` direct method names (receiver decides)
        // H4.6: `g(.., x, ..)` bare argument slots (callee name, index): a `&mut` parameter
        // there makes a `&mut T` capture reborrow exclusively.
        std::vector<std::pair<std::string, size_t>> passed;
    };
    std::vector<Capture> closure_captures;
    bool closure_scanned = false, closure_rewritten = false;
    bool receiver_view_written = false;
    // D110 partial moves: local symbol -> field paths (field indices from the local) that some
    // `move local.f..` in the body moves out, for fields that need cleanup. Recorded by the
    // checker for every such move, reachable or not; lowering gives each a drop flag. Sorted,
    // unique (a vector: a std::map member would make Function's moves throwing).
    std::vector<std::pair<int, std::vector<size_t>>> partial_moves;
    Span doc = {}; // `///` block directly above (doc::attach_doc_comments); empty = none
    // L3 (D637): a `test "name" [panics Pxxxx] { }` declaration: a void fn of no parameters
    // named `$test<n>` (no user can name it), checked in every build, lowered only by
    // `cruxc --test` (LoweringOptions::test). `test_panics` = the expected panic code (D640).
    bool test = false;
    bool test_serial = false;
    bool bench = false;
    bool panic_hook = false;
    std::string test_name, test_panics;
    std::vector<std::string> test_tags;
};
struct Constant {
    std::string name, link_name;
    Type type;
    E expr;
    Span span;
    bool public_symbol;
    int symbol = -1;
    std::vector<TargetPredicate> target_conditions = {};
    bool poisoned = false;    // failed to check; uses abort silently (D201)
    bool placeholder = false; // failed to parse; kept by name, poisoned (R3b.2, D227)
    bool late = false;        // D671 layout-query const: checked after signatures (D690)
    Span doc = {};            // `///` block directly above (doc::attach_doc_comments); empty = none
};
// RF1.c (D1029): a static view constant's literal (`const B: Slice<u8> = @build::embed(..)`,
// `const N: StringView = "x"`): each use of the constant is this literal; else nullptr.
inline const Expr* static_view_literal(const Constant& c) {
    const Expr& x = *c.expr;
    const bool view = x.literal == Expr::Literal::Bytes || x.literal == Expr::Literal::Text ||
                      x.literal == Expr::Literal::CText || x.literal == Expr::Literal::WText ||
                      x.literal == Expr::Literal::DirEntries;
    return x.kind == Expr::Integer && view ? &x : nullptr;
}
// PF1.c (P-007): a composite constant (`const ZERO: f32[4] = [0.0; 4]`, a struct literal of
// constants): no global; each use is a copy of its checked literal tree. RF2.d.2 (F-041): a
// `null` of an optional type (`target: Key? = null`) is one too.
inline bool composite_constant(const Constant& c) {
    const Expr& x = *c.expr;
    return !x.constant && !x.floating_constant &&
           (x.kind == Expr::ArrayLiteral || x.kind == Expr::ArrayRepeat ||
            x.kind == Expr::Initializer || x.kind == Expr::Variant ||
            ((x.kind == Expr::Null || x.kind == Expr::Present) && c.type.form == Type::Optional));
}
struct Import {
    std::string path, alias;
    Span span;
    std::vector<TargetPredicate> target_conditions = {};
    bool public_symbol = false; // R5.3d `pub import a::X;`: re-exports X (same identity)
};
struct Field {
    std::string name;
    Type type;
    Span span;
    bool public_symbol = false;
    // D1106: `pub(pkg)` (public_symbol is set too): other packages see the field as private.
    bool package_only = false;
    Span doc = {}; // `///` block directly above (doc::attach_doc_comments); empty = none
    std::vector<BuiltinAnnotation> annotations = {};
    std::vector<UserAnnotation> user_annotations = {};
    // RF1.a (spec section 9 field defaults): `name: T = const_expr;` -- the parser adds the
    // hidden module constant `default_constant_name(struct, field)` holding the value.
    bool has_default = false;
};
struct Expr;
// RF1.j (F-016, D1028): the root pointer place of a checked pointer-method chain
// (`p.cast<u8>()`, `p.add(n).cast<u8>()`): a local / parameter or a field path of one (no
// index), else nullptr. An unanchored raw view of the chain borrows that place.
const Expr* raw_view_pointer_root(const Expr& pointer);
// RF1.a: the hidden constant of a field default (`$` keeps it out of user namespaces).
inline std::string default_constant_name(const std::string& structure, const std::string& field) {
    return "$default$" + structure + '$' + field;
}
struct Module;
struct Structure {
    Function* destructor = nullptr;
    // R4c c5 slice 5: an instance of a generic struct keeps its destructor on the template.
    bool has_destructor() const {
        return destructor || (instance_of && instance_of->destructor);
    }
    // R4c c2 slice 2: methods from `impl I for T` in I's module (not T's), by method name, with
    // the module that defines them (for visibility). The checker's signature pass fills it.
    // Allocated on first use: a map member would make Structure's moves throwing.
    std::unique_ptr<std::map<std::string, std::pair<Function*, const Module*>>> interface_methods;
    // R4c c5 (D471): a generic template's unit and its fields as written (instances re-resolve
    // them with the arguments bound); an instance's template and its concrete arguments.
    Unit* generic_unit = nullptr;
    const Structure* instance_of = nullptr;
    size_t instance_depth = 0; // D481: instance nesting through args (`Holder<Holder<u8>>` = 2)
    // R4d d3 (D746): the anonymous ref struct of a capturing closure literal (fields = the
    // captures as `&T` / `&mut T`); calling a value of it calls `closure` with `&v` / `&mut v`.
    Function* closure = nullptr;
    // R9 step 3 (docs/architecture/async.md 2.1): the anonymous operation type a call of this
    // `async fn` returns (no fields until the async transform lays out its frame).
    const Function* async_fn = nullptr;
    // R9 step 4 (async_transform.cpp): the frame's slots: field 0 is the `$state` word; each
    // local symbol of the body (parameters, bindings, temporaries, awaited children) has a value
    // field and, when it needs cleanup, a drop-flag field (`flag`; SIZE_MAX = none). The drop
    // glue drops exactly the flagged-live fields, so dropping in any state cancels (R9-3).
    struct AsyncSlot {
        int symbol = -1;
        size_t value = 0, flag = SIZE_MAX;
    };
    std::vector<AsyncSlot> async_slots = {};
    // The number of suspension points (await states) of the body; `$state` = 0 before the first
    // poll, k at await k, async_done after completion.
    size_t async_states = 0;
    static constexpr uint32_t async_done = 0xFFFFFFFFu;
    Span span;
    Span doc = {}; // `///` block directly above (doc::attach_doc_comments); empty = none
    std::vector<Field> fields;
    std::vector<GenericParam> generics; // R4c c5: type params (Type::Parameter fields)
    std::vector<Type> written_fields = {};
    std::vector<Type> instance_args = {};
    std::vector<TargetPredicate> target_conditions = {};
    std::vector<BuiltinAnnotation> annotations = {};
    std::vector<UserAnnotation> user_annotations = {};
    // UA.1: bitmask of valid targets declared by `@meta::annotation(...)` (0 = not an annotation).
    // Bits: 0=struct, 1=enum, 2=field, 3=variant, 4=fn.
    uint8_t meta_annotation_targets = 0;
    struct CEnumMember {
        std::string name, value; // value = the integer literal as written (sign included)
        Span span;
    };
    std::vector<CEnumMember> c_enum_members = {};
    std::vector<std::string> linear_consumers = {}; // DF.4a: `T.m` names E0208 suggests (D-DF2)
    std::string name, module_name;
    Type type;
    bool public_symbol = false;
    // Made while a check phase visited units[0] (Program::checking_unit), for a use in it, or
    // outside any phase: forget_root_checking drops root-only instances (when !non_root_used).
    bool root_made = false;
    bool non_root_used = false;
    bool poisoned = false;    // failed to check; uses abort silently (D201)
    bool placeholder = false; // failed to parse; kept by name, poisoned (R3b.2, D227)
    // H3.1b2 (D-C57): `c struct`: target C layout (natural C = native order + natural
    // alignment until packed / bits land), C-compatible fields only, no destructor (E0609).
    bool c_layout = false;
    // L-7 slice 1 (spec 13): `reflect struct`; std::reflect::info / fields name it (D1052).
    bool reflect = false;
    // H3.1b3 (D701): `c union` (c_layout too): every member at offset 0, size = max rounded to
    // max align, member access unsafe (E0612), an initializer names exactly one member.
    bool c_union = false;
    // R4b b6 (D113, spec 6): `ref struct`: borrowed fields allowed, storage limited (E0207).
    bool ref_struct = false;
    // L2.1 (D633): anonymous structural tuple record (`(A, B, ...)`, fields `"0"`, `"1"`, ...).
    bool tuple = false;
    // DF.4a (spec 9 Linear): `linear struct`: every value must be consumed (E0208).
    bool linear = false;
    bool closure_mutable = false;
    // R4d d4 (D751): the body moves an owned capture out: FnOnce, the closure fn takes the env
    // by value and a call consumes the closure.
    bool closure_once = false;
    // H3.1c (spec section 5, D-C63): `distinct D: T;` = a nominal record of one hidden field
    // `repr: T` that lowers to T itself (size / align / call ABI = T, never a wrapper).
    // Built via `D.from_repr(t)`, read via `d.repr()`; `==` / `!=` from T, nothing else.
    bool distinct = false;
    // R6a.7 slice 3 (spec 14 C enums): `c enum E[: T] { a = 1, .. }` = a distinct E: T (T =
    // c_int unless spelled, D-C240) that is open: `E.from_raw(t)` / `e.raw()` (from_repr / repr
    // too), `E.a` constants, `== != & | ^` within E, a match needs `_` (E0604).
    bool c_enum = false;
    // R6a.7 slice 3 (spec 14 incomplete types): `c opaque N;` = no size, fields or value; only
    // `N*` / `const N*` (E0607 elsewhere).
    bool c_opaque = false;
    // H4.1 (spec 12 rule 7, memory-model.md E): `impl unsafe Share` / `impl unsafe Transfer` in
    // the declaration's list: every instance has the marker whatever its fields hold.
    bool unsafe_share = false, unsafe_transfer = false, unsafe_reload_safe = false;
    // H4.1b (D-H4.2): the conditional statement `S<T: Transfer> impl unsafe Share;` grants the
    // marker to an instance whose argument i has the markers needs[i] names (MarkerNeed bits).
    // Empty with the flag set = every instance (the list form).
    std::vector<uint8_t> share_needs = {}, transfer_needs = {}, reload_safe_needs = {};
};
struct Variant {
    std::string name;
    Span span;
    std::vector<Field> fields;
    Span doc = {};      // `///` block directly above (doc::attach_doc_comments); empty = none
    bool wraps = false; // R4b b3: `name wraps E` (fields = {cause: E})
    // H5.4b (Rhift H5-2): a gated variant. An inactive one keeps its place (its discriminant,
    // D-H5.10) with no payload, and every use of it is an unresolved name (D-H5.11).
    std::vector<TargetPredicate> target_conditions = {};
    bool inactive = false;
    std::vector<UserAnnotation> user_annotations = {};
    std::shared_ptr<const Expr> discriminant = {};
    bool has_discriminant = false;
    Wide discriminant_value = 0;
};
struct Enumeration {
    std::string name, module_name;
    Type type;
    Span span;
    bool public_symbol = false;
    OptionalType repr_type = std::nullopt;
    Span repr_span = {};
    bool has_backing_int() const {
        return repr_type.has_value();
    }
    std::vector<Variant> variants;
    std::vector<UserAnnotation> user_annotations = {};
    std::vector<GenericParam> generics; // R4c c5: type params (Type::Parameter payloads)
    // R4c c5 (D471): as Structure (written payload types per variant, in field order).
    Unit* generic_unit = nullptr;
    std::vector<std::vector<Type>> written_fields = {};
    const Enumeration* instance_of = nullptr;
    std::vector<Type> instance_args = {};
    size_t instance_depth = 0; // D481: as Structure
    // Made while a check phase visited units[0] (Program::checking_unit), for a use in it, or
    // outside any phase: forget_root_checking drops root-only instances (when !non_root_used).
    bool root_made = false;
    bool non_root_used = false;
    // c5 slice 7 (D486): `drop fn Opt(self: &mut Self)`; instances keep it on the template.
    Function* destructor = nullptr;
    bool has_destructor() const {
        return destructor || (instance_of && instance_of->destructor);
    }
    std::vector<TargetPredicate> target_conditions = {};
    // R4-13 (D948, spec 6): `ref enum`: payloads may borrow, storage limited as a ref struct.
    bool ref_enum = false;
    // R4-13 (spec 9 Linear): `linear [ref] enum`: every value must be consumed (E0208).
    bool linear = false;
    bool poisoned = false;    // failed to check; uses abort silently (D201)
    bool placeholder = false; // failed to parse; kept by name, poisoned (R3b.2, D227)
    // Result shapes only (Program::result_shapes; editor-tooling-r3.md D242). `import_phase`:
    // the earliest check phase (Program::phase_*) in which a unit other than units[0] resolved
    // it; a root-created shape with one survives a root recheck, marked `reclaim` by
    // forget_root_checking until the new root resolves it. `root_seen`: the recheck's root
    // resolved it (its first resolution decides who a full check would create it with).
    int import_phase = 5; // Program::phase_never
    bool reclaim = false;
    bool root_seen = false;
    bool post_check_only = false; // Created post-check by partition()'s instance_result_shape
    Span doc = {}; // `///` block directly above (doc::attach_doc_comments); empty = none
    // H4.1: as Structure (`enum E impl unsafe Share { .. }`); H4.1b conditions too.
    bool unsafe_share = false, unsafe_transfer = false, unsafe_reload_safe = false;
    std::vector<uint8_t> share_needs = {}, transfer_needs = {}, reload_safe_needs = {};
};
// H4.1b: the markers a conditional override needs of one type argument.
enum MarkerNeed : uint8_t {
    marker_need_share = 1,
    marker_need_transfer = 2,
    marker_need_reload_safe = 4,
};
struct GlobalDeclaration {
    std::string name;
    Span span;
    OptionalType annotation;
    E initializer; // null for `extern C let / var` (R6a.7 slice 4)
    // R6a.7 slice 4 (spec 14 Foreign storage): `extern C let / var name: T;`, a C global the
    // program reads (and for `var` writes) in unsafe code; `type` = the resolved T, the symbol
    // = name. `dllimport` = `@link::dllimport` (Windows: through `__imp_name`, D-C241).
    Type type = {};
    // R6a.8: the C symbol (`@link::name("sym")`, else name); set by the checker.
    std::string link_name = {};
    std::vector<TargetPredicate> target_conditions = {};
    std::vector<BuiltinAnnotation> annotations = {};
    std::vector<UserAnnotation> user_annotations = {};
    // UA.1: bitmask of valid targets declared by `@meta::annotation(...)` (0 = not an annotation).
    // Bits: 0=struct, 1=enum, 2=field, 3=variant, 4=fn.
    uint8_t meta_annotation_targets = 0;
    Span doc = {}; // `///` block directly above (doc::attach_doc_comments); empty = none
    bool mutable_binding = false, public_symbol = false;
    bool c_extern = false, dllimport = false, poisoned = false;
    // H4.3 (spec 12 rule 8): `static NAME: T = init;`. The checker fills `image` (the
    // initializer's bytes, size_of<T> long; empty = all zero), `align` (T's alignment raised by
    // `@layout::align`) and `writable` (T holds an InteriorMut: .data / .bss, else .rodata).
    // R8.5: `per_thread` = `thread_local static` (one copy per thread, LLVM thread_local).
    bool is_static = false, writable = false, per_thread = false;
    std::uint64_t size = 0, align = 1;
    std::string image = {};
    size_t unit = 0; // the defining unit (program.units index), set by the checker
};
// R4c c2 (spec 11): `type Name;` in an interface (no type) / `type Name = T;` in an impl.
struct AssociatedType {
    std::string name;
    OptionalType type;
    Span span;
    OptionalType resolved = {}; // checker: an impl's `type Name = X;` target (D475)
    bool ref = false;           // DF.3b (D124): `ref type Name;` (an impl may give a borrowed type)
    Span doc = {}; // `///` block directly above (doc::attach_doc_comments); empty = none
    size_t head = std::string::npos; // interface member: start of `[ref] type`; npos = unset
    // R4-2 (D1013): `type Name: B1 + B2;` = one parameter named Name holding the written
    // bounds (parser), resolved once in the interface's unit (checker, `bound_resolved`).
    mutable std::vector<GenericParam> bound = {};
    mutable bool bound_resolved = false;
};
// R4-11 (D1011): `const NAME: T;` in an interface; a conformance gives `const X.NAME: T = v;`.
struct AssociatedConst {
    std::string name;
    Type type;
    Span span;
    Span doc = {};
    size_t head = std::string::npos; // start of `const`
    OptionalType resolved = {};      // checker: `type` in the interface's unit
};
// `[pub] interface I { fn m(self: &Self, ..): R; type Item; }`: requirement signatures only
// (bodies are empty statements); `Self` / `Self.Name` stay unresolved, the impl check
// substitutes the implementing type.
struct Interface {
    std::string name, module_name;
    Span span;
    bool public_symbol = false;
    std::vector<GenericParam> generics; // E0901 until c3
    std::vector<Function> requirements;
    std::vector<AssociatedType> types;
    std::vector<AssociatedConst> constants = {}; // R4-11
    std::vector<TargetPredicate> target_conditions = {};
    bool poisoned = false;
    bool placeholder = false;
    // R5.7b (D840): `unsafe interface I` = implementing it is the unsafe act; every
    // conformance writes `impl unsafe I` (E0422 without), calls stay safe.
    bool unsafe_interface = false;
    Span doc = {};
};
// A module-level `static_assert(cond, "msg");` item: expr = the Call; span = annotations through
// `;`. `@target::..` conditions gate it like any item (c-static-assert-ed4: were dropped).
struct StaticAssertion {
    E expr;
    Span span;
    std::vector<TargetPredicate> target_conditions = {};
};
// IS1 A3 / A5 (D715, D724): the checker's record of one statement `T impl I;`
// (desugar_statements makes it once per parse; ConformanceDecl::statement_record). The
// module's `fn T.m` methods are ordinary functions in Module::functions
// (Function::conformance_statement = index here), so method lookup finds them like inherent
// ones; `types` = its `type T.Name = X;` definitions (checked in check_statements).
struct StatementRecord {
    Type interface_type, target;
    Span span, interface_span, target_span;
    std::vector<AssociatedType> types;
    std::vector<TargetPredicate> target_conditions = {};
    // D-C294: foreign generic / `Option` conditional conformance head parameters.
    std::vector<GenericParam> statement_generics = {};
    OptionalType resolved_target; // set by the checker's signature pass
    bool poisoned = false;
    bool unsafe_marker = false; // the statement's `impl unsafe I` (R5.7b, D840)
};
// IS1 A1 (spec 11 / 20 `conf_list`, `conformance_stmt`): one `impl [unsafe] I<..>` item of a
// struct / enum head (`struct T impl I, J { .. }`) or of a module-scope statement
// (`u32 impl Hash;`, statement = true). A2 checks list items (check_conformances); A3 checks
// a statement through a StatementRecord (desugar_statements, D700 placement).
struct ConformanceDecl {
    Type interface_type, target;
    Span span, interface_span, target_span;
    bool unsafe_marker = false;
    bool statement = false;
    std::vector<TargetPredicate> target_conditions = {};
    // H4.1b (D-H4.2): a bounded statement head `Mutex<T: Transfer> impl ..;` (target = `Mutex`).
    std::vector<GenericParam> statement_generics = {};
    Span doc = {}; // a statement's `///` block (the marker invariant; doc::attach_doc_comments)
    OptionalType resolved_target = {}; // checker (A2)
    // IS1 A3: a statement's Module::statement_records index (checker, once per parse).
    std::optional<size_t> statement_record = {};
    // A list item's declaration: index in Module::structures (Module::enumerations when
    // owner_enumeration); its generics (`struct Wrap<T> impl Tag<T>`) are in scope in the
    // interface arguments. Unset for statements. Invariant: the index stays valid because a
    // module's declaration vectors are append-only after parse (check_conformances asserts
    // the indexed declaration's name equals target.name).
    std::optional<size_t> owner = {};
    bool owner_enumeration = false;
    bool poisoned = false;
};
// IS1 A1 (spec 20 `assoc_def`): `type T.Name = X;` / `type T.I<A>.Name = X;` at module scope.
// owner = the receiver path (`q.Sq` for `q::Sq`); interface = the qualifier when written.
struct AssociatedDefinition {
    Type owner;
    OptionalType interface;
    std::string name;
    Type type;
    Span span;
    std::vector<TargetPredicate> target_conditions = {};
    OptionalType resolved = {}; // checker (A2)
    // IS1 A3: copied into a statement's StatementRecord::types (checked there).
    bool statement = false;
    bool poisoned = false;
};
// `[pub] type Name = Target;`: a transparent name for Target, resolved on first use in the
// declaring unit and memoized; `active` detects cycles.
struct TypeAlias {
    std::string name;
    Type target;
    Span span;
    bool public_symbol = false;
    std::vector<TargetPredicate> target_conditions = {};
    std::vector<GenericParam> generics = {}; // R4c c1: parsed only, E0901 in the checker
    OptionalType resolved = {};
    bool active = false;
    // After resolution: 1 + deepest alias chain the target names; structural depth of `resolved`.
    size_t level = 0;
    size_t depth = 0;
    // Nested result positions of `resolved`, counted with multiplicity (saturating).
    size_t result_positions = 0;
    bool poisoned = false;    // failed to check; uses abort silently (D201)
    bool placeholder = false; // failed to parse; kept by name, poisoned (R3b.2, D227)
    Span doc = {};            // `///` block directly above (doc::attach_doc_comments); empty = none
};
struct Module {
    // Declared FIRST so reverse member destruction frees ASTs BEFORE releasing arenas.
    std::shared_ptr<AstArena> arena;
    std::vector<std::shared_ptr<AstArena>> retained_arenas;
    std::string name;
    std::vector<Function> functions;
    // UA.4: per-conformance forwarding methods synthesized for inherited interface default bodies
    // (heap-allocated so Function* never invalidates after creation).
    std::vector<std::unique_ptr<Function>> synthesized_methods;
    std::vector<Constant> constants;
    std::vector<TypeAlias> aliases;
    std::vector<Import> imports;
    std::vector<Structure> structures;
    std::vector<Enumeration> enumerations;
    std::vector<GlobalDeclaration> globals;
    std::vector<Interface> interfaces;
    // SO.2 D939: top-level names declared `pub(std)` (public to shipped std units only) -> the
    // written `pub(std)`. Other units naming one get E0111; only shipped std may declare one.
    // Sorted by name (a vector keeps Module's move noexcept; std::map's is not on MSVC).
    std::vector<std::pair<std::string, Span>> std_only;
    // D1106: top-level names (and methods, `T.m`) declared `pub(pkg)`: public to the modules of
    // the defining package only (E0111 from any other package). Sorted like std_only.
    std::vector<std::pair<std::string, Span>> pkg_only;
    static bool listed(const std::vector<std::pair<std::string, Span>>& names,
                       std::string_view key) {
        auto at = std::lower_bound(names.begin(), names.end(), key,
                                   [](const auto& e, std::string_view n) { return e.first < n; });
        return at != names.end() && at->first == key;
    }
    static void list(std::vector<std::pair<std::string, Span>>& names, const std::string& key,
                     Span written) {
        auto at = std::lower_bound(names.begin(), names.end(), key,
                                   [](const auto& e, const std::string& n) { return e.first < n; });
        if (at == names.end() || at->first != key) {
            names.emplace(at, key, written);
        }
    }
    bool is_std_only(std::string_view key) const {
        return listed(std_only, key);
    }
    void add_std_only(const std::string& key, Span written) {
        list(std_only, key, written);
    }
    bool is_pkg_only(std::string_view key) const {
        return !pkg_only.empty() && listed(pkg_only, key);
    }
    std::vector<StatementRecord> statement_records;
    // IS1 A1: conformance list items + statements, and module-scope `type T.Name = X;`.
    std::vector<ConformanceDecl> conformances;
    std::vector<AssociatedDefinition> associated_definitions;
    // IS1 A8 (D727): `fn Holder<T>.I<A>.m` / `type Holder<T>.I<A>.Name` heads (owner args
    // skipped by the parser); the checker rejects each with E0419.
    struct ExplicitOwnerArgs {
        std::string owner;      // as written: `Holder`, `q::Holder`
        std::string suggestion; // the head without the args: `fn Holder.I<A>.m`
        Span span;              // the written `<..>`
        // RF2.d.3 (D1071): a bare re-spell `fn Owner<T, U>.m` (names only): accepted when the
        // owner declares a `linear` param, as a member narrowed to non-linear arguments.
        std::vector<std::string> respell;
    };
    std::vector<ExplicitOwnerArgs> explicit_owner_args;
    // H2.3a: module-level `static_assert(cond, "msg");` items, each a Call the checker folds.
    std::vector<StaticAssertion> static_asserts;
    // Name -> position in `constants` / `aliases`, filled by the checker's declare pass so
    // lookups stay logarithmic on large (untrusted) modules. Boxed: Module moves stay noexcept.
    std::unique_ptr<StringUnorderedMap<size_t>> constant_index, alias_index;
    Span doc = {}; // `///` block directly above (doc::attach_doc_comments); empty = none
    // L4: every `@build::embed` / `@build::embed_text` literal the parser made (embed_pending),
    // in source order; load_program reads each file into its node. `start` = the node's first
    // byte: parser recovery drops the sites of the nodes it discards, and the loader skips (never
    // touches) a site inside an inactive `@target` span, whose declaration select_target freed.
    struct EmbedSite {
        Expr* node;
        size_t start;
    };
    std::vector<EmbedSite> embeds = {};
    // H5.4: block statements (`@target::os("windows") { .. }`) and H5.4b match arms under
    // conditions, inner sites before the ones holding them; select_target empties inactive
    // blocks and drops inactive arms (an arm's conditions live on the arm).
    struct ConditionBlock {
        std::vector<TargetPredicate> conditions;
        Stmt* block = nullptr;
        Expr* match = nullptr;
        MatchArm* arm = nullptr;
        // Source start of the block / arm: parser recovery drops the sites of nodes it frees.
        size_t start = 0;
    };
    std::vector<ConditionBlock> condition_blocks = {};
    // H5.3a slice 2 (D-H5.8): set by select_target: the sorted distinct build evaluations this
    // module's selection read (`feature:x=1`, `profile:bench=0`); hashed into its CGU key, so a
    // feature toggle rebuilds only the units it gates. Target predicates are keyed by target.
    std::vector<std::string> condition_inputs = {};
    // RF1.b (D1030): `@target::..` conditions before `module` gate the whole module; false ->
    // select_target empties it (`inactive`: no declarations, no imports opened).
    std::vector<TargetPredicate> target_conditions = {};
    bool inactive = false;
};
struct Unit {
    Source* source;
    std::unique_ptr<Source> storage;
    Module module;
    std::map<std::string, size_t> imports;
    std::map<std::string, size_t> import_paths;
    // D1105 (W0922): imported modules a method resolved through without the source naming
    // them (an impl / conformance statement found via a module import, D569). Written by the
    // unit's own checker only; the unused-import lint reads it after the check.
    std::vector<const Module*> implicit_import_uses;
    struct ImportedSymbol {
        enum Kind { Structure, Enumeration, Function, Constant, Alias, Interface, Static } kind;
        size_t unit; // the defining unit, also through `pub import` re-exports (R5.3d)
        std::string name;
        Span declaration_span, import_span;
        bool reexported = false; // bound by `pub import`: importers of this unit may name it
    };
    std::map<std::string, ImportedSymbol> imported_symbols;
    std::map<std::string, ImportedSymbol> symbol_paths;
    // Aliases of compiler-known std types imported before `std` ships as source
    // (`import std::string::StringView;`, R2 step 3): alias -> internal type name.
    std::map<std::string, std::string> builtin_types;
    std::string package_id;
    // Loaded from the shipped stdlib/ (D554): only these units reach std-internal primitives
    // such as the unchecked StringView retype (D556).
    bool shipped_std = false;
    // Phase 8A: true when this `shipped_std` unit was hydrated from a verified binary
    // `std.cxmod` snapshot (already target-selected, checked, and borrow-checked).
    bool snapshot_hydrated = false;
    std::vector<Span> inactive_spans;
    // The path runtime panics print: relative to the unit's module root, `/` separators
    // (load_program fills it; empty -> lowering uses source->path).
    std::string runtime_path;
    // Editor loads only (a SourceProvider given): the disk file's (size, write time), equal
    // just before and just after the loader read it, so a write during the read cannot hide
    // behind a later stamp (D241 root recheck base). Unset for open documents, the CLI, or
    // when the two stamps differ.
    struct DiskStamp {
        uintmax_t size = 0;
        std::filesystem::file_time_type time{};
    };
    std::optional<DiskStamp> disk_stamp;
    // Phase 4A: FileStatMeta captured when this unit's bytes were read (for mid-build edit
    // detection before storing into WarmProgramCache).
    std::optional<FileStatMeta> read_stat;
    // L4 (D642): the files this unit's `@build::embed` literals read (canonical path, bytes), in
    // source order. Their bytes join the unit's CGU key and the no-op input manifest.
    struct EmbeddedFile {
        std::string path, bytes;
    };
    std::vector<EmbeddedFile> embedded;
};
// D1106: `pub(pkg)` scope. The shipped std is one package of its own, apart from the package
// being built (single-file builds give both an empty id).
inline bool same_package(const Unit& a, const Unit& b) {
    return a.shipped_std == b.shipped_std && a.package_id == b.package_id;
}
struct CompilerPackage {
    std::filesystem::path root, source_root, entry;
    // name/version: optional plan fields; label: the runtime panic path prefix (source_plan.cpp).
    std::string name, version, label;
    std::map<std::string, std::string> dependencies;
    // H5.3a slice 2 (plan schema 2): sorted enabled / declared feature names of this package.
    std::vector<std::string> features, declared_features;
    // Tree moves allocate under the Windows debug STL. Keep these small input records copyable.
    CompilerPackage() = default;
    CompilerPackage(const CompilerPackage&) = default;
    CompilerPackage& operator=(const CompilerPackage&) = default;
};
struct SourcePlan {
    std::string entry_package, identity;
    // H5.3a slice 2: the active profile chain (`bench`, `release`); empty = by --release.
    std::vector<std::string> profiles;
    std::map<std::string, CompilerPackage> packages;
    SourcePlan() = default;
    SourcePlan(const SourcePlan&) = delete;
    SourcePlan& operator=(const SourcePlan&) = delete;
};
// Reads and resolves the plan at `path`; with `text`, parses those bytes as that file's (crux's
// in-process no-op check, D70: the plan it would write, before writing it).
std::unique_ptr<SourcePlan> read_source_plan(Source& diagnostics, const std::filesystem::path& path,
                                             const std::string* text = nullptr);
// Clears a name / version outside the label form and sets each package's runtime path label:
// the name, `name@version` when names repeat, else the identity (read_source_plan, the editor).
void assign_package_labels(SourcePlan& plan);
// Project builds prefix module and type names with a package identity (`p_<hash>.lib.Point`).
// Users never read identities (D237). PackageSpellings say what each identity of one plan reads
// as - nothing for the entry package (`main.Point`, as in a single-file build), its label for a
// dependency (`dep::lib.Point`). A label that is the identity itself becomes `name@version#n` /
// `package#n`. Which package is the entry differs per plan (the editor makes the open file's
// package the entry), so spellings belong to a plan, never to the process.
struct PackageSpelling {
    std::string label;
    bool entry = false;
};
using PackageSpellings = std::map<std::string, PackageSpelling, std::less<>>;
std::shared_ptr<const PackageSpellings> package_spellings(const SourcePlan& plan);
// Process default for the CLI, which holds one plan; thread-safe. Used only while no scope below
// is bound on the calling thread.
void register_package_names(const SourcePlan& plan);
void clear_package_names();
// Binds `spellings` for user_text / display_name on this thread until destroyed (the editor binds
// the analysis's own plan around an analysis, a request and a publish).
class PackageSpellingScope {
  public:
    explicit PackageSpellingScope(std::shared_ptr<const PackageSpellings> spellings);
    ~PackageSpellingScope();
    PackageSpellingScope(const PackageSpellingScope&) = delete;
    PackageSpellingScope& operator=(const PackageSpellingScope&) = delete;

  private:
    std::shared_ptr<const PackageSpellings> previous;
};
// Switches the binding inside a scope (a request that re-analyzes its document).
void set_package_spellings(std::shared_ptr<const PackageSpellings> spellings);
// The spellings display_name reads on this thread (bound, else the process default; null = none):
// the Crux checker's facts carry them (frontend_cx/check.cpp, facts format 6).
std::shared_ptr<const PackageSpellings> current_package_spellings();
// `text` with every registered identity spelled for users: `<id>.` -> `` (entry) or `label::`,
// a bare identity -> its label. Diagnostics pass through it on the way out (CLI text + JSON, LSP).
std::string user_text(std::string_view text);
// Internal dotted name -> user spelling with `::` (hover, completion, signatures, symbols).
std::string display_name(std::string_view internal);
struct StorageLayout {
    uint64_t size = 0, align = 1;
};
// Limit on the storage of every value: locals, parameters, results, fields, optionals and array
// elements. Derived from a real resource: values live in stack frames, and programs run on an
// 8 MiB main stack (the Linux/macOS default; Windows links /STACK:8388608). One eighth leaves
// room for the copies by-value passing makes and for the caller frames below. Heap storage
// (owners, slices) is not bounded by it.
constexpr uint64_t storage_limit = uint64_t{1} << 20;
// Trait-dependent facts of one distinct type (checker.cpp type_facts), memoized per name
// identity; `name` keeps that identity alive.
struct TypeFacts {
    TypeName name;
    std::optional<StorageLayout> layout;
    bool contains_result = false, cleanup = false, copyable = true;
    // Type::contains_linear, memoized (read only when `parameter_free`: no type parameter or
    // parametric instance inside, so the fact is the same in every body).
    bool contains_linear = false, parameter_free = true;
    bool storage_valid = false;            // passed validate_array_storage
    std::optional<size_t> nominal_results; // nominal_result_positions
};
// A storage check on a resolved type that waits for the layouts of the instances being made
// (Program::deferred_storage).
struct DeferredStorageCheck {
    Type type;
    Span span;
    Unit* unit;
    bool allow_uninit = false;
};
struct ResolutionIndex;
struct BodySummaries;
struct CheckIndex;
struct StdSnapshot;
struct StdSnapshotHydration;

// Phase 4A / Phase 8A: non-root / hydrated stdlib units' deferred body checks (`const for`,
// generic call edges, deferred `static_assert`s), shared between `checker.cpp` and `std_snapshot`.
struct ProgramConstForReq {
    const Function* fn = nullptr;
    Type target;
    GenericParam bound;
    Span loop_span;
    std::string site_module;
    bool is_enum = false;
};
struct ProgramStaticAssertReq {
    const Function* fn = nullptr;
    const Expr* condition = nullptr;
    std::string message;
    std::string site_module;
    std::shared_ptr<Expr> owned_condition = {}; // populated when hydrated from `std.cxmod`
};
struct ProgramGenericCallEdge {
    const Function* caller = nullptr;
    const Function* callee = nullptr;
    std::vector<Type> args;
};
struct ProgramBodyChecks {
    std::vector<ProgramConstForReq> const_for_reqs;
    std::vector<ProgramGenericCallEdge> generic_edges;
    std::vector<ProgramStaticAssertReq> static_assert_reqs;
};
// Implicit move: conformances, root_conformances, associated_types, ... (as Partition, cgu.hpp).
// NOLINTNEXTLINE(bugprone-exception-escape): std::set / std::map move allocates on MSVC
struct Program {
    const TargetDescription* target = &host_target();
    // H5.1: what conditions selected against (`build.target` == `target` after a load).
    BuildConfig build = {};
    std::vector<std::unique_ptr<Unit>> units;
    std::vector<size_t> order;
    std::unique_ptr<StringUnorderedMap<Structure*>> structures;
    std::unique_ptr<StringUnorderedMap<Enumeration*>> enumerations;
    std::vector<std::unique_ptr<Enumeration>> result_shapes;
    // R4c c5 (D471): generic struct / enum instances (`Pair<u8, u64>`), one per name; each is
    // an ordinary nominal type in `structures` / `enumerations` under its instance name.
    std::vector<std::unique_ptr<Structure>> structure_instances;
    // L2.1 (D633): canonical structural tuple structs `(A, B, ...)`, one per distinct element
    // tuple.
    std::vector<std::unique_ptr<Structure>> tuple_structures;
    std::vector<std::unique_ptr<Enumeration>> enumeration_instances;
    // R4d d3: capturing closures' environment structs (`mod.$closure<N>$env`), made in bodies.
    std::vector<std::unique_ptr<Structure>> closure_environments;
    // R9 step 4: the `poll` methods of `async fn` operation types (Function::async_poll).
    std::vector<std::unique_ptr<Function>> async_polls;
    // L-7 slice 3: every `const fn` by link name (registered when its unit's bodies start),
    // for the const_eval interpreter's calls; `const_ready` says whether it may run.
    std::unordered_map<std::string, Function*> const_functions;
    // P1c 15: every file-system probe the loader made (path, result), replayed by the no-op
    // fast path (D42): a probe whose answer changes would resolve the build differently.
    std::vector<InputProbe> inputs_log;
    // D779 hint (sv-std3): the editor's open text (SourceProvider overlay) of each unloaded
    // sealed_method_modules file, keyed by module name; the hint reads it before the disk file.
    std::map<std::string, std::string, std::less<>> std_overlays;
    // Nominal copy/cleanup/result traits are settled; trait-dependent type checks may run.
    bool traits_final = false;
    // Nonzero (unique per process) while check_borrows runs: scopes the TypeFlags memos.
    uint64_t borrow_run = 0;
    // Per nominal type: exact storage, filled by the checker's layout pass before traits_final,
    // and (after traits_final) whether it holds an array by value. Memoized because nested
    // structs would otherwise be re-walked exponentially.
    std::unique_ptr<StringUnorderedMap<StorageLayout>> nominal_layouts;
    std::unique_ptr<StringUnorderedMap<bool>> nominal_contains_array;
    // Aggregate nesting depth per entry of nominal_layouts (the layout pass's memo).
    std::unique_ptr<StringUnorderedMap<size_t>> nominal_depths;
    // The unit a check phase is visiting (null outside the phase loops): an instance made
    // while it is units[0] is the root's, even through another unit's alias (root_made).
    const Unit* checking_unit = nullptr;
    // Editor root recheck (editor-tooling-r3.md D241): every check phase ran over every unit /
    // the borrow pass ran over every unit's functions (their parameter replacement bits are
    // final). `checking_phase`: the phase resolving types now (D242: constants run root last,
    // signatures root first, bodies root last, so phase + order say which unit resolves a
    // shape first). `root_rechecking`: recheck_root runs. `reclaim_failed`: the new root
    // resolved a shape a full check would have created otherwise (another creator or
    // spellings).
    static constexpr int phase_constants = 1, phase_signatures = 2, phase_bodies = 3,
                         phase_other = 4, phase_never = 5;
    // R5c.1 (D-R5c.10): the sealed std methods on built-in types by method name, filled by the
    // signature pass (shipped std units only; they live as long as the program).
    StringUnorderedMap<std::vector<Function*>> sealed_methods;
    bool phases_complete = false;
    bool borrows_checked = false;
    bool instance_bounds_ready = false; // D478, see instance_bound_checks
    int checking_phase = phase_other;
    // R4c c5: instances made after traits_final (in a body) wait here for their layout until the
    // outermost one has all its fields resolved (`instance_nesting` counts the field resolutions
    // in progress); the storage checks of the types resolved meanwhile wait with them.
    int instance_nesting = 0;
    std::vector<std::string> unsettled_instances;
    std::vector<DeferredStorageCheck> deferred_storage;
    // R4c c5 slice 3 (D478): concrete instances of a template with bounded params, written
    // before every impl was seen (`instance_bounds_ready` false), wait here (name, use unit,
    // use span) for their bound check.
    std::vector<std::tuple<std::string, Unit*, Span>> instance_bound_checks;
    // RF2.d.6: the same for a bounded generic alias used with concrete args before then
    // (alias, args, use unit, use span); its own bounds check at the use, like an instance's.
    std::vector<std::tuple<const TypeAlias*, std::vector<Type>, Unit*, Span>> alias_bound_checks;
    // R4c c5: > 0 while a generic struct / enum template's own fields resolve (instances over
    // its parameters, `next: Opt<T>`, are check-only shapes there).
    int template_fields = 0;
    bool root_rechecking = false;
    bool reclaim_failed = false;
    // R4c c5: forget_root_checking dropped instances, so the root recheck asks for a full check.
    bool instances_forgotten = false;
    // R4c c3 (D115): the generic fn whose signature / body is being resolved; its parameter
    // names resolve to their opaque Type::Parameter types before module lookup.
    const std::vector<GenericParam>* type_parameters = nullptr;
    // R4c c3 slice 2: each checked `impl I for T` as (interface, canonical target name), for
    // bound satisfaction at a generic call; and whether this check builds an executable (a
    // generic call then stays E0901 until c4 lowers instances).
    std::set<std::pair<const Interface*, std::string>> conformances;
    // R5c.1 slice 3 (D-C294): a conditional conformance's per-parameter bounds (index = the
    // template's parameter); an instance conforms only when each arg meets them.
    std::map<std::pair<const Interface*, std::string>, std::vector<std::vector<const Interface*>>>
        conformance_conditions;
    // The conformance / associated-type keys units[0]'s impls added: a root recheck takes
    // them back first (forget_root_checking), as it does the root impls' methods.
    std::set<std::pair<const Interface*, std::string>> root_conformances, root_associated_types;
    // R4c c5 slice 2 (D475): each conformance's resolved associated types (`T.Name` maps
    // through these once T is concrete).
    std::map<std::pair<const Interface*, std::string>, std::map<std::string, Type>>
        associated_types;
    // R4-11 (D1011): each conformance's `const X.NAME` items (interface, conformance key) ->
    // name -> the constant; `T.NAME` in a generic body resolves through it per instance.
    std::map<std::pair<const Interface*, std::string>, std::map<std::string, const Constant*>>
        associated_consts;
    std::set<std::pair<const Interface*, std::string>> root_associated_consts;
    // IS1 A2: the method that meets each requirement of a list-form conformance, keyed by
    // (interface, target key, interface type arguments as written-resolved text, requirement);
    // the value keeps the conformance's module so a root recheck can drop its entries. Users:
    // bound-call dispatch (A6), LSP go-to-impl (C3), R4d vtables.
    std::map<std::tuple<const Interface*, std::string, std::string, std::string>,
             std::pair<Function*, const Module*>>
        conformance_methods;
    // IS1 A3 (E0418 across modules): the module declaring each (interface, target key,
    // interface args text) conformance, list or statement; pruned for the root on recheck.
    std::map<std::tuple<const Interface*, std::string, std::string>, const Module*>
        conformance_homes;
    bool executable_build = false;
    bool library_build = false;
    // R6a.7 slice 3: the next resolve_type is the direct pointee of a raw pointer, where a
    // `c opaque` type is allowed (resolve_type consumes it).
    bool opaque_pointee = false;
    // Bounds for untrusted source (see resolve_type): resolve_type frames in progress, and the
    // deepest alias chain referenced by the alias being resolved.
    size_t type_nesting = 0;
    size_t alias_level = 0;
    // Distinct type names spell their whole tree, so doubling aliases (`type B = Result<A, A>`)
    // make short source name exponentially long types. Uses are free (interned, shared); the
    // text of distinct names this check creates (interned_type_name_bytes past
    // type_name_bytes_start) is bounded relative to the program: check() sets 16 bytes per
    // source byte, at least 64 MiB. It bounds amplification, never program size. A root recheck
    // (D243) resets the table first and starts from what the last full check spent
    // (`type_name_bytes_prior` = `type_name_bytes_full`: the imports and the root it replaces),
    // so the spend does not add up over rechecks; every check leaves its total in
    // `type_name_bytes_spent`.
    size_t type_name_bytes_start = 0;
    size_t type_name_bytes_prior = 0;
    size_t type_name_bytes_spent = 0;
    size_t type_name_bytes_full = 0;
    static constexpr size_t minimum_type_name_budget = size_t{1} << 26;
    static constexpr size_t type_name_bytes_per_source_byte = 16;
    size_t type_name_budget = minimum_type_name_budget;
    // R4c c5: bytes of the generic instance names made so far (spent from the same budget).
    size_t instance_name_bytes = 0;
    // Per-use amplification of result tracking: borrow analysis and lowering enumerate every
    // nested result position of a value, and `type B = Result<A, A>` (or a struct holding two
    // fields of the previous level) doubles them per level while storage stays small. One
    // budget of one position per source byte (at least 2^22) is spent by spelled alias uses
    // (their structural positions), spelled type uses (their nominal positions) and every
    // checked value and pattern binding (all positions, spelled or inferred). Uses inside alias
    // targets are not charged (only their final uses are expanded). `root_result_positions`: the
    // part units[0] spent, which a root recheck gives back (D243).
    size_t alias_result_positions = 0;
    size_t root_result_positions = 0;
    size_t std_result_positions = 0;
    size_t alias_targets_resolving = 0;
    // Set only inside resolve_type_reference (editor navigation): type resolution then returns
    // poisoned nominal types instead of throwing Poisoned, so hover / definition still reach
    // them; checking never sees it set.
    bool navigating = false;
    static constexpr size_t minimum_alias_result_budget = size_t{1} << 22;
    size_t alias_result_budget = minimum_alias_result_budget;
    // Result positions per distinct type, by TypeName::memo_key() (the TypeName keeps LongTypeName*
    // alive). Behind a pointer (created on first use), like the maps above, so moving a Program
    // cannot throw.
    std::unique_ptr<std::unordered_map<uint64_t, std::pair<TypeName, size_t>>> result_position_memo;
    // Per distinct parameter-free type, after traits_final (a memo: filled through const Program&).
    mutable std::unique_ptr<std::unordered_map<uint64_t, TypeFacts>> type_facts;
    // deep_interface_hash memo by unit index ("" = not yet computed); filled through
    // const Program&, so call it on one thread (before any worker pool starts).
    mutable std::unique_ptr<std::vector<std::string>> deep_interface_hashes;
    // interface_surface_hash memo by unit index ("" = not yet computed) and the units of each
    // module name; same single-thread rule as deep_interface_hashes.
    struct InterfaceSurfaces {
        std::vector<std::string> hashes;
        // P2 b1: fingerprint() of each hashed unit's interface_text and that text's size
        // ("" = not computed), so metadata.json need not format the interfaces again.
        std::vector<std::pair<std::string, size_t>> interface_fingerprints;
        StringUnorderedMap<std::vector<size_t>> units_by_module;
    };
    mutable std::unique_ptr<InterfaceSurfaces> interface_surfaces;
    // P2 b4 (src/summary.hpp): the build's module summaries (owned by the driver; null = off)
    // and a count of program-wide effects a body check made (instances, closure environments,
    // result shapes, async frames); a plain body that changes it is never summarized.
    BodySummaries* body_summaries = nullptr;
    uint64_t body_effects = 0;
    // Optional editor output: when set, checking records use-site -> declaration links.
    ResolutionIndex* resolutions = nullptr;
    // Phase 4A: storage of non-root units' const_for/generic_edges/static_assert checks so
    // daemon root-only rechecks and `std.cxmod` hydration still validate user conformances
    // against non-root defaults.
    std::shared_ptr<ProgramBodyChecks> non_root_body_checks;
    // Phase 4A: set when partition() mutates Program via async_instance / remeasure_async_frames
    // (which store pointers into transient Partition::instances), disqualifying WarmProgramCache.
    bool partition_mutated_async = false;
    // Phase 5B: true if any unit's checked body contains a `Stmt::ConstFor`, letting reachability
    // skip whole-AST `contains_const_for` pre-scans on programs without compile-time reflection
    // loops.
    bool has_const_for = false;
    // Phase 8A: true when >= 1 `shipped_std` unit in `program` was hydrated from `std.cxmod`.
    bool has_snapshot_hydrated = false;
    // Phase 8A: set when a non-hydrated unit reuses a hydrated parametric stdlib instance whose
    // parameter traits differ from the requested arguments, triggering a clean full-check fallback.
    bool snapshot_reclaim_failed = false;
    // Phase 8A: transient per-unit fixup data collected while hydrating units from `std.cxmod`
    // during `load_program` (cleared once `hydrate_std_snapshot_program` completes).
    std::shared_ptr<StdSnapshotHydration> snapshot_hydration;
    // Phase 5B: transient O(1) lookup index active only while run_phases() executes (null outside).
    CheckIndex* check_index = nullptr;
};
// RF2.d.5 (F-038, D-C387): a library's C API = the `export C fn`s of the root package (the
// package of units[0]). A dependency package's `export C fn` keeps its C symbol and calling
// convention (C code in the program links to it) but is no DLL / .so export and stays out of
// `--emit-header`, so a dependency's C callbacks cannot leak their types into the header.
inline bool library_export(const Program& program, const Unit& unit, const Function& f) {
    return f.c_abi == Function::CAbi::Export && !f.instance && !unit.shipped_std &&
           (program.units.empty() || unit.package_id == program.units[0]->package_id);
}
// The unit a module-path prefix names from `unit` (checker exact_module, shared with the LSP):
// this module's logical name, an import alias or an import path; null = none. Interface bounds
// and impl interfaces resolve through it only (interfaces are not importable by symbol, E0110).
const Unit* exact_unit(const Program& program, const Unit& unit, const std::string& prefix);
// Natural storage of a checked value type, as lowering lays it out (64-bit targets). Sizes
// saturate just above `storage_limit`, so oversized nested arrays cannot overflow.
StorageLayout storage_layout(const Program& program, const Type& type);
// R9 step 4: lays out an async fn's operation once async_transform gave it the frame's fields.
void measure_async_frame(Program& program, const Structure& op, Source& source);
// H3.1b3 (D703, layout oracle D-C54): `--emit-layout` JSON of the layout engine's result for
// every laid-out non-generic struct / c struct / c union of the non-std modules, sorted by
// name: {"records":[{name, kind, size, align, fields:[{name, offset, size, align}]}]}.
std::string layout_report(const Program& program);
// The layout engine's result for one laid-out non-generic record (layout_report's rows; RF2.b1
// header asserts): whole storage + per field offset, own storage and bitfield place.
struct RecordLayout {
    struct FieldLayout {
        uint64_t offset = 0;
        StorageLayout storage;
        uint64_t bit_offset = 0, bit_width = 0;
    };
    StorageLayout whole;
    std::vector<FieldLayout> fields;
};
RecordLayout record_layout(const Program& program, const Structure& structure);
// H7.3: storage of a `Simd<T, N>`: next_pow2(N * size(T)), aligned to that size.
StorageLayout simd_layout(const Type& simd);
// Whether `type` holds a sized array by value; valid once traits are final.
bool contains_array(const Program& program, const Type& type);
// DF.5: canonical spelling and substitution of parametric array length expressions (`u8[N]`,
// `u64[(BITS + 63) / 64]`), shared between the checker and generic monomorphization.
std::string canonical_length_text(const Expr& expr);
Type rebuild_array_type(Type element, const Type& template_array);
Type substitute_array_length(const Program& program, Type element, const Type& array_type,
                             const std::function<const Type*(std::string_view)>& lookup,
                             Source* source, Span span);
bool const_argument(const Type& t);
Wide const_argument_value(const Type& t);
std::string const_argument_text(Wide value);
// Fills the memos lowering reads through `const Program&` (contains_array's per-nominal-type
// map) for every structure and enumeration, so lowering CGUs on worker threads only reads the
// Program (P1c 13). Call after check(), before lowering starts.
void settle_lowering_memos(const Program& program);
Module parse(Source& source, const std::vector<Token>& tokens, SyntaxLayout* layout = nullptr);
// HX1.4 (L627): makes a counting `a..=b` loop stop at `b` without stepping past it (`b` = the
// type's max overflowed the step). `loop` = `for (; c <= e; c += 1)`; it becomes
// `for (; flag && c <= e; if (c < e) { c += 1; } else { flag = false; })` and the
// `var flag = true;` binding to place before the loop is returned.
S inclusive_range_step(Stmt& loop, const std::function<E(Span)>& counter,
                       const std::function<E(Span)>& end, const std::string& flag, Span head);
// The parser's reserved words (never identifiers), and whether `word` lexes as one identifier
// token that is not reserved (editor rename, D214).
bool reserved_word(std::string_view word);
bool valid_identifier(std::string_view word);
Program load_program(Source& entry, Module module, const std::filesystem::path& root,
                     const SourcePlan* source_plan = nullptr,
                     const TargetDescription& target = host_target());
// H5.1: as above, conditions evaluated against `build` (profile chain, features) too.
Program load_program(Source& entry, Module module, const std::filesystem::path& root,
                     const SourcePlan* source_plan, const BuildConfig& build);
// P2 b4 slice 2: the `{..}` fn bodies of an imported file the loader may leave unlexed (sorted,
// disjoint byte spans; empty = lex the whole file). src/summary.hpp BodySummaries answers from
// the module summaries.
struct BodySkips {
    // Thread-safe: the loader's prefetch (P2 b3) asks from several worker threads at once.
    virtual std::vector<Span> skips(const Source& source) const = 0;
    // source is about to be destroyed (a prefetched file the import walk never took).
    virtual void forget(const Source& source) const = 0;

  protected:
    ~BodySkips() = default;
};
Program load_program(Source& entry, Module module, const std::filesystem::path& root,
                     const SourcePlan* source_plan, const BuildConfig& build,
                     const BodySkips* skips, const StdSnapshot* std_snapshot = nullptr);
// The tokens of `source` with each span of `skips` (sorted, disjoint, each a `{..}`) replaced by
// one lazy_body_text token; nothing when a span is out of order or bounds or does not end the
// tokens before it exactly (a comment or literal across its start).
inline constexpr std::string_view lazy_body_text = "\x01{..}";
std::optional<std::vector<Token>> lex_skipping(Source& source, const std::vector<Span>& skips);
// P3.1 hybrid hook (frontend-crux.md): when set, lex() without trivia, lex_skipping and
// parse_lazy_body lex `[from, to)` through it (`skips` null = a plain range; else lex_skipping's
// list, with nullopt = refused). Set once by cruxc --frontend=crux before any lex. The test-only
// CRUX_INTERNAL_DUMP=tokens:<path> appends every such lex's tokens to <path> (either lexer).
using LexHook = std::optional<std::vector<Token>> (*)(Source& source, size_t from, size_t to,
                                                      const std::vector<Span>* skips);
void set_lex_hook(LexHook hook);
// P3.2 parser seam (frontend-crux.md "C ABI seam"). parse_unfinished = the C++ grammar alone
// (no layout, no finish_module, no dump), with the two literal flags finish_module reads;
// parse_lazy_cxx = the C++ lazy-body grammar over a lazy lex (nullptr = refused). finish_module
// = the shared post-pass both parsers run: the `fn main(): T fails E` wrapper (not for a
// `layout` parse) and the hidden `$text` / `$ctext` imports (D780, D785).
struct CxxParse {
    Module module;
    bool text_literals = false, c_text_literals = false;
};
CxxParse parse_unfinished(Source& source, const std::vector<Token>& tokens);
S parse_lazy_cxx(Source& source, const std::vector<Token>& tokens, const Function& f);
void finish_module(Module& m, const std::vector<Token>& tokens, bool text_literals,
                   bool c_text_literals, bool layout);
// When set (cruxc --frontend=crux, frontend_cx::install_parser), parse() without layout runs
// the file through ParseHook (nullopt = the C++ parser, a counted fallback) and
// parse_lazy_body runs the body through LazyBodyHook (nullopt = C++; a null body = refused).
// Skipped under the test-only CRUX_INTERNAL_TYPE_SCAN=1 (it reports C++ scan counters).
using ParseHook = std::optional<Module> (*)(Source& source, const std::vector<Token>& tokens);
using LazyBodyHook = std::optional<S> (*)(Source& source, const std::vector<Token>& tokens,
                                          const Function& f);
void set_parse_hook(ParseHook file, LazyBodyHook lazy);
// P3.2 test-only AST dump (src/frontend_dump.cpp): with CRUX_INTERNAL_DUMP=ast:<path>, appends one
// block per call (`file <path> <what> <cxx|crux>`, then every parsed field of `module` / of the
// lazily parsed `function`); parse() dumps its result (what = "file"), parse_lazy_body a success
// ("lazy"). parse_hooked() = a parser hook is set (the block's frontend field).
void dump_module(const Source& source, const Module& module, const char* what);
// While alive, this thread's AST (dump_module) and token dumps write nothing (the P3.3b load
// walk's re-lexes / re-parses); dumps_paused() reads it.
bool dumps_paused();
class DumpPause {
  public:
    DumpPause();
    ~DumpPause();
    DumpPause(const DumpPause&) = delete;
    DumpPause& operator=(const DumpPause&) = delete;

  private:
    bool previous;
};
void dump_lazy_body(const Source& source, const Function& function);
bool parse_hooked();
// P3.3 test-only resolve dump (src/resolve_dump.cpp): with CRUX_INTERNAL_DUMP=resolve:<path>,
// appends the loaded program's module resolution as `crux-resolve-1` text. A set ResolveHook
// (frontend_cx/resolve.cpp under --frontend=crux) writes the body instead (the Crux resolver over
// the program's facts); false + `error` = E9000 on `diagnostics`.
using ResolveHook = bool (*)(const Program& program, const SourcePlan* plan, std::string& body,
                             std::string& error);
void set_resolve_hook(ResolveHook hook);
// P3.3b (D-P3.60, D-P3.61): the Crux load walk (compiler/src/names/resolve.cx `run_load`).
// Under --frontend=crux every non-editor load_program also runs the walk on a scratch loader
// whose file-system answers come from LoadHost (src/modules.cpp): on a failed load its
// diagnostics replace the C++ walk's, on a successful one its dump is the resolve dump body
// (resolve_dump.cpp) and any diagnostic is an E9000. Roots are indices into LoadFacts::roots,
// `rel` a `/` path relative to one (empty = the root itself); `package` indexes the plan's
// packages in map order (none = 0xffffffff).
struct LoadHost {
    virtual ~LoadHost() = default;
    // 0 missing, 1 found, 2 unusable (`too_long` = E0002, `text` = the error message).
    virtual uint32_t probe(uint32_t root, std::string_view rel, bool& too_long,
                           std::string& text) = 0;
    virtual bool within(uint32_t root, std::string_view rel, uint32_t other) = 0;
    // resolve.cx ld_* statuses; ld_ok: `unit` = the new last unit, `name` = its declared module
    // name (before any package prefix), `entry` = its package's entry file. Unusable sets
    // `too_long` / `text`, TooLarge `text` (the size limit).
    virtual uint32_t load(uint32_t root, std::string_view rel, uint32_t allowed, uint32_t package,
                          bool shipped_std, bool package_entry, const Unit*& unit,
                          std::string& name, bool& entry, bool& too_long, std::string& text) = 0;
    // 0 = reported, 1 = fatal (E0002, the error limit), 2 = out of range (unit, span).
    virtual uint32_t report(uint32_t unit, std::string code, std::string message, Span span,
                            const std::vector<std::pair<Span, std::string>>& related) = 0;
    virtual bool forget(uint32_t kept) = 0;
    // The unit's frame completed: its @build::embeds resolve. True = fatal.
    virtual bool frame_complete(uint32_t unit) = 0;
};
struct LoadFacts {
    const Unit* entry = nullptr;
    const SourcePlan* plan = nullptr;
    std::vector<std::string> roots;
    uint32_t module_root = 0, std_root = 0xffffffff;
    // Per plan package (map order): module root, package root, entry file (none = no entry).
    std::vector<std::array<uint32_t, 3>> package_roots;
};
// CxfResolveStatus numbers (0 resolved, 1 invalid, 2 stopped) or 3 = not run (no frontend
// session on this thread: the C++ result stands); `dump` = the walk's dump body.
// An exception a LoadHost call threw is rethrown after the walk.
using LoadWalkHook = uint32_t (*)(const LoadFacts& facts, LoadHost& host, std::string& dump);
void set_load_walk_hook(LoadWalkHook hook);
// The dump of the last successful load walk of `entry_path` on this thread (taken once).
std::optional<std::string> take_load_walk_dump(const std::string& entry_path);
std::string resolution_text(const Program& program);
void dump_resolution(const Program& program, const SourcePlan* plan, Source& diagnostics);
// P3.4a test-only types dump (src/types_dump.cpp): with CRUX_INTERNAL_DUMP=types:<path>, each
// full check appends what Phases::declare set plus the template bounds (P3.4b) and the resolved
// struct / enum fields as `crux-types-3` text. run_phases calls begin before prepare and end
// after declare (keeps the declare text); Phases::signatures calls begin_bounds / end_bounds
// around the D478 loop, begin_fields / end_fields_unit around each unit's field loops and
// end_fields after the unit loop, which writes the block. A set CheckHook (frontend_cx/check.cpp
// under --frontend=crux) runs the Crux checker at begin and its body is written instead; false +
// `error` = E9000 on the entry source.
using CheckHook = bool (*)(const Program& program, std::string& body, std::string& error);
void set_check_hook(CheckHook hook);
struct TypesDump {
    bool active = false;
    bool crux = false;
    std::string body;
    // Each unit's diagnostic count at begin, then at begin_bounds.
    std::vector<size_t> starts;
    std::vector<size_t> bound_starts;
    // Each unit's diagnostic count at begin_fields (one unit at a time).
    std::vector<size_t> field_starts;
    // Each unit's diagnostic count after the signatures unit loop (begin_late_dump).
    std::vector<size_t> late_starts;
    // Each unit's deferred instance requests (D478) at begin_instances_dump.
    std::vector<size_t> request_counts;
    // The C++ side's head and per-unit sections (declare, then bounds, then fields).
    std::string head;
    std::vector<std::string> sections;
    // P3.4a c2 (bodies block): the Crux side's `crux-bodies-1` text (split off `body`), each
    // unit's diagnostic count before Phases::bodies and the bodies its Checker::run checked
    // (true) or stopped in (false), in check order.
    std::string bodies;
    std::vector<size_t> body_starts;
    std::vector<std::vector<std::pair<const Function*, bool>>> body_logs;
};
TypesDump begin_types_dump(const Program& program, bool root_only);
// P3.4a c2: around Phases::bodies (full checks only; a stopped check writes no block).
void begin_bodies_dump(const Program& program, TypesDump& dump);
void end_bodies_dump(const Program& program, const TypesDump& dump);
void end_types_dump(const Program& program, TypesDump& dump);
// P3.5 B0 test-only borrow dump (src/borrow_dump.cpp): with CRUX_INTERNAL_DUMP=borrow:<path>,
// each full borrow run (not root-only) that finishes appends one `crux-borrow-1` block: every
// unit's checked fns in check order with their borrow work units and diagnostics. The borrow
// pass runs serially while it is on (record order = check order). A set BorrowHook
// (frontend_cx/borrow.cpp under --frontend=crux) gets the same fn list and its body is written
// instead; false + `error` = E9000 on the entry source.
struct BorrowFnRecord {
    size_t unit = 0;
    std::string name;
    uint64_t work = 0;
    std::string diagnostics; // `    diag <code> <start>..<end> <quoted message>` lines
    // P3.5 B1: the checked fn (its body feeds the CFG lines and the cxf_borrow body arena).
    const Function* function = nullptr;
};
using BorrowHook = bool (*)(const Program& program, const std::vector<BorrowFnRecord>& fns,
                            std::string& body, std::string& error);
void set_borrow_hook(BorrowHook hook);
bool borrow_dump_active();
// The `diag` lines of `source.diagnostics[first..)`.
std::string borrow_dump_diagnostics(const Source& source, size_t first);
// Per program unit the indices of its records in record (check) order; a record past the units is
// left out. Both dump sides list fns this way (the units are not checked in unit order).
std::vector<std::vector<size_t>> borrow_dump_by_unit(const Program& program,
                                                     const std::vector<BorrowFnRecord>& fns);
void write_borrow_dump(const Program& program, const std::vector<BorrowFnRecord>& fns);
void begin_bounds_dump(const Program& program, TypesDump& dump);
void end_bounds_dump(const Program& program, TypesDump& dump);
void begin_fields_dump(const Program& program, TypesDump& dump, size_t unit);
void end_fields_unit(const Program& program, TypesDump& dump, size_t unit);
// P3.4b s4: the unit's fn signatures (after begin_fields_dump again, before its interfaces).
void end_signatures_unit(const Program& program, TypesDump& dump, size_t unit);
// P3.4b s7: the unit's conformance checks (after check_statements + check_conformances).
void end_conformances_unit(const Program& program, TypesDump& dump, size_t unit);
// P3.4b s8 L1 (D-P3.46): after the signatures unit loop, before check_associated_bounds /
// check_c_twins / the HX1.4 import binds; begin_instances_dump prints their diagnostics.
void begin_late_dump(const Program& program, TypesDump& dump);
// P3.4b s8 L4: Phases::constants loop 1 (the fn registry) of unit `unit`; its diagnostics from
// `mark` join the unit's declare section.
void functions_dump(const Program& program, TypesDump& dump, size_t unit, size_t mark);
// P3.4b instance requests: around the D478 deferred bound checks at the end of
// Phases::signatures (each unit's request count, then those checks' diagnostics).
void begin_instances_dump(const Program& program, TypesDump& dump);
void end_instances_dump(const Program& program, TypesDump& dump);
void end_fields_dump(const Program& program, const TypesDump& dump);
// Parses `f.lazy_body` into `f.body` (and clears it). False, with `f` and the source's
// diagnostics unchanged, unless the body parses alone, cleanly and portably.
bool parse_lazy_body(Source& source, Function& f);
void select_target(Source& source, Module& module, const BuildConfig& build,
                   std::vector<Span>& inactive_spans);
// The default configuration of `target`: profile `dev`, no features, names unchecked.
void select_target(Source& source, Module& module, const TargetDescription& target,
                   std::vector<Span>& inactive_spans);
void check(Program& program, bool executable);
// Lints of the entry package's units after a clean check (src/lint.cpp): warnings, each with
// its location; W0920 (D-C219) carries a fix. `only` = just that unit (the editor).
std::vector<Diagnostic> lint(const Program& program, const Source* only = nullptr);
// D266: respells the item paths in root's diagnostics from `start` on (messages + notes) the way
// source writes them: `lib.Point` -> `lib::Point`, `p_<id>.a.b.Item.method` ->
// `p_<id>::a::b::Item.method` (user_text then spells the identity), an import alias `d.Value` ->
// `d::Value`, a bare dotted module `a.b` -> `a::b`. Only dotted runs whose prefix is an item (or
// module, or alias) of `program` change; field accesses and file names stay as written.
void spell_item_paths(const Program& program, Source& root, size_t start);
// Editor root recheck (editor-tooling-r3.md D241). forget_root_checking drops what checking
// units[0] added to the program's shared state (its nominal types, the result shapes only it
// resolved, its result budget share, the memos) and never reads units[0]->source; it can run
// again after an interrupted recheck. Then the caller installs the new root text and module,
// and recheck_root runs every check phase over units[0] only, every other unit staying as
// checked. Valid only while every other unit checked clean and is unchanged (the caller's
// rules, analysis_session.hpp). Same diagnostics contract as check(); `needs_full` is set when
// the result may differ from a full check's (a reclaimed shape, D242).
void forget_root_checking(Program& program);
void recheck_root(Program& program, bool executable, bool& needs_full);
// Phase 7A: Generalized any-module plain-body incremental recheck for WarmProgramCache.
struct DirtyUnitInput {
    size_t unit_index = 0;
    std::string source_text;
    std::optional<FileStatMeta> read_stat;
};
struct UnitBodyRecheckOutcome {
    bool applied = false;               // dirty units' plain bodies checked & committed
    bool syntax_or_check_error = false; // compile error merged into units[0]->source; rolled back
    bool fallback_full = false;         // declaration/interface/side-effect change; rolled back
    bool failed_in_borrow = false;      // true if syntax_or_check_error came from borrow check
    std::vector<size_t> checked_units;
};
UnitBodyRecheckOutcome recheck_non_root_bodies(Program& program,
                                               const std::vector<DirtyUnitInput>& dirty_units,
                                               bool executable, uint64_t& borrow_work,
                                               double* resolve_ms_out = nullptr,
                                               double* borrow_ms_out = nullptr);
// P3.7 (D-P3.14): optional Crux incremental recheck hook for the editor root recheck
// (behind CRUX_FRONTEND != "cxx"); returns true when handled (setting `needs_full`),
// false to fall back to C++ `recheck_root`.
using RecheckHook = bool (*)(Program& program, bool executable, bool& needs_full);
void set_recheck_hook(RecheckHook hook);
bool try_recheck_hook(Program& program, bool executable, bool& needs_full);
// Returns the borrow-check work units spent, summed over function bodies (borrow-stopgap.md).
// Adds each checked body's work units to `work` (also a body refused over its budget, D100).
// `root_only` (editor root recheck): borrow-checks units[0] alone, the other units' results
// staying as computed; valid only after a full pass set program.borrows_checked.
// `facts` (borrow_facts.hpp, D260): when set, receives the move / loan facts of every body
// checked; a failing body's facts stop at its error.
struct BorrowFacts;
void check_borrows(Program& program, uint64_t& work, bool root_only = false,
                   BorrowFacts* facts = nullptr);
// Phase 7A: borrow-checks ONLY the specified `units` subset (in `program.order` order), leaving
// all other units' borrow state untouched; valid only while `program.borrows_checked` is true.
void check_borrows_units(Program& program, const std::vector<size_t>& units, uint64_t& work);
void refuse_std_only(const Unit& unit);
// R9 step 4 (async_transform.cpp, docs/architecture/async.md 2.1): after the borrow check, lifts
// every `await` of an `async fn` body into its own `let $awaitN = await op;` statement and lays
// out the operation's frame (Structure::async_slots); lowering then emits the poll state machine.
void async_transform(Program& program, bool root_only = false);
// R9 s5: the same transform on one instance of a generic `async fn` (codegen/instances.cpp
// makes its operation instance + poll), then every concrete frame (and each concrete struct
// holding one by value) re-measured once the instance frames in `extra` have their fields.
void async_transform_instance(Program& program, Source& source, Function& f);
void remeasure_async_frames(Program& program, const std::vector<const Structure*>& extra);
// D115 recheck (CRUX_INTERNAL_RECHECK_INSTANCES=1, codegen/instances.cpp): borrow-checks one
// substituted instance body; an error its generic did not have -> E9000 at the generic's span.
void recheck_instance_borrows(Program& program, size_t unit, Function& instance);
// R4c c5 (D473): the concrete struct / enum instance for a parametric shape (`Pair<T, u8>`)
// with its arguments mapped by `substitute` (codegen/instances.cpp); made on first need.
Type substitute_instance_type(Program& program, const Type& parametric,
                              const std::function<Type(const Type&)>& substitute);
// R9 s5: the instance of a generic async fn's operation template `op` for concrete `args`.
Type operation_instance_type(Program& program, const Structure& op, const std::vector<Type>& args);
// R8.1: the result enum for a substituted `T fails E` in a generic instance (made on demand).
Type instance_result_shape(Program& program, size_t unit, const Type& result);
// H4.2: E0860 text when `type` is an Atomic<T> instance with no lock-free T, else empty (the
// clone pass checks instances made by substitution, which have no use site).
std::string atomic_instance_lock_free(const Program& program, const Type& type);
std::string byte_cast_instance_error(const Program& program, const std::string& name,
                                     const Type& from, const Type& to);
// R4c c5 slice 2 (D475): `T.Name` inside a generic fn is an opaque projection leaf
// (Type::Parameter named "T.Name"); `projection_parts` splits one into (T, Name) (nullopt for a
// plain parameter). `project_associated` maps it for T bound to `argument`: the impl's
// associated type for a concrete argument, a projection of a parameter argument (a generic body
// calling another), else the projection unchanged (the bound check reports).
// DF.3b (D124): a projection of a `ref type` carries an opaque loan set (like `<ref T>`).
// RF2.d.7 (F-049): `copies` = the associated type is bounded `Copy` / `Plain` (copyable leaf).
Type projection_type(const Type& parameter, const std::string& name, bool borrows = false,
                     bool copies = false);
// RF2.d.7 (F-049): whether associated type `a` is written `type Name: Copy` / `Plain` (markers
// are builtin names, so this needs no resolved bound).
bool associated_copies(const AssociatedType& a);
std::optional<std::pair<std::string, std::string>> projection_parts(const Type& t);
Type project_associated(const Program& program, const GenericParam& parameter, const Type& argument,
                        const Type& projection);
// R4-2 (D1014): E0414 text when `projected` (= `argument`'s associated type `name` through a
// bound of `parameter`) misses that associated type's interface bound; empty when met or still
// generic. The clone pass checks definitions whose bound was undecidable (`type Box.Dev = T;`).
std::string associated_bound_miss(const Program& program, const GenericParam& parameter,
                                  const Type& argument, const std::string& name,
                                  const Type& projected);
// Test only (borrow-sparse.md sp6j, D424; the fuzz differential): this thread's borrow checks run
// the dense oracle (true) or the sparse engine (false) whatever CRUX_INTERNAL_BORROW_DENSE says;
// nullopt = the environment's choice again.
void set_borrow_engine_for_testing(std::optional<bool> dense);
struct LoweringOptions {
    bool trace_resources = false;
    // Fault injection: lowering emits one mistyped store, which the IR builder must reject.
    bool type_fault = false;
    // Fault injection: an integer constant is produced at i64 whatever its type, which the
    // producer check in expression() must reject.
    bool width_fault = false;
    // Fault injection: lowering adds `@crux.fault` with an unterminated entry block, which the
    // LLVM verifier must reject (CRUX_INTERNAL_IR_FAULT=ir-verify).
    bool verify_fault = false;
    // Fault injection: lowering adds `@crux.fault.fatal`, which calls the AArch64-only
    // `llvm.aarch64.irg`: the verifier accepts it, x86 instruction selection reports a fatal
    // error ("Cannot select"; CRUX_INTERNAL_IR_FAULT=llvm-fatal, D24). Set by the driver for the
    // one CGU the fault goes to (the entry CGU, or CRUX_INTERNAL_IR_FAULT_CGU's index).
    bool fatal_fault = false;
    // H1.1 (debug-sanitizers.md step 1): `--debug=lines|full` builds line tables + scopes (full
    // adds types + variables at H1.2); none = no debug call at all, IR byte-identical.
    enum class Debug { None, Lines, Full } debug = Debug::None;
    // `--remap-path-prefix=<from>=<to>`, in command order: the last matching prefix of a source
    // path is replaced in debug info and in panic source paths (GCC / Clang, D294).
    std::vector<std::pair<std::string, std::string>> remap = {};
    // H1.5 (D81): `--sanitize=address`: `sanitize_address` on every defined Crux function (the
    // emit pipeline adds the `asan` pass). Off = no call at all, IR byte-identical.
    bool address_sanitizer = false;
    // R8.2 (D-R8.11): `--sanitize=thread`: `sanitize_thread` on every defined Crux function (the
    // emit pipeline adds `tsan-module` + `tsan`). Off = no call at all, IR byte-identical.
    bool thread_sanitizer = false;
    // H1.5 slice 5d (D83): link name of the `fn(data: Slice<u8>)` fuzz target; set, the entry CGU
    // defines `LLVMFuzzerTestOneInput` calling it instead of `main` (libFuzzer brings its own).
    std::string fuzz_target = {};
    // H2.4a (D581): `--unsafe-checks=on|off` (default on at O0, off at O2): P0008 checks before
    // raw pointer accesses (alignment) and pointer makers (zero address). Off = no IR at all.
    bool unsafe_checks = false;
    // L3 (D639): `cruxc --test`: `test` declarations are lowered and the entry CGU's `main`
    // runs them through the runtime's crux_test_main (the root module's own `main` is not the
    // entry). Off = tests are not lowered, IR byte-identical.
    bool test = false;
    // VG (G1b): `cruxc --bench`: `bench` declarations are lowered and `main` runs
    // `crux_bench_main`.
    bool bench = false;
    // RF2.a1 (library-output.md, D-C380): `--lib shared` on Windows: every `export C fn` gets
    // the `dllexport` storage class (lld-link builds the DLL export table + import library).
    // Off = IR byte-identical.
    bool dll_export = false;
    // RF2.b2 debt (h7-rest): `--emit-header`: the entry CGU defines this exported one-byte
    // constant (c_header's ABI symbol), which the header references. Empty = IR byte-identical.
    std::string abi_symbol;
};
// `path` with the last `remap` prefix that matches on a component boundary replaced (or
// unchanged). Windows: `/` and `\` equal, ASCII case-insensitive.
std::string remap_path(const std::string& path,
                       const std::vector<std::pair<std::string, std::string>>& remap);
struct Partition;
// The textual IR of CGU `cgu` of `partition` (codegen/cgu.hpp): what --emit-llvm writes as
// `ir/<cgu>.ll` and the sink check compares with the module LLVM built.
std::string llvm_ir(const Program& program, const Partition& partition, size_t cgu,
                    const LoweringOptions& options = {});
// Internal fault injection (src/ir_failure.cpp): CRUX_INTERNAL_IR_FAULT makes code generation
// fail on purpose, so every internal-error path is testable in every build type. ir-text
// appends a parse error to the text LLVM parses (inject_ir_fault); ir-verify makes lowering add a
// function the IR verifier rejects (LoweringOptions::verify_fault); ir-type makes lowering emit
// a mistyped instruction (type_fault), ir-width a producer return a value of the wrong width
// (width_fault); llvm-fatal makes LLVM report a fatal error (fatal_fault), llvm-crash makes the
// driver fault inside the crash guard (raise_crash_for_test, crash.hpp), llvm-abort makes it call
// abort() there (abort_for_test); llvm-fatal-refault is llvm-fatal whose report then faults
// (CrashEnvelope::refault_for_test). Any other value (or none) injects nothing.
enum class IrFault {
    None,
    Text,
    Verify,
    Type,
    Width,
    SinkMismatch,
    LlvmFatal,
    LlvmFatalRefault,
    LlvmCrash,
    LlvmAbort
};
IrFault ir_fault(const std::optional<std::string>& value);
// llvm-fatal or llvm-fatal-refault: LLVM reports a fatal error.
inline bool llvm_fatal_fault(IrFault fault) {
    return fault == IrFault::LlvmFatal || fault == IrFault::LlvmFatalRefault;
}
void inject_ir_fault(std::string& ir, IrFault fault);
// `sink-mismatch`: makes the TextSink text the sink check compares differ from the LlvmSink
// module, so the check's fail path can be tested. The written IR is untouched.
void inject_sink_fault(std::string& checked_text, IrFault fault);
// Rejected-IR report (src/ir_failure.cpp). The first error line of `diagnostics`, the staged module
// path replaced by `dump_name`, bytes outside printable ASCII replaced by '?', capped at `limit`
// bytes.
std::string ir_error_excerpt(const std::string& diagnostics, const std::string& staged,
                             const std::string& dump_name, size_t limit = 512);
// The rejected module is kept whole as one fixed file per cache slot: a rename of the staged
// module (no copy, so its size costs nothing), replacing the slot's previous dump.
std::filesystem::path failed_ir_path(const std::filesystem::path& slot);
void save_failed_ir(const std::filesystem::path& staged, const std::filesystem::path& dump);
std::string interface_text(const Module& module);
// GE.2: resolve and validate a written field-scoped receiver view (`self: &mut T.{...}`).
void resolve_receiver_view(Source& source, const Program& program, Function& f);
// GE.2: format a canonical `.{...}` receiver view suffix for diagnostics, hover, and code actions.
std::string format_receiver_view(const Program& program, const Function& f,
                                 const ReceiverView& view);
// D787: the body expression lowering may inline at a call of `f` (a projection: one `return E;`
// whose E only reads parameters, fields, view lengths / data pointers and pointer casts; no
// call, check, cleanup or generics), else nullptr. Valid after check(). interface_text prints
// a public one (projection_text), so a body edit rekeys importers.
const Expr* inline_projection(const Function& f);
std::string projection_text(const Function& f, const Expr& body);
// The unit's public interface folded with those of everything it imports, transitively (P1c 14a):
// BLAKE3("crux-deep-16\n" + <interface_text byte count> + "\n" + interface_text + the deep hash
// of each distinct direct import, in deep_import_order), 64 hex digits. Equal deep hashes = the
// unit's own interface and every interface it can observe are unchanged, so dependents need no
// rebuild. Independent of unit indices (adding an unrelated module shifts them, not the hash).
// Valid after check(); memoized in program.deep_interface_hashes (not thread-safe). An import
// cycle (load_program rejects them first) throws std::logic_error.
const std::string& deep_interface_hash(const Program& program, size_t unit);
// P2 b5 early cutoff (D-P2.3): the part of the program a direct importer of `unit` can observe
// through it. BLAKE3("crux-iface-5\n" + <text byte count> + "\n" + text) + the sorted surface
// hashes of every unit the text names, 64 hex digits; text = interface_text + "reexports\n" +
// the `pub import` identities. A unit is named when a `module.Item` spelling in interface_text
// has its module name as a dot prefix or its first segment is one of the unit's import aliases
// (module or symbol), and every `pub import` names its defining unit by index (structural, not
// spelled); only already-hashed units count, and the walk
// hashes every import (deep_import_order) first, so each named import ancestor is folded. A
// unit with a `const fn` folds all its direct imports (bodies run for importers). Unlike the deep
// hash, an import the interface never names stays out: an implementation-only dependency's
// edit stops at its direct importers. Memoized in program.interface_surfaces (not thread-safe);
// an import cycle throws std::logic_error.
const std::string& interface_surface_hash(const Program& program, size_t unit);
// Phase 5B: fills program.interface_surfaces for all units in parallel across `workers` threads
// before concurrent unit_input_digest calls read it. Exact match with serial
// interface_surface_hash.
void precompute_interface_surfaces(const Program& program, size_t workers);
// The unit's distinct direct imports (unit indices) in a stable order: module name, then package
// id, then source path, never unit index. Build-cache keys fold import deep hashes in this order.
std::vector<size_t> deep_import_order(const Program& program, size_t unit);
// What the unit's symbol imports resolve to, one line each: alias, kind, defining package id +
// module + item name (through `pub import` chains, R5.3d). `reexported_only` keeps the `pub
// import` bindings (the unit's interface); false keeps all (the importer's own cache key).
std::string imported_symbol_identities(const Program& program, size_t unit, bool reexported_only);

// Editor analysis support. Open documents shadow disk files during module loading.
struct SourceProvider {
    SourceProvider() = default;
    SourceProvider(const SourceProvider&) = delete;
    SourceProvider& operator=(const SourceProvider&) = delete;
    virtual ~SourceProvider() = default;
    // Returns the overlay text for a path, or null when the path is read from disk.
    virtual const std::string* text(const std::filesystem::path& path) const = 0;
};
Program load_program(Source& entry, Module module, const std::filesystem::path& root,
                     const SourcePlan* source_plan, const TargetDescription& target,
                     const SourceProvider& sources);
Program load_program(Source& entry, Module module, const std::filesystem::path& root,
                     const SourcePlan* source_plan, const BuildConfig& build,
                     const SourceProvider& sources);
// Editor workspace loads (editor-tooling-r3.md R3c.3, D245): load_program that keeps the program
// whatever failed. Each failed import leaves only its diagnostic (D201) and the modules that did
// load stay, so one broken module never empties a workspace index.
Program load_program_partial(Source& entry, Module module, const std::filesystem::path& root,
                             const SourcePlan* source_plan, const TargetDescription& target,
                             const SourceProvider& sources);
Program load_program_partial(Source& entry, Module module, const std::filesystem::path& root,
                             const SourcePlan* source_plan, const BuildConfig& build,
                             const SourceProvider& sources);
// The text of a shipped std file (`relative` under stdlib/, e.g. "std/string.cx"); empty when
// it is missing or unreadable. Diagnostics only (D779 hint): never a program input.
std::string shipped_std_text(std::string_view relative);
// D779 / sv-std3: the std modules holding sealed methods of built-in owners (StringView text
// methods, Slice / SliceMut views, `T?` optionals). An unknown method on such an owner while its
// module is unloaded gets the import hint when the module's source declares it.
inline constexpr std::array<std::string_view, 3> sealed_method_modules{"std.string", "std.slice",
                                                                       "std.option"};
struct SymbolReference {
    enum Kind {
        Local,
        Function,
        Method,
        Structure,
        Field,
        Enumeration,
        Variant,
        Constant,
        Module,
        Alias
    } kind = Local;
    std::string file;           // source path containing the identifier
    Span span;                  // identifier bytes at the use or declaration
    std::string target;         // defining source path
    Span declaration;           // defining identifier bytes
    std::string detail;         // rendered declaration for hover
    bool public_symbol = false; // declared `pub` (semantic tokens' `public` modifier)
};
// Completion probe (editor-tooling-r3.md D207): the editor re-analyzes its text with
// `probe_identifier` at the cursor; the first lookup of that name that fails in the root unit
// records what the checker knew there. Recording never changes checking.
inline constexpr std::string_view probe_identifier = "__crux_probe";
struct CompletionProbe {
    enum Kind {
        None,
        Scope,            // a plain name: locals, then the root unit's items, imports, keywords
        Member,           // `value.probe` or `value.probe()`: fields + receiver methods of `type`
        TypeMember,       // `Struct.probe`: methods of the structure `type`
        Module,           // `m::probe`: items of `module` (pub only when foreign)
        Variant,          // `Enum.probe`, `.probe` with an expected enum, match arms: `type`
        InitializerField, // `S { probe: ... }`: fields of the structure `type` not yet `given`
        Type,             // a type position; `module` set when module-qualified (`m::probe`)
    } kind = None;
    std::string type;   // structures / enumerations key ("module.Name") or the shown type
    std::string module; // Module / Type: the module whose items complete
    bool array = false; // Member on an array or slice: the builtin len() / slice()
    struct Local {
        std::string name, detail; // detail: `let x: T` / `var x: T`
    };
    std::vector<Local> locals;      // Scope: innermost first, shadowed names dropped
    std::vector<std::string> given; // InitializerField: fields already written
};
struct ResolutionIndex {
    std::vector<SymbolReference> references;
    bool probing = false; // set by the editor before checking a probe text
    CompletionProbe probe;
    // Body-scoped probe recheck (editor-r3d.md R3d.1, D259 / D270): set -> the root unit checks
    // only the function body containing this byte offset; its other bodies are skipped (a probe
    // reads none of their results). `probe_bodies_skipped` counts them.
    std::optional<size_t> probe_focus;
    size_t probe_bodies_skipped = 0;
};
std::string display_type(const Type& type);
// H9.2b (D-C69), L-7 slice 2 (checker.cpp): true when `t` can be a `std::dylib` symbol table (a
// `reflect c struct` of pub pointer-word fields), else false with the E0872 reason in `why`.
bool symbol_table_shape(const Program& program, const Type& t, std::string& why);
// L-7 slice 1 (checker.cpp): the std::reflect descriptor text of `reflect struct` `t`, else
// nullopt with the E0102 reason in `why`; reflect_kind = `t`'s FieldKind code.
std::optional<std::string> reflect_descriptor(const Program& program, const Type& t,
                                              std::string& why);
uint32_t reflect_kind(const Program& program, const Type& t);
// VG (G11): deterministic 128-bit BLAKE3 TypeId (hi, lo) and human type name of `t`.
std::pair<uint64_t, uint64_t> reflect_type_id(const Type& t);
std::pair<uint64_t, uint64_t> reflect_layout_id(const Program& program, const Type& t);
std::string reflect_type_name(const Type& t);
// DF.4a (E0208): how to end a value of `type`, which holds a linear value: names the first
// linear type inside it and its consumers (`; consume it by moving it, or with L.finish`).
std::string linear_consume_hint(const Program& program, const Type& type);
std::string display_function(const Function& function);
// c7 slice 5 (D737): the Program::conformance_homes / conformance_methods args text of interface
// `interface` for `self`: the written args, then each omitted one's default (`Self` = self).
std::string bound_arguments_text(const Interface& interface, const std::vector<Type>& written,
                                 const Type& self);
// Identifier spans of a '::'/'.'-joined path starting at `start` (a leading '.' is skipped).
std::vector<Span> path_spans(const std::string& text, size_t start, size_t end);
// Identifier path following `keyword` inside `within`, skipping comments and text literals.
std::vector<Span> keyword_path(const std::string& text, Span within, const std::string& keyword);
// Path of the file's module declaration: only when `module` is the first token, else empty.
std::vector<Span> module_declaration_path(const std::string& text);
// First identifier token equal to `name` inside `within`; empty span when absent.
Span identifier_span(const std::string& text, Span within, const std::string& name);
// Identifier immediately preceding `before`, separated by optional trivia and `separator`.
Span identifier_before(const std::string& text, size_t before, char separator);
// Identifier following `after`, separated by optional trivia and a '.' member access.
Span member_after(const std::string& text, size_t after);
// Declaration descriptions: `target`, `declaration` and `detail` are filled; the use site is not.
SymbolReference describe(const Unit& owner, const Function& function);
SymbolReference describe(const Unit& owner, const Structure& structure);
SymbolReference describe(const Unit& owner, const Structure& structure, const Field& field);
SymbolReference describe(const Unit& owner, const Enumeration& enumeration);
SymbolReference describe(const Unit& owner, const Enumeration& enumeration, size_t variant);
SymbolReference describe(const Unit& owner, const Constant& constant);
// `type Name = target;`: hover shows the spelling as written and, when it differs, the resolved
// type.
SymbolReference describe(const Unit& owner, const TypeAlias& alias);
SymbolReference describe_module(const Unit& owner);
// Records every declaration of one checked unit (names, fields, variants, parameters).
void index_declarations(const Program& program, size_t unit, ResolutionIndex& index);
// Resolves a type path exactly as the checker would inside `unit`; no diagnostics remain.
std::optional<SymbolReference> resolve_type_reference(Program& program, size_t unit,
                                                      const std::string& name);
// UA.2 / UA.5 (checker.cpp -> instances.cpp): shared meta reflection queries and constant cloning.
bool is_meta_record(const Program& program, const Type& type);
bool is_meta_enum(const Program& program, const Type& type);
std::string const_for_bound_miss(const Program& program, const GenericParam& param,
                                 const Type& field_type);
uint64_t meta_field_offset(const Program& program, const Type& type, size_t field_index);
struct MetaMethodEntry {
    const Function* fn = nullptr;
    size_t unit_index = 0;
    std::string short_name;
};
std::vector<MetaMethodEntry> meta_collect_methods(const Program& program,
                                                  const Structure& structure,
                                                  const std::string& site_module);
bool meta_field_visible(const Structure& structure, const Field& field,
                        const std::string& site_module);
bool meta_has_hidden(const Program& program, const Type& type, const std::string& site_module);
// UA2: the `link_name` of a block `static_assert` the checker deferred to its instances (an
// Expr::Boolean keeping args = {condition, message}); the instantiator folds it per instance.
inline constexpr std::string_view deferred_static_assert_mark = "crux.deferred_static_assert";
E clone_constant_expr(const Expr& e, Span span);
} // namespace crux
