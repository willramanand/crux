# Clynx (formerly Crux) editor support

Editor stages E1a / E1b (docs/archive/spec/Crux_Editor_Tooling_Requirements.md): the editors highlight,
bracket-match and indent Clynx (`.cx`) code from their own grammars; they never decide whether code is
valid and contain no formatting or analysis logic. Language intelligence comes from the language
server `clynx lsp` (with legacy `crux lsp` fallback), which both extensions start from PATH.

| Directory | What |
| --- | --- |
| `tree-sitter-crux/` | Tree-sitter grammar (error-tolerant), corpus tests, standard queries. Used by Zed; reusable by Neovim, Helix and others. |
| `zed/` | Zed extension: language config, Zed queries, Rust wasm shim that starts `crux lsp`. |
| `vscode/` | VS Code extension: TextMate grammar, language configuration, `vscode-languageclient` shim that starts `crux lsp`. |

## Install

### Zed

1. Put the `crux` toolchain on PATH (`crux lsp` must start from a shell in the project).
2. In `zed/extension.toml`, point `[grammars.crux] repository` at your clone as a `file://`
   URL. Keep `rev`.
3. Check the pinned commit exists in that clone: `git cat-file -t <rev>` prints `commit`.
4. Command palette -> `zed: install dev extension` -> select `editors/zed`. Zed clones the
   grammar at `rev`, compiles it to wasm and builds the Rust shim.
5. Open a `.cx` file; the status bar language says `Crux`. Errors: `zed: open log`.

Grammar `rev` rule: `rev` is a commit on `main` that contains the current
`editors/tree-sitter-crux`. After any grammar change, commit the grammar, then bump `rev` to
that commit in a follow-up commit (a commit cannot name itself), and re-pin whenever a merge,
squash or rebase rewrites the grammar commit (unreachable `rev` = Zed cannot load the grammar).
Zed loads the queries from the working tree but the grammar from `rev`, so a query using a
node or token newer than `rev` makes Zed drop the whole language ("Invalid node type"). The
`editor-manifests` ctest guards the grammar and server names and, via
`scripts/check_zed_grammar_pin.py`, fails when `rev`'s `src/node-types.json` lacks any node,
token or field the Zed queries use: grammar edits that the queries pick up require the `rev`
bump. Details:
[zed/README.md](zed/README.md).

### VS Code

```sh
cd editors/vscode
npm ci
npm run package                      # builds crux.vsix
code --install-extension crux.vsix
```

Details, including a development host and Restricted Mode behaviour:
[vscode/README.md](vscode/README.md).

## What works now

Language server (both editors, `crux lsp`): diagnostics while typing (several per file,
syntax errors included), hover with `///` docs, go to definition, completion (scope,
members, `module::`, variants, every type slot, call snippets), signature help, document
symbols, folding, smart select (selection ranges), formatting (`crux fmt` rules). Since R3c:
find references, document highlight, workspace symbols, rename (refused outside the
workspace folders), semantic tokens, inlay hints (types, parameter names, borrow sources;
settings `crux.inlayHints.*`), quick fixes (fill match arms, import, `let` -> `var`, make
`pub`, `from NAME`), auto-import completion and call hierarchy. Package names appear by name,
never as internal ids. Bounds and limitations: docs/LSP.md.

Grammars:

- `.cx` file association, syntax highlighting for current and planned syntax (modules,
  imports, `fn ... fails E`, `from` borrow clauses, structs, enums and `.variant` patterns,
  `match`, `if let`, ownership and reference types, optionals, `T*`, `T[N]` (constant length
  expressions), `[value; count]`, `type` aliases, `Slice<T>` / `SliceMut<T>`, generics,
  `@target::...` annotations, numeric literals with separators, hex/binary bodies, exponents
  and type suffixes, string escapes, `//`, `///` and `/* */` comments).
- Bracket matching, auto-closing pairs, comment toggling, indentation (4 spaces, attached
  braces per docs/FORMATTING.md).
- Zed only: outline / symbol list from tree-sitter (`outline.scm`).

## Pending

- Manual check of the R3c features in Zed and VS Code (sign-off checklist in `ROADMAP.md`);
  until then they are covered by protocol tests only.
- No download or auto-update of the server: both extensions look for `crux` on PATH (VS Code:
  setting `crux.server.path`), warn once when it is missing or exits, and keep syntax
  features working.
- Marketplace / extension-registry publishing, and a public git URL for the Zed grammar.

## Checks

```sh
cd editors/tree-sitter-crux && npm ci && npx tree-sitter test
cd editors/vscode && npm ci && npm test && npm run compile && npm run test:host
cd editors/zed && cargo build --target wasm32-wasip2 --release
python scripts/check-editor-grammars.py --vscode   # repository root
```

`check-editor-grammars.py` parses every example, formatter fixture and accepted-program fixture
extracted from `tests/test_compiler.py` / `docs/*_cases.json` with tree-sitter (any `ERROR` or
`MISSING` node fails), compiles every tree-sitter and Zed query, and with `--vscode` tokenizes
the same fixtures with the TextMate grammar. In-editor rendering is checked by hand.
