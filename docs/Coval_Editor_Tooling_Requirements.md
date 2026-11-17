# Coval editor tooling milestone

Approved from the user's 16 November 2026 instructions. First-class Zed and VS Code support is early development work alongside the compiler and standard library. It does not wait for full v0 or complete LSP coverage, and compiler development continues alongside it.

## Extend the existing implementation

The formatter and language server start in C++20, the compiler's existing implementation language. Reuse the shared frontend for parsing, names, types and diagnostics. There must be no second semantic implementation in an editor extension or in the server. Extensions stay thin and use each editor's required integration technology. Syntax grammars recognize syntax; compiler services own semantic meaning.

Initial inspection on 16 November found the CMake `coval_frontend` static library already shared by native `coval` and `covalc`. It owns source handling, lexing/parsing, module loading, checking, borrowing and lowering. Existing `.clang-format` and `.clang-tidy` configure C++ source quality, not Coval source formatting. At that inspection `coval fmt` was reserved/unsupported and no language server, Tree-sitter package or VS Code extension existed to replace. The subsequent formatter checkpoint implements `coval fmt` and shared frontend formatting/configuration APIs; `FORMATTING.md` documents actual syntax coverage and limitations. Editor integrations remain unfinished.

The source object retains original UTF-8 bytes and token spans. Shared lexing now optionally retains trivia, and parsing optionally emits logical token/layout information for the formatter without changing compiler semantics. Do not build a disconnected formatter parser. Module loading currently reads imported sources from disk; shared analysis still needs a source-provider/overlay boundary for unsaved documents. Preserve working compiler/project commands and source-plan/package/privacy rules while extending these APIs.

Backlog: eventual migration to Coval, formatter first and language server later. Preserve shared compiler infrastructure and behavior during any migration; self-hosting is not a prerequisite for editor support.

## One formatting engine

Use one engine for `coval fmt` and editor formatting requests. Formatting runs without type checking, dependency acquisition or native builds. It is separate from semantic refactoring and import reordering; never reorder side-effecting expressions or declarations as formatting.

Document the actual default style and supported configuration. Default style: four spaces, no tabs, preferred width 100, attached braces, and a bounded set of wrapping/trailing-comma policies. Project settings cover indentation width, tabs/spaces, preferred line width, brace placement and bounded wrapping/trailing-comma preferences. The first formatter implementation freezes the `coval-fmt.toml` schema and CLI flags in `FORMATTING.md`, reusing the vendored TOML implementation. Reject unsupported/invalid settings clearly.

Provide file operation, standard input, a CI check mode and identical configuration discovery across CLI/editor requests. Standard input must have an explicit logical file context when project discovery depends on its location. Formatting preserves comments, literal spelling/content and source meaning. Output must be deterministic and idempotent. Preferred width does not authorize changing literal contents.

Incomplete, malformed or unsupported syntax must be handled safely. Refusing an unsafe edit is acceptable; silently changing broken code into a different program is not. Report the actual supported formatting range and preserve original input when no safe edit can be established.

## Incremental editor delivery

| Stage | Required capability |
| --- | --- |
| E0 | Shared trivia/source preservation, source overlays and formatter infrastructure; documented defaults/configuration and CLI check/stdin/file paths |
| E1a | Zed Tree-sitter support and VS Code syntax grammar; `.coval` association, comments, indentation and brackets |
| E1b | Compiler-backed diagnostics, document symbols, hover and go-to-definition; one formatter shared by CLI and editor |
| E2 | Scope-aware completion, member and `module::` completion, signature help and documentation |
| E3 | References, symbol-aware rename, semantic highlighting and selected code actions |

E0/E1a may advance together. The first usable milestone combines E1a/E1b: comfortably edit a representative standard-library module in both Zed and VS Code, with highlighting, formatting, diagnostics, hover and navigation working together. Do not call this milestone passed from protocol tests alone when an editor integration has not been exercised.

Support unsaved documents and incomplete code. Requests use the compiler's parsing/recovery and checked information where available; incomplete text must never become executable output. Implement cancellation and document-version checks so stale analysis cannot overwrite diagnostics for newer text. Reuse analysis where possible. Normal editor requests must not invoke LLVM code generation or a full project rebuild, fetch dependencies or run native build recipes.

Compiler locations remain UTF-8 byte spans. The server must explicitly translate to/from its negotiated LSP position encoding, including non-ASCII text, non-BMP characters and CRLF. Extensions must not guess offsets independently.

The standard library uses the public `std` root. Grammars and the shared formatter preserve explicit module/symbol imports and `as` aliases. Compiler-backed completion, hover, navigation and rename must use imported-symbol identities and alias bindings, including same-scope collision diagnostics, nested shadowing, cross-module `pub` privacy and absence of implicit re-exports. Reuse shared import records; do not invent extension-side name searching. `Coval_Std_Imports_Amendment.md` is the corresponding language amendment.

Built-in target conditions are independent of general user annotations. The server must use the configured compilation target from the shared target model, identify inactive source ranges and invalidate cached target-dependent analysis on configuration changes. Formatter and grammars preserve all target alternatives. `Coval_Target_Platform_Requirements.md` records this amendment; native host execution and cross-target analysis must remain distinct in editor reporting.

## Validation and reporting

Formatter fixtures cover comments, literal preservation, Unicode, malformed/incomplete text, every supported configuration, discovery, stdin/file parity, CI status, determinism and idempotence. Include rejection/no-change cases for edits that cannot safely preserve syntax.

Language-server integration tests cover framing/lifecycle, unsaved edits, cancellation, stale result rejection, Unicode positions, incomplete syntax and cross-module symbols. Test privacy and declared imports using shared resolution. Verify that ordinary requests avoid backend/native execution and network dependency acquisition.

Exercise the representative module in both editors. Report working capabilities, installation instructions, actual validation results and remaining limitations. Missing editors, unavailable platforms and unimplemented features are explicitly unvalidated/unsupported, never passes. Full completion of E2/E3 is not a prerequisite for continuing compiler or standard-library work.
