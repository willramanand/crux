# Crux for Zed

Syntax highlighting, bracket matching, auto-indent and outline for `.cx` files, from the
tree-sitter grammar in `editors/tree-sitter-crux`. When `crux` is on PATH the extension also
starts `crux lsp` (stdio) for language intelligence (docs/LSP.md). Without `crux` on PATH Zed
logs one "Crux language server unavailable" error and syntax features keep working.

## Install as a dev extension

Requirements: Rust installed through `rustup` (Zed builds the extension for `wasm32-wasip2`
and adds the target itself) and a local clone of this repository.

1. Point the grammar at your clone. In `extension.toml`, `[grammars.crux]` has
   `repository = "file:///C:/repos/cairn"`. Change it to your clone's absolute path as a
   `file://` URL (for example `file:///home/me/src/cairn`). Keep `rev` as is.
2. Make sure the commit named by `rev` exists in that clone (`git cat-file -t <rev>` prints
   `commit`). Fetch or check out the branch that contains it if not.
3. In Zed: command palette -> `zed: install dev extension` -> select this `editors/zed`
   directory. Zed fetches the grammar at `rev`, compiles it to wasm, and builds the Rust
   extension.
4. Open any `.cx` file. Check the language selector in the status bar says `Crux`.

After editing the extension, use `zed: rebuild dev extension` (or reinstall). Errors appear
in `zed: open log`.

## How the grammar is referenced

Zed only loads grammars from git: it clones `repository`, checks out `rev`, and compiles
`<path>/src/parser.c`. The grammar is in this repository, so:

- `rev` pins an exact commit that contains `editors/tree-sitter-crux`. After changing the
  grammar, commit it, then update `rev` to that commit in a follow-up commit (a commit cannot
  name itself). `python scripts/check_zed_grammar_pin.py` (ctest `editor-manifests`) fails
  when a query here uses a node, token or field the pinned grammar lacks.
- `rev` must stay reachable: squashing or rebasing the grammar commit away breaks the
  reference until `rev` is updated.
- `file://` paths are machine-specific. When the repository is published, set `repository`
  to its public git URL.

## Language server

The extension runs `crux lsp` found through `worktree.which("crux")` (the worktree's shell
PATH), with the shell environment. There is no download or auto-update; install the Crux
toolchain and put `crux` on PATH.

Inlay hints show when Zed's `inlay_hints.enabled` is on. Each kind has its own switch (all
`true` by default), applied live:

```json
"lsp": { "crux": { "settings": { "inlayHints": {
  "bindingTypes": true, "parameterNames": false, "borrowSources": true, "moves": true } } } }
```

`moves` shows `moved` after the value of each `move`. With the cursor on the `&` / `&mut` of a
borrow, Zed's symbol highlight marks the loan's region (the borrow and the later reads of a
variable holding it).

## Run / test

`languages/crux/runnables.scm` puts a run button beside the free `fn main` (tag `crux-main`);
`languages/crux/tasks.json` offers `crux run` and `crux test` for it, run from the file's
directory (`$ZED_DIRNAME`); `crux` searches upward from there for the nearest `crux.toml`, like the
VS Code lens, so a project nested inside the worktree works. Both use the `crux` on `PATH` (D265, D285).

## Build check (no Zed needed)

```sh
cargo build --target wasm32-wasip2 --release
python ../../scripts/check-editor-grammars.py   # also compiles the queries in languages/crux
```
