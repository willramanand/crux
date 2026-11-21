# Crux for VS Code

Syntax support for the Crux language plus a thin client for the Crux language server.

- `syntaxes/crux.tmLanguage.json`: TextMate grammar (highlighting only, no name resolution).
- `language-configuration.json`: `//` and `/* */` comments, brackets, auto-closing pairs,
  indentation and on-enter rules (`///` doc comments continue on Enter).
- `src/extension.ts`: starts `crux lsp` over stdio. All language logic lives in the server; the
  extension does no formatting or analysis of its own.

## Settings

| Setting | Default | Meaning |
| --- | --- | --- |
| `crux.server.path` | `crux` | `crux` executable; a bare name is looked up on `PATH`, a relative path is resolved against the first workspace folder. |
| `crux.server.enabled` | `true` | Start the language server. |
| `crux.inlayHints.bindingTypes` | `true` | Inferred type after a `let` / `var` written without one. |
| `crux.inlayHints.parameterNames` | `true` | Parameter names before call arguments (not when the argument is that name). |
| `crux.inlayHints.borrowSources` | `true` | Inferred `from p` on a borrow-returning signature without `from`. |
| `crux.inlayHints.moves` | `true` | `moved` after the value of each `move`. |
| `crux.codeLens.enabled` | `true` | `Run` above `fn main` (`Test` in a project's `tests/*.cx`). |

**Run / test** (D265): a `Run` lens sits above the free `fn main` of a file inside a project (the
nearest `crux.toml` above it); in one of the project's `tests/*.cx` programs it reads `Test`. The
lens runs `crux run` / `crux test` as a task in the project directory, with the `crux.server.path`
executable and no shell; **Crux: Run Project** / **Crux: Test Project** do the same for the
active file. Untrusted workspaces get no lens.

With the cursor on the `&` / `&mut` of a borrow, the editor's occurrence highlight marks the loan's
region: the borrow and every later read of a variable holding it.

The `crux.inlayHints.*` switches apply live (no restart); VS Code's `editor.inlayHints.enabled`
still turns all hints on or off.

If the executable is missing, or exits at once (a `crux` build without the `lsp` subcommand), the
extension warns once and keeps the syntax features. It never restarts the server in a loop; run
**Crux: Restart Language Server** after installing or fixing it.

Restricted Mode (untrusted workspace): syntax features only. The server is not started, and
`crux.server.path` / `crux.server.enabled` are taken from user settings only, so a workspace
cannot point the extension at its own executable.

## Build, test, package

Development needs node >= 23.6: `npm test` runs `test/check-runnables.mjs` on the TypeScript source
with node's built-in type stripping. The bundle itself targets node 20 (the runtime VS Code ships),
so the published extension does not need the newer node.

```sh
npm ci
npm run compile     # type-check (tsc --noEmit) + bundle to dist/extension.js (esbuild)
npm test            # corpus check + scope assertions, see below
npm run test:host   # real VS Code (downloaded to .vscode-test/, ~400 MB): activation + server failure paths
npm run package     # crux.vsix
code --install-extension crux.vsix
```

For development run `npm run watch` and start an Extension Development Host with
`code --extensionDevelopmentPath=<absolute path to editors/vscode>`.

## Grammar tests

- `test/check-grammar.mjs` tokenizes every `examples/**/*.cx`, `tests/formatter/*.cx` and
  `test/scopes/*.cx` (except `invalid*.cx`) and fails on `invalid.*` tokens, strings not
  closed on their line, block comments open at end of file, unscoped code characters, or a key
  scope (keywords, types, numbers, strings, annotations, ...) never produced.
  `python scripts/check-editor-grammars.py --vscode` (repository root) adds the accepted-program
  fixtures extracted from `tests/test_compiler.py` and `docs/*_cases.json`.
- `test/host/` launches a real VS Code with a workspace whose `crux.server.path` is missing,
  then one whose server exits at once, and requires the `.cx` language id, activation and
  exactly one warning in each case.
- `test/scopes/*.cx` are [vscode-tmgrammar-test](https://github.com/PanAeon/vscode-tmgrammar-test)
  assertion files: a `// ^^^ scope` line asserts the scope of the columns above it in the nearest
  preceding code line, `// <--- scope` starts at column 0.
