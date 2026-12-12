# Why a module summary misses

A module summary lets the compiler skip checks for plain function bodies.
Looking up the previous summary and deciding whether to write the next one
are separate decisions. An edit can miss the previous summary and still
produce a valid replacement.

Use `crux build --timings timings.json --explain-cache` to collect both
decisions. For example, an unchanged module with a generic call can report

```text
[cache] summary cat lookup=prediction_miss collection=tainted first_effect=generic_call function=f
```

This build found no matching prediction for `cat`. Checking `f` recorded
a generic call. A later build that skipped the body would lose that call,
so the compiler left the module out of the next summary.

## Counting work

`counters.units_tainted` counts distinct modules whose plain bodies reported
a diagnostic or had a program-wide effect. `counters.fns_tainted` counts the
distinct functions responsible. Calling a generic function twice in one
body counts that body once. Two such bodies in one module count as one
module and two functions.

The top-level `summary` object separates `user` from `std` using the compiler's
shipped-library marker. Both groups include the two totals and the following
histograms. Missing keys in a histogram mean zero.

| Histogram | Meaning |
| --- | --- |
| `lookup` | One outcome per module. A successful local or global std lookup supersedes earlier misses. |
| `collection` | One outcome per module when collecting the local summary. |
| `excluded_fns` | Individual functions left out in modules that reached function selection. The compiler skips that selection for a tainted module. |
| `units_by_effect` | Distinct modules for each effect. |
| `fns_by_effect` | Distinct functions for each effect. |

A function can contribute to several effect categories. Adding those
categories can exceed the distinct count. An empty `summary` object means
the build did not run summary collection, as on a no-op hit or a daemon
build that reused a checked program.

The benchmark script's `--crux-counters` flag saves the `summary` and
`counters` arrays in the same sample order. An older compiler that only
reports counters contributes a null summary.

## Reading the outcomes

The lookup outcomes `missing_file` and `invalid_file` distinguish an absent
local file from an existing summary the compiler could not read or verify.
An existing local file with an absent or invalid size sidecar is invalid.
`prediction_miss` means no matching key. A matching entry can still fail
with `function_mismatch` or `dependency_miss`. The successes are `local_hit`
and `std_hit`. A clean build that bypasses reads records `bypassed`. A
retry after a stale summary records `stale_retry`. The counters describe
the final attempt. A module that skipped lookup records `not_checked`.

Collection accepts a module as `written` even when its bytes already match
the file on disk. It can instead skip a hydrated `snapshot`, a `tainted`
module, an `invalid_input`, a `duplicate_prediction`, a `duplicate_source`
or a representation `limit`. A written module can contain zero eligible
bodies. Function exclusions include generics, constants, async functions,
generators, closures, instantiated functions, missing bodies, constant
loops, single returns that could be inlined and bodies copied by another
code generation unit.

## Effect order

The checker records type instance and tuple lookups, result shapes, dynamic
and generic calls, closure environments, async operations, both poll paths
and write instances. It names the first observed effect in checking order.
At body exit it also checks diagnostics and labels an otherwise unexplained
change of the existing effect mark as `registry`. Borrow diagnostics are
merged after workers finish. An abandoned parallel pass contributes nothing.
The original effect mark and borrow diagnostics still decide eligibility.
The measurements add no fields to stored summaries or function records.

## Seven feature probes

`CompilerTests.test_summary_blocking_effects` edits only the entry module.
The arithmetic control module always hits. At one and four workers the
feature module hits for arithmetic, a noncapturing closure and a concrete
interface method call. A generic function call, a list operation, a generic
struct literal and a tuple literal each block reuse.

The tuple observation updates the historical result in
[the build review](lang-review/06-build-perf-architecture.md). The current
checker marks tuple lookup before it tests whether the type exists.
The compiler before these counters also skipped only the control module
with a tuple literal, including when a signature declared the same tuple.
The list probe demonstrates why the two origins matter. It reused one
user module and 23 standard library modules in the measured build.

## Vortex after one body edit

The Linux Debug build ran the Vortex one-body benchmark at O0 with
`--crux-counters`, one sample each at one and four workers. Both runs
produced the same summary histograms. The host was busy, so these
measurements describe work only.

| Origin | Summary hits | Tainted modules | Tainted functions |
| --- | ---: | ---: | ---: |
| User | 1 | 1,500 | 39,533 |
| Standard library | 23 | 6 | 32 |

Every tainted user module recorded all three effects. Generic calls
affected 39,533 functions, type instances affected 13,764 and closure
environments affected 1,500. Replaying generic calls alone would still
leave all 1,500 modules blocked under the current whole-module rule.
