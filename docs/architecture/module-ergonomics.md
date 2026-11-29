# Module ergonomics: grouped imports, unused-import lint, `pub(pkg)`

Three small module-system features Rhift (and every multi-module Crux program) asked for.

## Problem

- Import headers ran long: `import std::collection::ArrayList; import std::collection::hash_map::Map; ...`, one
  line per item.
- Nothing reported imports that stopped being used; std and the compiler carried dozens.
- Visibility had only private (module) and `pub` (world), plus `pub(std)` for the shipped std. A library split
  over several modules had to make shared helpers `pub`, leaking them to every importer.

## Approach

- **D1104 grouped imports.** `[pub] import a::{X, b::Y as Z, c::{D, E},};` is a parse-time desugar: each leaf
  becomes the flat import of its full path, item spans per leaf, `pub` and `@target` copied onto every leaf.
  Resolution, collisions, visibility and re-export stay the flat rules. Empty group, glob, `as` on a group and
  `::` after `}` are `E0003`. Both parsers (C++ `src/parser.cpp`, Crux `compiler/src/syntax/grammar.cx`),
  fmt-cx layout and tree-sitter grammar accept it.
- **D1105 unused imports (W0922).** A `cruxc check --lint` / editor lint, never in builds. Text-based: a name is
  used when it appears as a word after the import header (comments, strings, inactive `@target` code included,
  so other targets keep their imports) and not right after `.`. Exempt: `pub import`, imports a method resolves
  through (D569 `T impl I;`), module imports of modules with `export` functions, synthesized imports. The LSP
  quick fix "Remove unused import" deletes a flat import line.
- **D1106 `pub(pkg)`.** Generalizes `pub(std)`: `Module::pkg_only` lists package-visible top-level names, and
  `Function::package_only` / `Field::package_only` mark methods and fields. `same_package(a, b)` compares units'
  `shipped_std` and `package_id` (a build without a source plan is one package). Import / qualified-path checks
  live in `src/modules.cpp` `symbol()` (mirrored in `compiler/src/names/resolve.cx` via a visibility word
  0/1/2); field and method checks reuse the checker's privacy sites (`package_hidden`,
  `foreign_package_only`). `pub import` of a `pub(pkg)` item is `E0111`. Enum payload fields refuse it (`E0003`).
  The interface dump (build-cache key) records `pkg_only` names and field `pkg` flags.

## File map

- `src/parser.cpp`, `src/crux.hpp`: grouped-import desugar, `pub(pkg)` parse, `pkg_only` lists, flags.
- `src/modules.cpp`, `src/checker.cpp`: `pub(pkg)` E0111 at import, qualified, field, literal, method sites.
- `src/lint.cpp`, `src/lsp/features_actions.cpp`: W0922 + quick fix.
- `compiler/src/syntax/grammar.cx`, `compiler/src/names/resolve.cx`, `src/frontend_cx/{ast_schema.hpp,resolve.cpp}`,
  `src/frontend_dump.cpp`, `compiler/src/abi.cx` (regenerated tags): Crux frontend parity.
- `tools/fmt-cx/layout.cx`, `editors/tree-sitter-crux/grammar.js` (+ `src/` regenerated), `editors/zed/extension.toml`.
- Docs: spec section 3 (modules / visibility), `docs/manual/10-modules.md`, `docs/manual/13-diagnostics.md`.

## Verification

- `tests/test_compiler.py`: `test_grouped_imports`, `test_unused_import_lint`, `test_package_visibility`
  (two-package source plan: same-package ok + run, cross-package import / qualified / field / method E0111,
  re-export E0111, payload E0003).
- `tests/test_lsp.py`: `test_code_action_remove_unused_import`.
- frontend_diff parse samples `import_groups.cx`, `import_group_err_*.cx`, `pub_pkg.cx`; fmt-cx layout snippets;
  tree-sitter corpus cases.
- `cruxc check --lint` over std / compiler / fmt-cx on windows-x64, linux-x64, macos-arm64: 0 W0922 after the
  cleanup commit (57 imports removed).

## Implementation notes

- The lint header must skip synthesized imports (`$io`, `__crux*`, empty spans), or every import looks unused.
- `@target`-gated imports come in os twins (`windows` / `posix`): removing one side's unused import means
  checking the other target too.
- Carries: no leak check for `pub(pkg)` types in `pub` signatures; enum payload `pub(pkg)` unsupported; the
  quick fix removes flat imports only (one leaf of a group is edited by hand).
