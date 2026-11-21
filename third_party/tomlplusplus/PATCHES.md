# Local patches to toml++ 3.4.0 (`toml.hpp`)

Each patch is marked `crux patch (... #n)` in `toml.hpp`. Re-apply (or drop, when upstream has the
fix) on every toml++ update. License unchanged (MIT, `LICENSE`).

1. `parser::parse_key`: removed `TOML_ASSERT_ASSUME(is_bare_key_character(*cp) ||
   is_string_delimiter(*cp))`. `parse_table_header` calls `parse_key` on whatever follows `[` or
   `[[`, so a header such as `[[[` or `[[=]]` broke the assumption: Debug hit a CRT assert (modal
   dialog on Windows, the process hangs), Release ran under `__assume` (undefined behaviour).
   The key loop already reports any non-key character as a `parse_error`. Guarded by
   `tests/fuzz/toml/` (replayed by `test_project.py`
   `test_malformed_toml_replay_is_a_named_diagnostic`). Found in R6a (2026-11).
