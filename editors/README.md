# Crux editor support

Editor stage E1a (docs/Crux_Editor_Tooling_Requirements.md): syntax-only integrations. The
editors highlight, bracket-match and indent Crux code; they never decide whether code is valid
and contain no formatting or analysis logic. Language intelligence (diagnostics, navigation,
formatting) will come from the language server `crux lsp`, which both clients already know how
to start.

| Directory | What |
| --- | --- |
| `tree-sitter-crux/` | Tree-sitter grammar (error-tolerant), corpus tests, standard queries. Used by Zed; reusable by Neovim, Helix and others. |
| `zed/` | Zed extension: language config, Zed queries, Rust wasm shim that starts `crux lsp`. |
| `vscode/` | VS Code extension: TextMate grammar, language configuration, `vscode-languageclient` shim that starts `crux lsp`. |

## Install

### Zed

Install `editors/zed` as a dev extension (command palette -> `zed: install dev extension`).
The grammar is fetched from git at the commit pinned in `zed/extension.toml`; point its
`repository` at your clone first. Details: [zed/README.md](zed/README.md).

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

- `crux lsp` does not exist yet. Both extensions look for `crux` on PATH (VS Code:
  setting `crux.server.path`), warn once when it is missing or exits, and keep syntax
  features working. Diagnostics, go-to-definition, hover, formatting and semantic highlighting
  arrive with the server (later editor stages).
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
