# Generic instance identity (L3.4)

A method that assumes `V: Copy` can share the spelling `Box2<V>` with a
method that makes no such assumption. Sharing their checked field types
makes ownership checking depend on declaration order. A bad copy can
survive until lowering.

## Implementation

`Type::parameter_scope` in `src/crux.hpp` records the package-qualified
module and parameter declaration offset. The loader rejects duplicate
module identities with E0112. A method that inherits its owner's parameters
unchanged keeps those sites. A method that adds bounds or narrows a linear
parameter introduces new sites for its entire owner list. Lifted closures
keep their enclosing declarations. Synthetic parameters use their generating
declaration. Projections inherit their base parameter's identity.

In `src/checker.cpp` the instance key includes each parameter's scope and
ownership traits, including nested arguments. Named arguments and results
already carry their own keys. Both `Result<T, E>` and `T fails E` acquire
their keys at construction, before the checker registers their variants.
A local argument can omit its module because the template
name already identifies it. Tuples and foreign arguments retain the module.
The extra text counts against the existing name budget. Interface checking
rebinds the conformance target and associated types into a method's local
scope before comparing signatures.

`src/source.cpp` includes scope in composite interning and hides the internal
suffix in displayed names. Concrete names and lowering stay unchanged.
`src/std_snapshot.cpp` uses flag bit 14 to store a nonempty parameter scope
via the existing bounded string table. Snapshot version 5 invalidates old
entries before hydration. A scoped parameter contributes its defining std
module to the snapshot dependencies. Any other origin excludes the instance
from the shared snapshot, including tuples from imported user modules. The
MAC, size limits and recursion limits remain in force.

## Verification

`tests/test_compiler.py` checks both declaration orders, including a bad copy
when only an integer instantiation is called. The old compiler rejected
`min_m` and accepted both `min_n` and `min_o`. The fixed checker accepts
`min_m` and diagnoses E0205 in both invalid method bodies. The nested tests
cover optional, tuple, struct, enum and result arguments. The const generic map uses
a move in its setter and requires Copy in the getter. It runs with instance
rechecking in debug and release. `tests/test_lsp.py` checks receiver hover
text and field definition targets in both methods.

A Windows Release probe imported `std::string::String` and instantiated
`Box2<i32>` with two bounded getters. The baseline produced 169 struct,
2 enum and 21 tuple instances. The fix produced 653, 5 and 49 respectively.
Name storage grew from 6,550 to 39,667 bytes. The snapshot grew from
2,849,605 to 3,282,637 bytes. Assigning every method a fresh declaration
would have produced 1,886 instances and a 4,253,729-byte snapshot, and
would have broken generic closures.

The first synthetic Vortex run used an intermediate implementation that
repeated the module name and rebound every method. Its paired CPU ratio
was 1.0205 over five edits. The harness flagged both rows as contended.
After removing those costs, before the result and snapshot corrections,
seven paired O0 one-body edits with a 12% idle threshold gave a CPU
ratio of 1.0065 and a wall ratio of 0.986.
Every edit rebuilt one code generation unit. Both rows were uncontended.

The first comparison of the final changes used Windows Release builds
of `b7fa908a1` and `434da539b`, both with the updated build identity.
Every one-body edit again rebuilt
one code generation unit. Across seven pairs the median CPU ratio was
1.0057, within the 1.01 budget. The wall ratio was 1.0133. The harness
flagged four pairs for contention, which limits this estimate. The three
unflagged pairs gave median ratios of 1.0057 for CPU and 1.0098 for wall
time.

## Quiet-host follow-up

On 2026-12-12 we rebuilt both revisions from separate archives using
Clang 23.1.1 on Windows x64. The original `scripts/benchmark_builds.py`
ran seven paired O0 edits to one function body in synthetic Vortex on
an i9-13900K. Each edit rebuilt one code generation unit on each side.
The ratios below are medians of paired candidate-to-baseline ratios.

| Crux build jobs | CPU ratio | Wall ratio |
|---|---:|---:|
| Default | 1.0044 | 1.0141 |
| Serial (`-j 1` on both sides) | 1.0053 | 1.0097 |

Both runs used `--wait-idle 12 --clock cpu --max-cpu-ratio 1.01 --check`.
The default run allowed up to 90 seconds of waiting per sample and the
serial run allowed 30. The harness waited for other builds or high CPU
load to clear. It flagged no pairs as contended. Recorded loads ranged
from 0 to 8% in the default run and 1 to 6% before serial samples. The
last serial reading was 15%, below the harness's 25% contention threshold.
The checks sample load between builds and cannot exclude every overlap.

The serial run passed the 1% CPU budget using the single-job policy
from `scripts/perf_gate.py` (D38). The default run also met the selected
CPU threshold, but its 1.41% wall-time increase exceeded the 1% budget
for parallel edits. The serial result leaves that wall-time issue open.
