# Crux language server (`crux lsp`)

`crux lsp [--stdio]` is a stdio Language Server Protocol server inside the installed `crux` executable (editor stage E1b in `docs/archive/spec/Crux_Editor_Tooling_Requirements.md`). It reuses the compiler's C++ frontend: lexer, parser, module loader, target selection, checker and ownership analysis, plus the shared formatter. It never runs LLVM code generation, linking, dependency fetching, lock writing or native build recipes, and it writes no files.

Sources: `src/lsp/` (`transport` framing, `positions` + URIs, `documents` + analysis, `diagnostics`, `features_*` requests, `server` dispatch, `bounds.hpp` = every bound), `src/lsp_json.cpp` (bounded JSON), `src/resolution.cpp` plus the checker's optional `Program::resolutions` output (hover/definition index), and the `SourceProvider` overlay hook in `src/modules.cpp`. Tests: `tests/test_lsp.py` (CTest `lsp`).

## Capabilities

`crux capabilities --format json` lists `lsp` under `commands` and describes the server under `language_server`.

| Feature | Behavior |
| --- | --- |
| Lifecycle | `initialize`, `initialized`, `shutdown`, `exit`. Exit code 0 after `shutdown`, 1 otherwise. Requests before `initialize` get -32002. A second `initialize` and requests after `shutdown` get -32600. |
| Sync | `textDocumentSync.change = 2` (incremental); full-text changes are also accepted. `didOpen`, `didChange`, `didClose`, `didSave`. |
| Cancellation | `$/cancelRequest` is applied as soon as it arrives, ahead of queue order. A cancelled request is answered with -32800 and never also with a result. Cancellation is checked before and after the work, and a request waiting for an analysis stops waiting at once (the document's analysis keeps running for its diagnostics; a completion / signature probe stops). |
| Unknown methods | Requests get -32601. Notifications are ignored. |
| Diagnostics | `textDocument/publishDiagnostics` with `version`. Compiler errors are severity 1 with the compiler code (`E....`). |
| Document symbols | Hierarchical: module, then structs (fields, methods), enums (variants), functions and constants. Built from the current text's syntax tree only, so a text with recovered syntax errors still lists what parsed (a declaration that failed to parse is listed by name). A text that cannot be parsed keeps the outline of the last text that did; its ranges may trail the edit. |
| Hover | Rendered declaration (`fn` signature, `struct`, field `name: type`, enum, variant, `const`, `let`/`var` local with type, `module`). Covers locals, parameters, calls, methods, fields, struct initializers and field labels, enum variants, constants, type paths, module qualifiers and imported aliases. Other packages are spelled `package::module::Name` (D237; diagnostics keep `package::module.Name`, a mix open for user review). |
| Definition | Location of the defining identifier, across modules and packages. |
| References | `textDocument/references`: every site whose checker-resolved declaration is the one under the cursor (identity = defining file + declaration span, D247), so an `as` alias, its import segment and uses through it count, and two private functions of one name never mix. Sites come from the document's own analysis and the workspace index (below); `context.includeDeclaration` adds the declaration name. |
| Document highlight | `textDocument/documentHighlight`: the same identity within the document, from its own analysis (kind Text). On the `&` / `&mut` of a borrow: the loan region instead, the borrow plus every read of a holder that keeps the loan live (kind Read for `&`, Write for `&mut`), from the last full borrow check (D261, D282). |
| Workspace symbols | `workspace/symbol`: functions, methods, structs, fields, enums, variants, constants and type aliases declared in files under the workspace folders, as `SymbolInformation` with `containerName` (module, or `module::Type`). ASCII case-insensitive match; exact names first, then prefix, substring, subsequence (D248). |
| Rename | `textDocument/prepareRename` + `rename`: the references site set spelled like the cursor's name, as versioned `documentChanges` (open documents carry their version). At an `as` alias only the alias binding and its uses in that module change; renaming the declaration keeps alias spellings. Refused (-32803 + reason): keywords, non-identifiers, modules, declarations or edits outside the workspace folders and open documents, and a new name already spelled by another symbol in an affected file (a local: in its item) (D214, D250). |
| Semantic tokens | `textDocument/semanticTokens/full`, `full/delta`, `range`: resolved identifiers only (checker references + resolved type paths, import module prefixes, the receiver type of `fn T.m`; builtin types carry `defaultLibrary`, D369), legend = standard types (`namespace`, `type`, `struct`, `enum`, `enumMember`, `function`, `method`, `property`, `variable`) + modifiers `declaration`, `readonly`, `defaultLibrary`, `mutable`, `public`. Keywords, literals and comments stay with tree-sitter / TextMate. One resultId per document: a delta against the latest id answers one prefix / suffix edit; any other id answers the full stream; a range answers without an id (D220, D251). |
| Inlay hints | `textDocument/inlayHint` over a range, from the document's own analysis: `: T` after a binding written without a type, `name:` before call arguments (receiver skipped; none when the argument is the parameter's name), `from p` on a borrow-returning signature whose parameter source was inferred (a receiver source shows nothing). Switches `crux.inlayHints.bindingTypes` / `parameterNames` / `borrowSources` / `moves` (default `true`; `moves` = a `moved` hint, no kind, after the value of each `move`, from the last full borrow check) from `initializationOptions` and `workspace/didChangeConfiguration` (flat or nested under `crux`); a change sends `workspace/inlayHint/refresh` when the client supports it (D221, D252). |
| Code actions | `textDocument/codeAction`, `quickfix` kind only, each one versioned `WorkspaceEdit`, computed from the server's own diagnostics (the client's `context.diagnostics` is never read): E0310 fill missing match arms, E0100 import a workspace `pub` symbol (one action per candidate, <= 20), E0104 `let` -> `var`, E0111 make the declaration `pub` (only inside the workspace folders / open documents), E0204 `from NAME` per borrowed parameter (D215, D253, D254), E0108 `return` stub, E0101 start the editor's rename (client command), E0110 import the module, E0102 numeric `as` conversion (D278). |
| Type definition | `textDocument/typeDefinition`: the struct / enum a value's type names (through `&`, `own`, `?`, `Result`); a type name goes to its own declaration (D278). |
| Call hierarchy | `textDocument/prepareCallHierarchy`, `callHierarchy/incomingCalls` / `outgoingCalls`, from the workspace index only: a call is any non-declaration reference to a function / method inside another callable's extent (function values count, import segments do not). An item is re-resolved from its `uri` + `selectionRange.start` on every request; `data` is never read, and an item in a file outside the index answers `[]` (D254). |
| Workspace folders | `workspaceFolders` (else `rootUri` / `rootPath`) from `initialize`, plus `workspace/didChangeWorkspaceFolders`. |
| Formatting | `textDocument/formatting` and `rangeFormatting` call the shared `format_source` with `format_configuration` discovery, the same as `crux fmt`. |
| Signature help | Triggers `(` and `,` (retrigger `,`). The innermost call whose callee resolves to a function or method: label, one range per parameter (receiver excluded), `///` docs, `activeParameter` = commas before the cursor. Works inside unterminated and nested calls (one probe analysis); `null` in comments / strings or for an unknown callee. Hover also shows the `///` docs under the declaration (D234, D235). |
| Folding ranges | Multi-line brackets, block comments, runs of `//` / `///` lines, consecutive `import`s; from the text scan, so they work while the file does not parse (D236). |
| Selection ranges | Word / literal, then statement or argument, bracket interior, brackets, outward to the whole document; syntax only (D236). |
| Completion | Triggers `.` and `:`. The checker re-analyzes the text with the word at the cursor replaced by `__crux_probe` and records where that name failed to resolve: scope (locals and parameters, shadowing items; module items; imports; `module::` names; body keywords), members and methods of the receiver's type, `Type.` static members and variants, contextual `.variant`, initializer fields not yet given, every type slot (binding, parameter, field, return, `fails`, `as`, alias, generic arguments, `&` / `own` / `?`; D238). Another module's private items are hidden. Items carry kind, detail, `///` docs as Markdown and, when the client supports snippets, call snippets with parameter placeholders. A text that already contains `__crux_probe` gets scope completion only (editor-tooling-r3.md D207, D232, D233). Auto-import items (unqualified scope and type slots, non-empty prefix): workspace `pub` top-level items of other modules the scope does not offer, sorted last, with the import line as `additionalTextEdits` (or `m::x` when `m` is already imported whole) (D254, D255). |

### Hover and definition come from the checker

The checker records a use-site to declaration link at the points where it actually resolves a name, but only when `Program::resolutions` is set. Without it the compiler behaves exactly as before. Imported symbols and `module::` qualifiers resolve through the loader's real import identities and aliases, so `import a::B as C` makes `C` point at `B` in `a`. There is no text-based name search. Type paths in signatures and annotations use `resolve_type_reference`, which runs the checker's own type resolution and discards any diagnostics it would produce.

Checking stops at the first semantic error, because `Source::fail` throws. Links recorded before that point stay valid for the current text version. Names after the first error have no link, so hover and definition return `null` for them. Results from a previous text version are never reused for new positions: a failed analysis replaces the previous one instead of keeping the last good one.

### Formatting refusal

When the formatter refuses a document (syntax errors, unsupported syntax, a preservation check failure, or bad configuration), the server returns no edits and sends `window/showMessage` (type 2) with the reason. Range formatting formats the whole document once and returns only the changed lines. If any changed line falls outside the requested range, it returns no edit and a type 3 message that suggests document formatting.

## Position encoding

Compiler spans are UTF-8 byte offsets. The server negotiates `positionEncoding`:

- If the client lists `utf-8` in `general.positionEncodings`, it uses `utf-8`.
- Otherwise it uses `utf-16`, the LSP default. `utf-32` is never selected.

Translation is in one place (`LineIndex`). In UTF-16, a 4-byte UTF-8 scalar (non-BMP) counts 2 code units and every other scalar counts 1. Lines end at LF, CRLF or a lone CR. Line content excludes the terminator, so a character past the end clamps to just before `\r\n`. Positions inside a scalar round down to its start, and lines past the end clamp to the end of the document. Incremental edits use the same translation.

## Overlays and project context

Every open document is an overlay. The module loader asks the server's `SourceProvider` before every disk access, including existence checks, so unsaved text is used for imports and an open document is never read from disk. Paths are compared by a normalized key: `weakly_canonical`, generic separators, and lower case on Windows. A refused document (see Bounds) still shadows its file. Importers see an empty module, and the diagnostic on the import says that the module is open with analysis disabled.

Each analysis finds the nearest `crux.toml` above the file and resolves the project exactly like `crux check`: offline, with a local path graph, using the existing `crux.lock`. It never writes a lock and never fetches. The open file is analyzed as the root of the package whose source root contains it, so a non-entry module of a package works too. A project that needs preparation falls back to single-file analysis (module root = the file's directory), for example when dependencies exist without a lock, when the lock is stale, or when the manifest is invalid. In that case the server adds a severity 2 diagnostic with code `project-context` that explains why. A file outside every package source root is also analyzed standalone, with the same note.

The resolved project (package graph) is cached per manifest root. Each use re-checks the size and modification time of the root `crux.toml` and `crux.lock` and of every package manifest in the graph, and whether each package's entry, default entry candidates (`src/main.cx`, `src/lib.cx`) and legacy metadata files exist, so a changed manifest or lock, or a created default entry, is picked up even without file watchers; a resolution error is never cached. `textDocument/didSave` drops the whole cache, as does a `workspace/didChangeWatchedFiles` batch with any non-`.cx` path (or a malformed or oversized list); a batch of only `.cx` changes keeps it. The server registers watchers for `**/*.cx`, `**/crux.toml` and `**/crux.lock` on `initialized` when the client supports dynamic registration (editor-tooling-r3.md D239, D240).

A change to an open document marks every open document that loaded it (or whose last analysis failed before loading) for re-analysis. A watched `.cx` change does the same for its importers; any other watched change re-analyzes all open documents, as does `didSave`, which picks up disk changes to unopened files.

### Analysis worker

Analysis runs on one worker thread (D212, D240). The main thread keeps reading messages and answering requests that need no analysis. Each job is an immutable snapshot of the open documents. Edits to the active document start an analysis at once; importers that must rerun because of it wait 200 ms (debounce). A newer edit cancels the running analysis of that document; it stops at the next module load or declaration. An edit also cancels a running background analysis of another document (an importer restaled by some other change), which runs again after it. A request on a document waits for that document's current analysis; a job for another document in the way is cancelled and rerun later.

### Workspace index

With workspace folders the worker also builds a workspace index (editor-tooling-r3.md R3c.3, D245-D249): the folders are scanned (hidden directories and symbolic links skipped, no file count cap, cancellable); every package of a `crux.toml` found there whose source root lies inside a folder gets one program entered by a synthetic module (`__crux_workspace__.cx`, never read from disk) that imports each `.cx` file under that source root; a `.cx` file outside any manifest directory joins a standalone root derived from its `module` declaration. An import that fails (a syntax error in the file, a name that does not match its path) is dropped and the rest is still indexed. Open documents count with their editor text. The index is rebuilt in the background 200 ms after the last change it reads (an edit, a watched-file event, `didSave`, a target or folder change) once the open documents are analyzed; an edit cancels a running build. A request uses an index only when it was built at the current change generation with every open document at its current version (D246), and otherwise waits for the rebuild (cancellable, like any analysis wait).

### Errors in other modules

A diagnostic inside an imported module is shown in the importing document on the `import` that reaches it, prefixed with `in FILE:LINE:COL:`, with `relatedInformation` pointing at the real location.

### Error codes (D264)

A diagnostic whose code is in the manual's code index (chapter 13; `crux explain CODE` prints the same row) carries `codeDescription.href`: a `file://` URI of the chapter section that shows the code in the repository's `docs/manual` (nearest ancestor of the file that has `docs/manual/13-diagnostics.md`; no such directory, no link). Hovering the error's range shows the explain text (code, meaning, manual chapter links), after the symbol's own hover when a name sits under the error.

## Versions and stale results

- A `didChange` whose version is not newer than the stored version is ignored and logged to stderr.
- Queued `didChange` notifications are applied before a new analysis starts, and each one cancels the running analysis of its document (and a running background analysis of another document), so a burst of edits produces one finished analysis of the newest text.
- After an analysis, the server checks the inbox again. If a newer change for that document is already queued, the result is not published.
- `publishDiagnostics` is never sent for a version older than one already published.
- `didClose` publishes an empty diagnostic list without a version.

## Inactive `@target` ranges

Declarations excluded by built-in target selection for the configured target are published as diagnostics:

```
severity 4 (Hint), tags [1] (Unnecessary), code "inactive-target",
message "inactive for target '<name>'"
```

Editors render these ranges faded. No custom notification is used.

## Target configuration

The target defaults to the host profile. To select another `TARGETS.md` profile (`windows-x64`, `linux-x64`, `macos-arm64`, and so on), set it in `initializationOptions` or in `workspace/didChangeConfiguration` `settings`, using any of these forms:

- `{"crux": {"target": "linux-x64"}}`
- `{"crux.target": "linux-x64"}`
- `{"target": "linux-x64"}`

A change re-analyzes all open documents. Settings that do not contain the key keep the current target. An empty string selects the host. An unknown profile keeps the current target and sends a type 1 `showMessage`. Analysis is cross-target checking only; whether a native build route exists is not reported.

## Bounds

All client input is untrusted. A framing error is fatal: the server logs to stderr and exits with code 2. Every other bound rejects one message or one document and the server keeps running.

| Bound | Limit | Effect |
| --- | --- | --- |
| Message body (`Content-Length`) | 16 MiB | fatal |
| Header section | 8192 bytes | fatal |
| Missing, duplicate, non-decimal or over-12-digit `Content-Length`; header line without `:` | — | fatal |
| JSON nesting depth | 64 | -32700 parse error, id `null` |
| JSON string | 8 MiB decoded | -32700 |
| JSON array elements | 100000 | -32700 |
| JSON object members | 4096 | -32700 |
| JSON values per message | 1000000 | -32700 |
| Number lexeme | 64 bytes | -32700 |
| Invalid UTF-8, lone surrogate escapes, control characters in strings, trailing data | — | -32700 |
| Request id other than integer or string | — | -32600 |
| Document text | 4 MiB, the frontend source limit | document refused |
| Diagnostics per document | 1000 errors | the rest dropped, one `E0002` note appended |
| Open documents | 256 | `didOpen` rejected with a type 1 `showMessage`; requests on it get -32602 |
| Total open text | 64 MiB | document refused |
| Edits in one `didChange` | 1024 | document refused |
| Queued unread input | 64 MiB | the reader thread blocks (backpressure) |
| Remembered cancellations | 4096 | oldest forgotten |
| `didChangeWatchedFiles` changes per notification | 10000 | more (or a malformed list) re-analyzes every open document |
| Request params (per-method schema in the request table, `src/lsp/server.cpp`): `textDocument.uri` string; `position` / `range` ends `{line, character}` integers 0 .. 2^31 - 1 | — | -32602 before the handler runs |
| Unknown method name echoed in the -32601 message | 128 bytes (UTF-8 boundary) | cut + `...` |
| `documentSymbol` result | 1000 nodes (preorder, module root included) | cut + type 2 `showMessage` |
| `hover` text | 64 KiB | cut on a UTF-8 boundary + a note inside the block |
| `completion` result | 1000 items | prefix matches kept first, `isIncomplete: true` |
| `completion` `///` docs per item | 4096 bytes (UTF-8 boundary) | cut + `...` |
| Probe analyses per completion request | 3 | first attempt that records a probe wins |
| Probe analyses per `signatureHelp` request | 1 (0 for a complete call) | `null` when the callee does not resolve |
| `signatureHelp` label | 64 KiB | cut on a UTF-8 boundary + `...`, later parameters dropped |
| `foldingRange` result | 5000 ranges | first in line order + type 2 `showMessage` |
| `selectionRange` positions per request | 256 | -32602 |
| `selectionRange` levels per position | 64 | outermost levels dropped except the whole document |
| Text scan (folding / selection / signature) | 2M items | scan stops, features answer on what was scanned |
| `references` / `documentHighlight` result | 100000 locations (by file, then position) | cut + type 2 `showMessage` |
| `workspace/symbol` query | 256 bytes; must be a string | -32602 |
| `workspace/symbol` result | 1000 symbols (best rank first) | cut + type 2 `showMessage` |
| Workspace folders | 64 | the first ones indexed + type 2 `showMessage` |
| `rename` newName | 256 bytes; must be a string | -32602 |
| `rename` edits | 100000 | refused whole (-32803) |
| semantic tokens per answer | 200000 | cut + `window/showMessage` |
| inlay hints per answer | 5000 | cut + `window/showMessage` |
| E0100 import candidates per code action request | 20 | the rest not offered |
| auto-import completion items | 50 | the rest not offered |
| call hierarchy entries per answer | 1000 | cut |

All bounds live in `src/lsp/bounds.hpp`. Test-only requests (`crux/stats`: deterministic work counters `finished_analyses` (every finished non-probe job), `full_analyses` / `incremental_analyses` (of those with a result), `units_rechecked`, `fallbacks` {reason: count}, `interned_type_name_bytes`, `analyses_started`, `cancelled_analyses`, `project_resolutions`, `analysis_holds`, `analyzing` (a job is on the worker), `position_indexes`, `truncated_responses`, `probe_analyses`, `probe_hits`, `workspace_builds` / `cancelled_workspace_builds`, `workspace_holds` (D345), `workspace_programs` / `workspace_files` (latest build), `workspace_fresh`, `requests` per method, open / analyzed documents, open bytes; `crux/dumpAnalysis {textDocument, full?}`: the document's analysis as comparable state plus `incremental`, `units_checked`, `fallback`, with `full` a detached full analysis of the current text, editor-tooling-r3.md D244) answer only when `initializationOptions` sets `crux.testing: true` (or `{"crux": {"testing": true}}`); otherwise -32601 (editor-tooling-r3.md D216).

A refused document gets one error diagnostic (`E0002`) and a type 1 `showMessage`, and its requests return `null`. A full-text `didChange` within the limits restores it; incremental edits cannot. The frontend's own limits (16 MiB of loaded modules per program, nesting and expression-tree depth 256) apply unchanged and surface as `E0002` diagnostics.

### Security review 2 (R3c.8)

Reviewed for the R3c request types (references, highlight, workspace symbols, rename, semantic tokens, inlay hints, code actions, auto-import, call hierarchy) and the workspace scan:

- Every new method has a param schema in the request table (InvalidParams before the handler) and a response cap (table above). Client-sent `diagnostics`, `data` and `previousResultId` are never trusted: code actions re-derive diagnostics, call hierarchy re-resolves the item, an unknown token resultId answers the full stream.
- Workspace scan: only the folders `initialize` / `didChangeWorkspaceFolders` name (<= 64); hidden directories and symbolic links (and Windows junctions) are skipped, so the walk never leaves a folder (test `test_workspace_scan_never_follows_links_out_of_the_folder`). File count and on-disk file size are not capped (D213, D258): files under the folders are the user's own, as trusted as for `crux build`; the frontend's 16 MiB-per-program module limit still applies, and the build is cancellable per entry.
- Rename and the E0111 action edit only open documents and files under the workspace folders (prefix-safe path match); a rename over 100000 edits is refused whole.
- `tests/fuzz/fuzz_lsp.cpp` (libFuzzer, Linux; ctest `fuzz-replay-lsp` replays the committed corpus `tests/fuzz/lsp/` everywhere) drives whole server sessions: raw framed byte streams and decoded edit / request sequences over every request type, forged hierarchy items and cancels included. An internal-error response or a worker exception counts as a crash.

### Security review 3 (R3d phase end)

Reviewed for the R3d request paths (typeDefinition, diagnostic hover / codeDescription, systems hover, `moved` hints, loan-region highlight) and the editor run / test surface:

- `textDocument/typeDefinition` has a param schema in the request table and answers at most one location; the type is read from the server's own hover detail, never from client text.
- Diagnostic hover and `codeDescription` look codes up in the generated index from the server's own diagnostics (no client-sent code). `crux explain CODE` takes caller input: a code over 16 characters is unknown without a copy and the unknown-code message echoes at most 16 characters (test `test_long_argument_is_unknown_and_echo_is_bounded`).
- Loan-region highlight and `moved` hints read the borrow facts of the last full check; highlight answers at most `max_references` ranges (table above), hints stay under the inlay hint cap. Hover / highlight on a document over the size limit is refused like every request (`test_document_bounds`).
- `CRUX_INTERNAL_BORROW_FACTS=<file>` is a test-only dump written by the local compiler process to a path from its own environment (as trusted as the command line); the LSP never sets it.
- Run / test lives in the editors, not the server (D265: no `workspace/executeCommand`). VS Code runs `crux run` / `crux test` as a process task (no shell) only in a trusted workspace and only in a directory that holds `crux.toml` (a command argument is checked, not trusted); the lens scan skips documents over 8 MiB. Zed tasks are fixed argv with `$ZED_WORKTREE_ROOT` as cwd.

## Limitations

- Semantic checking recovers per declaration (D222): each function, struct, constant or alias reports its first error, later errors inside the same declaration wait for the next analysis, and uses of a declaration that failed stay silent. Statement-level semantic recovery comes with R4 (D201). The parser recovers at statement level, so several syntax errors can appear together.
- Analysis runs on one worker thread, and a request on a document waits for that document's analysis. An edit that keeps the document's module name and imports, with every imported file unchanged, re-checks only the document against its previous analysis's imports (root recheck, D241); anything the rules cannot prove equal to a full analysis (an import or input that changed, another target or project, a result shape another module would create, a budget) runs the full analysis instead and records the reason (`fallbacks`). Cancellation is cooperative and checked between module loads and declarations, so one very large function delays it.
- The workspace index is rebuilt whole after any change it reads (no per-file reuse yet), so the first references / workspace symbol request after an edit waits for that rebuild; without file watchers (or `didSave`) a file changed on disk outside the editor is seen only after the next change. A file that does not parse, or whose `module` name does not match its path, is left out of the index (its own document still answers from its analysis). Signature help, folding and selection ranges work on text that does not parse (tolerant text scan); signature help needs the callee to resolve (a function / method, not a call through a value). Completion and signature-help probes re-check only the document against the previous probe (D256); at 100k lines completion p95 (~100 ms) and signature help (~26 ms) stay over the D209 budget (D257, R3d latency step).
- At the R3c phase end the whole CTest suite passes on Windows x64 Debug; `fuzz_lsp` ran 15 min on Linux x64 (WSL Ubuntu, clang 23, ASan + UBSan) with 0 crashes. Linux Debug / TSan reruns and 1 h fuzz runs per host are HX1 (`docs/hardening-debt.md`). Code actions, call hierarchy, rename, semantic tokens and inlay hints are unvalidated in real editors until the R3c sign-off.
- At the R3b phase end the whole CTest suite, `tests/test_lsp.py` included, passes on Windows x64 Debug, Linux x64 Debug and Linux x64 TSan (WSL Ubuntu, clang 23). macOS is unvalidated.
- Only `file:` URIs are supported. On Windows the frontend keeps narrow (code-page) paths, so a path containing characters outside the active code page gets an `E9000` diagnostic instead of analysis.
- Recovered syntax errors in the open document no longer stop analysis: what parsed is type-checked, so hover and definition keep working in the other functions (a function whose body needed a resync is not checked; a declaration that failed to parse stays as a silent placeholder). A syntax error in an imported file, or a text with no syntax tree, still stops the analysis. There is no last-good-analysis fallback for hover and definition: they return `null` then, because old positions are never reused (only the document outline is kept).
- Requirements for the editor packages (`editors/`) and acceptance in real editors are tracked separately. Protocol tests alone do not pass the E1a/E1b milestone.

## Status (E1b)

Implemented (R3b phase end, 0.3.16): transport with bounds, lifecycle, sync, overlays, project context, diagnostics with versions (per-declaration recovery, syntax-tolerant analysis), inactive ranges, target configuration, document symbols, hover, definition, formatting and range formatting, completion, signature help, folding and selection ranges. Package names are always spelled by name, never as internal `p_<hash>` identities (D237). Protocol acceptance is covered by `tests/test_lsp.py`. 

Implemented (R3c phase end, 0.3.18): analysis worker with cooperative cancel, root-unit recheck (D241), workspace index, `workspace/symbol`, references, document highlight, rename, semantic tokens (full / delta / range), inlay hints, code actions, auto-import completion, call hierarchy, probe recheck (D256). Not yet done: the manual checks in Zed and VS Code (R3b and R3c sign-off checklists in `ROADMAP.md`).

Implemented (R3d phase end, 0.3.19, extensions 0.4.0): probe latency work (D270-D273), `crux explain` + diagnostic hover / codeDescription (D263, D264), `pkg::mod::Name` diagnostics (D266), JSON `partial` (D267), quick fixes for E0108 / E0101 / E0110 / E0102 and `typeDefinition` (D278), systems hover (D262, D280), borrow facts seam (D260, D281), `moved` hints + loan-region highlight (D282, D283), run / test code lens (VS Code) + Zed runnables / tasks (D265), polish checklist tests (D268). DAP (step 8) waits for H1.3. Manual checks: R3d sign-off in `ROADMAP.md`.
