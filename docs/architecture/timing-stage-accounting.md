# Build stage accounting

The cold Linux sink-check build of a two-module program reported 37.21 ms elapsed and
40.94 ms of top-level work. Summing the top-level stages should leave a nonnegative
unmeasured interval, regardless of the cost of LLVM initialization.

## Scope boundaries

The setup before code generation belongs to `lowering_setup`. The lazy initialization
inside `cgu_codegen` belongs to `cgu_codegen.llvm_setup`. This lets the existing dotted-name
rule classify the inner timer without counting it a second time. The summary writer runs
inside `metadata`. Keep the `summary_write` key for readers and mark it nested in
`Timings::nested_stage`. The loader has the converse problem. Its `load_modules.std_snapshot`
timer measures work before the main loader enters `load_modules`. Include that preparation
in the parent as well.

## Verification

Check the compiler timers in `src/main.cpp` and the reporting rule in `src/noop.cpp` against
the JSON read by `tests/test_compiler.py`. Exercise a cold LLVM build explicitly so the
test covers the initialization interval even when a direct backend handles ordinary builds.
Keep the existing cold and relink arithmetic assertions. Run the stage split under normal
and sink-check builds on both Linux and Windows.

The cold LLVM regression and both stages of the existing split test passed on Windows
and Linux, with and without sink checking. The regression also checks that the loader,
metadata and code generation totals each include their nested work.
