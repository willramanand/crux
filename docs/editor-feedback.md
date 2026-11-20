# Editor feedback (user hands-on)

Real-use reports from the user's own sessions in Zed and VS Code. Each row: what was seen, where it goes, status.
Feeds the R3d "feels great" checklist. Planned features are not listed here (see ROADMAP R3b / R3c / R3d).

| Date | Editor | Report | Goes to | Status |
|---|---|---|---|---|
| 2026-11-20 | Zed | Dev extension installs but nothing changes: `[grammars.cx]` vs grammar `crux` -> wasm-ld `tree_sitter_cx` not found | fix 02ce471; guard check in R3b.8 | fixed |
| 2026-11-20 | both | Hover on `vortex_common::value()` in vortex-packer shows `module p_189b...::lib` (internal package id) | R3b.7b (`display_name`, resolution.cpp:42) | queued |
| 2026-11-20 | both | No type completion after `let x:` / `const X:` (struct fields + return types work) | R3b.7b (all type positions) | queued |

Overall (2026-11-20): VS Code looks good; Zed works after the fix; "very simple, looks good, feels okay" ->
goal "feels fantastic" (R3c + R3d).
