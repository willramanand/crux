# Crux formatting

`crux fmt` formats Crux source using the compiler's shared C++20 lexer/parser and syntax layout metadata. It does not resolve imports, check types, download dependencies, invoke `cruxc`/LLVM, run native recipes or build projects. It works with a standalone installed `crux` executable. The same `format_source` and `format_configuration` frontend APIs are available for future language-server formatting requests; there is no separate editor formatting implementation.

## Commands

```text
crux fmt
crux fmt --check
crux fmt src/main.cx src/library.cx
crux fmt src tests --check
crux fmt @changed-files.txt
crux fmt src/main.cx --check
crux fmt --stdin --stdin-filepath src/main.cx
crux fmt src/main.cx --config crux-fmt.toml --format json
```

Files are formatted in place, with no count cap. With no operand, `crux fmt` finds `crux.toml` upward from the current directory and formats the package's `source_root`, `tests/`, `examples/` and entry; outside a package it fails with FMT0001. A directory operand formats every `.cx` file below it. `@LIST` reads one path per line from a file (UTF-8 BOM, CR line ends and blank lines ignored; bounded like other metadata), for file sets longer than an OS command line. Relative paths in the list resolve against the current directory, not the list's directory. An unreadable list is FMT0002; a line holding a NUL byte or invalid UTF-8 is FMT0001 naming `@LIST:LINE`, and nothing is formatted. Walks skip hidden directories, `third_party`, `vendor`, the `build`, `build-release`, `build-linux` and `build-linux-release` output directories, symbolic links and special files; the package walk also skips nested packages. Naming the same file twice explicitly is an error; a file also reached through a directory is formatted once. `--stdin` (or `-`) reads UTF-8 source bytes and writes formatted bytes to stdout. It always requires `--stdin-filepath PATH`, a logical location for diagnostics and configuration discovery; the file need not exist and is never written in stdin mode. Standard streams use binary mode on Windows to preserve byte behavior.

`--check` never modifies files and reports files needing formatting on stderr. In stdin check mode stdout remains empty. Exit codes are 0 for success/already formatted, 1 for formatting differences in check mode, and 2 for syntax, unsupported-input, configuration or I/O errors. Missing arguments/unsupported options fail explicitly. `--help` prints usage.

`--format json` emits a project-tool envelope with `command: "fmt"`, `status` (`success`, `needs_formatting`, `error`), exit code and per-file `path`, `config`, `changed` and `written` fields. A successful non-check stdin report includes `formatted_source`. `changed` describes the proposed byte difference; `written` records actual file replacement. Syntax diagnostics retain compiler codes and original byte/line/column locations. Config/argument, I/O and unsafe-source failures use FMT0001, FMT0002 and FMT0003 respectively. Source/output limits may also report FMT0001. The compiler's full checking envelope is not substituted for a formatter report.

## Defaults and project configuration

The nearest ancestor `crux-fmt.toml`, starting at each logical source file's directory, supplies its complete configuration. If absent, defaults apply. The search continues to the filesystem root, does not merge ancestor settings and does not read/resolve `crux.toml` dependencies. `--config PATH` selects an explicit configuration relative to the invocation directory, without discovery. File, stdin and future editor calls share this discovery function. Discovery uses the logical path before resolving a file symlink; editing follows the existing symlink target.

The configuration is a standalone TOML document, bounded to 64 KiB, with these top-level settings:

```toml
indent_width = 4
use_tabs = false
line_width = 100
brace_style = "attached"
wrap = "width"
trailing_commas = "preserve"
newline = "auto"
```

| Setting | Accepted values |
| --- | --- |
| `indent_width` | Integer 1..16; also the visual width of an indentation tab |
| `use_tabs` | Boolean; one tab per indentation level when true |
| `line_width` | Integer 40..240; a preferred width, not a hard content limit |
| `brace_style` | `attached` or `next_line` for declaration/control/block bodies; initializer and payload braces stay attached |
| `wrap` | `width`, `preserve` or `always` for parameter, argument, initializer and named-payload lists |
| `trailing_commas` | `preserve` or `multiline`; the latter adds optional commas to nonempty multiline lists and enum declarations |
| `newline` | `auto`, `lf` or `crlf`: the line end written outside comments. `auto` (default) = the first line end outside block comments in the input, LF when there is none; a mixed file takes the first. An older `crux` rejects the key as unknown |

Missing settings use defaults. Invalid types/ranges, unknown keys/tables, malformed TOML and missing explicit configs are errors; no silent fallback occurs. General expression wrapping, comment reflow, import sorting and semantic refactoring are outside these settings. Width uses a conservative flat-list estimate; indivisible names/literals/comments and expressions may exceed it. `preserve` retains a list's existing single/multiline choice; `always` wraps nonempty supported lists. Existing trailing commas are retained in all modes, including mandatory match-arm commas. Added optional commas occur before trailing comments. Positional `ok`/`err` patterns and grouping parentheses are not argument lists.

Default style uses four spaces, attached body braces, one space around binary/assignment operators (wrapping `+%`, `-%`, `*%` and `+%=`, `-%=`, `*%=` included) and after colons/commas, compact reference/unary (unary `-%` included)/member/module syntax, multiline nonempty bodies and enum declarations, and padded inline initializers/payloads. It preserves at most one existing blank line between line-oriented items. Line ends outside comments become the `newline` setting (`\r\n` counts as one line end), so a CRLF file stays CRLF under `auto`; the `\r` of a CRLF end after a `//` comment is its terminator, not comment content. Block comment contents, including any embedded CRLF or LF, and trailing comment spaces are kept byte-for-byte. So is the content of a raw `"""` / `$"""` string (its line ends are part of the literal's bytes, D-C112), so `newline = "lf"` on a CRLF file leaves CRLF inside raw strings. The language server returns the same text, so formatting a CRLF document yields CRLF edits. UTF-8 BOM, numeric spelling, declaration/expression order, import order and aliases are preserved. Literals and comments are not rewritten to satisfy line width.

## Safety and supported syntax

Formatting currently accepts the shared parser's implemented syntax. It does not require semantic validity: unresolved types, absent imported modules, type errors and unsupported semantic operations can still be formatted if they parse safely. Built-in target annotations and their string arguments are supported; all conditions and inactive alternatives are retained, with one annotation per line. The formatter refuses incomplete/invalid syntax and parser-unsupported forms (including general text expressions, general generics, user-defined annotations and closures at this compiler stage). Refusal never offers recovered syntax as an edit. String/character expression formatting will expand with shared lexer/parser support; preserving accepted target string literals is not a claim that general text expressions work.

Before returning an edit, the engine reparses the result, compares logical tokens and interleaved comment bytes/order, allows only optional trailing-comma changes, and verifies that formatting the result again is identical. Parser layout distinguishes bodies, lists, grouping, prefix/suffix operators and generic delimiters without duplicating semantic resolution. Token spans plus optional trivia form a lossless source partition. Inputs and generated output are bounded to the per-file source limit (INT32_MAX - 1 bytes; line/column are 32-bit), and normal parser nesting limits apply.

All requested files are parsed/configured/validated before any file is changed. Syntax, configuration and formatting-resource failures leave the planned batch untouched. Changed files use checked, closed temporary output and atomic replacement on the same filesystem, preserve permissions and check that source bytes are still current. Unchanged files retain timestamps. Replacement is atomic per file; later I/O failures can leave earlier successful replacements in place, reported through `written`. No multi-file transaction, file lock or power-loss durability is claimed.

## Validation and editor status

`ctest --test-dir build -R formatter --output-on-failure` runs the formatter suite. Golden fixtures and integration cases cover style, comments/Unicode/BOM/CRLF, numeric spelling, import aliases/order, generic token splitting, configuration combinations/discovery, file/stdin parity, check mode, timestamps, batch refusal, malformed/unsupported syntax, resource limits and execution without a compiler/dependency build. Existing examples and deterministic whitespace variations exercise preservation and idempotence. Native parser tests verify source partitioning and logical token order.

The language server, document overlays, cancellation/version handling, editor grammars and Zed/VS Code packages remain unfinished. This formatter checkpoint does not satisfy the first usable editor milestone; that gate still requires real editing of a representative standard-library module in both editors with highlighting, formatting, diagnostics, hover and navigation working together. Eventual migration of the formatter to Crux, followed later by the server, remains backlog work with shared frontend infrastructure preserved.
