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

## Implementation notes

The registry already included E0001 through E0004 before this change. The registry
test now requires them, checks the destructor code and guards the four reservations.
After editing an entry, run `python -I scripts/gen_diagnostic_index.py`. The generator
updates chapter 13 and `src/diagnostic_chapters.inc`. The diagnostic index test
verifies both outputs.

The first literal scan found 62 references in compiler and runtime sources. The
test also checks registry explanations, where E0901 still mentioned internal
milestones. It skips comments, accepts compiler tokens used to construct names
and preserves the published capability keys in the driver. The expression checker,
generic argument checks, instantiation diagnostics and lints use the checked program
to render closure locations, including those nested inside generic types. A field path
can identify the captured variable without exposing the generated environment name.
Reflection, annotation values and lookup keys retain their ordinary spelling.
Rendering acts on types and leaves user paths intact.

## Migrating diagnostic consumers

Tools that match a code should update these cases. The language rules stay the same.

| Previous | Current | When |
| --- | --- | --- |
| E0102 | E0126 | A linear argument needs a generic parameter that admits linear types |
| E0102 | E0127 | A builtin call has the wrong number of value or type arguments |
| E0204 | E0212 | Several inputs could supply a returned borrow and the signature needs an explicit source |
| E0204 | E0213 | A borrowed argument needs a generic parameter that admits borrowed types |
| E0902 | E0901 | A partial move is unimplemented, such as moving a field out through an owning handle |
| E0902 | F0001 | The formatter cannot verify its output and leaves the source unchanged |

Type mismatches, ordinary function call counts and unsatisfied Copy bounds keep E0102. An invalid explicit source,
an escaping borrow and a borrowed closure that could outlive its frame through
Transfer keep E0204. The editor offers a choice of sources for E0212.
E0206 still covers using a partly moved value and moving a field out of a value
with a destructor. E0902 still reports limits of ownership analysis. The formatter
code is recognized by the diagnostic schema and by both formatting engines.
