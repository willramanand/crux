# Diagnostic registry

The compiler uses diagnostic codes in source, editor actions and user documentation.
A code can appear in two manual rows, have no explanation, or mean several unrelated
things. A reference to an internal planning note leaves the reader with no action to take.

## Design

Keep each code, explanation and list of chapter numbers in `src/diagnostic_index.inc`.
Compile that file into the index used by the project tool and language server.
`scripts/gen_diagnostic_index.py` writes the chapter links and the table in chapter 13
from the same entries. Reject duplicate and malformed entries, missing codes, stale
outputs and links to missing chapters. Reserve numbers before introducing diagnostics.
Mark a reservation in the explanation and remove that designation when shipping the rule.

Check compiler and runtime literals in a fast CTest. Scan strings separately from
comments so implementation notes can still refer to design documents. Exercise
rendered closure diagnostics with a real compiler as an additional guard against
exposing generated names. Keep user input such as paths intact.

Separate argument count and generic capability errors from type mismatches.
Distinguish ambiguous borrow origins and borrowed generic arguments from actual
escapes. Use a formatter code for a formatting failure and the unsupported-feature
code for unimplemented partial moves. Update callers, editor actions, tests and
manual references with each change.

## Verification

Run the lint against the old sources, then require no matches. Use deliberate
duplicates, unregistered codes and historical diagnostics as negative controls.
Run the index tests, manual index coverage and examples for each changed code.
Check rendered text and JSON for the closure transfer case.
