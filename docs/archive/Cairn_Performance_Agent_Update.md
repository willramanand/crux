# Cairn native performance requirement and implementation update

Continue the existing Cairn implementation. Preserve completed work, current milestones, and all approved specification/addendum decisions. This update makes an existing intent explicit; it does not authorize a compiler rewrite or a weaker safety model.

## Primary requirement

**Optimized Cairn programs are intended to match or surpass equivalent optimized C, C++, and Rust implementations across representative systems, graphics, game, and native-application workloads. Native runtime performance is a primary language, compiler, and standard-library design requirement.**

Treat performance parity as an engineering target requiring measured evidence, not a universal claim that every Cairn program will beat every alternative. Material gaps must be investigated, fixed where possible, and tracked with a concrete cause when unresolved. Do not quietly accept a substantially slower implementation as the finished design.

Fast compilation is a separate first-class requirement. Preserve short, predictable development edit–build–run cycles while investing more optimization work in release builds. Neither requirement replaces the other.

## Update the specification and status

Read the repository's current specification and all approved addenda. Add the requirement above near the design goals and governing requirements, and add concrete performance verification to the compiler/library acceptance criteria. Keep one authoritative statement and a short performance status record, rather than proliferating overlapping roadmaps.

Preserve the accepted `struct Type: Interface` conformance syntax, explicit `move` for existing owners, `fails` results, optional types, C ABI requirements, and portability goals. The earlier implicit-move proposal was not adopted.

## Performance must preserve semantics and safety

- No hidden cloning, heap allocation, ordinary-object reference counting, synchronization, or dynamic dispatch. Explicitly selected shared ownership, collections, task runtimes, and interface references may have documented costs.
- Keep checked arithmetic, bounds checks, initialization rules, borrowing, and data-race guarantees in optimized builds. Eliminate checks only when their failure is proved impossible.
- Never attach LLVM aliasing, alignment, pointer-validity, or overflow attributes without establishing their source-level preconditions. Never use undefined behavior or altered floating-point semantics to manufacture a benchmark win.
- Preserve predictable layouts, contiguous storage, allocator control, static dispatch, and optimization-friendly ownership lowering. Introduce SIMD or specialization only through the established feature plan, with measured benefit and controlled compilation/code-size costs.
- Audit unnecessary aggregate copies, redundant allocations/checks, poor ABI lowering, missed vectorization, and excessive indirection. Distinguish a measured compiler/library defect from an unavoidable cost of the selected semantics.

## Build a small, fair benchmark suite

Begin with two or three workloads supported by the current compiler. Expand as real capabilities arrive: scalar loops and hashing; contiguous-buffer scans; vector/matrix or geometry math; sorting and collections; allocation patterns; text parsing/serialization; an asset-processing workload; and C ABI calls including aggregates. Concurrency benchmarks wait for actual concurrency support. Do not implement a game engine or graphics framework to obtain a benchmark.

For each comparison:

1. Match algorithms, input data, data layouts, precision, threading, and intended allocation strategy. Validate outputs before timing and prevent dead-code elimination or precomputation from invalidating the measurement.
2. Use optimized builds for every language, with comparable target CPU/ISA and optimization/LTO settings. Record exact versions, flags, allocator choices, libraries, and hardware. Missing compilers or targets are reported unavailable, never counted as passed.
3. Publish ordinary optimized C/C++/Rust baselines and, where safety semantics differ, separately labeled semantics-matched variants. Keep valid inputs for unchecked baselines. Report the cost of required Cairn checks honestly; do not remove them to force parity or hide that cost by publishing only artificially burdened competitors.
4. Use bounded repeated trials, warmup where relevant, and appropriate throughput/latency statistics with noise estimates. Store raw results and per-workload ratios, not just a favorable average or selected winner. Track allocations, peak memory, and binary size alongside time where meaningful.
5. Establish per-workload regression tolerances from actual measurements. Do not invent unexplained percentages or absolute performance numbers before a baseline exists. Document unresolved gaps and the evidence behind their causes.

Benchmark both representative application patterns and focused kernels. A microbenchmark win alone does not establish broad language parity. Separate matching-algorithm tests from comparisons of idiomatic standard-library implementations when they perform different work.

## Measure compiler performance independently

Record cold, no-op, private-body edit, public-interface edit, and supported generic-specialization builds. Break down frontend, ownership analysis, LLVM/code generation, and linking. Keep development/release settings distinct. Cross-module optimization must track actual body dependencies without invalidating unrelated modules unnecessarily.

LLVM selection and self-hosting do not themselves establish performance parity. Use actual code generation, build timings, and workload measurements. Do not add a second backend or start self-hosting solely to avoid investigating the current bottleneck.

## Concrete next actions

Inspect the actual repository and implemented capabilities, update the authoritative requirements, add the first reproducible benchmark pairs, run available correctness/performance checks, and investigate the largest actionable measured gap. Preserve independent compiler work if a toolchain or target is unavailable. Continue implementation rather than ending with documentation alone.

Report what changed, the exact commands/settings used, measured runtime and build results, checks not run, unresolved gaps, and the next targeted improvement. Keep performance claims proportional to evidence; never describe a planned benchmark or generated source as an executed result.
