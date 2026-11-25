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
2. `impl::is_non_ascii_horizontal_whitespace`: the generated switch's `default` was
   `TOML_UNREACHABLE`, but block 0x3F (U+FB76..U+FEFF) has its bit clear in the early-out mask, so
   any of U+FB76..U+FEFE (e.g. the bytes `EF BB BB`) reached it: undefined behaviour in every
   build (UBSan: "execution reached an unreachable program point"). `default` now returns false;
   only U+FEFF is whitespace in that block and it is tested before the switch. Every code point
   through the generated classifiers is clean under UBSan after the patch. Guarded by
   `tests/fuzz/toml/` seed `refuse-fb76-block-char` (replayed by `fuzz-replay-config` and
   `test_project.py`). Found by `crux-fuzz-config` in HX1.7 (2026-11).
3. `parser::parse_array`: a `}` where an array element starts (`e=[}`) reached `parse_value`,
   whose `TOML_ASSERT_ASSUME(!is_value_terminator(*cp))` fired: a fail-fast exit in Debug,
   `__assume` (undefined behaviour) in Release. The element branch now reports "expected value
   or closing ']'" for any value terminator, as `parse_key_value` already does after `=`.
   Guarded by `tests/fuzz/toml/` seed `refuse-array-close-brace`. Found by `crux-fuzz-config` in
   HX1.7 (2026-11).
4. `parser::parse_value` (the `scan` lambda): a date followed by a space and one digit (`v=3333-02-84 2`
   then a newline) made the date-time rescan call `scan()` on the terminator after the digit, where
   `TOML_ASSERT_ASSUME(!is_value_terminator(*cp))` fired (fail-fast in Debug, `__assume` in
   Release). `scan()` now returns at a terminator, as it already does at end of input; the value then
   fails as an invalid date-time. Guarded by `tests/fuzz/toml/` seed `refuse-date-space-digit`.
   Found by `crux-fuzz-config` in HX1.7 (2026-11).
