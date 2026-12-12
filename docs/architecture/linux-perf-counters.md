# Linux development build counters

The previous Linux x86-64 entry in `benchmarks/perf-gate/expected.json` came from
`74d769c9c`. It predates the fast backend and the checked std snapshot. The Windows
entry already tracks both. The Linux gate still compares every counter exactly.
Two independent runs on `0390834d3` matched the measurements on `8c2401d37` for each
backend on all four scenarios. Each run checked the project identity and the exit code
of every resulting program.

## Cold build

The gate uses the 10k project with seed 1, debugging disabled, the daemon off and the std
cache off. On Ubuntu 24.04 x64 with Clang 23.1.6, the default and explicit fast backend build
all 21 units with the fast emitter. Both backends lower 362 functions and 99,319 IR
instructions. The following figures are bytes.

| Backend | 21 object files | Runtime and builtins | Total link input | Executable |
| --- | ---: | ---: | ---: | ---: |
| LLVM | 1,747,048 | 783,092 | 2,530,140 | 876,232 |
| Fast | 2,570,944 | 783,092 | 3,354,036 | 1,789,000 |

The previous total was 2,528,684 bytes. The two differences account for all 825,352
additional bytes.

- The backend accounts for 823,896 bytes. The fast emitter assigns stack slots to
  intermediate values and spills parameters in `src/codegen/fast_x64.cpp`. The objects
  contain more machine code. Their combined text sections grow from 817,390 to
  1,727,775 bytes. The larger executable is a real cost of this development backend.
- The runtime accounts for 1,456 bytes. Compiling the O0 panic translation unit from
  `74d769c9c` and the current tree with the same flags produces 64,728 and 66,184 bytes.
  It includes `runtime/args.c`, where the Linux signal handler gained cancellation and
  mask handling. The other change in `runtime/panic.c` is Windows-only.

## Incremental builds

The no-op, single-body edit and public edit build zero, one and two units respectively.
Forcing LLVM restores the old counts of reused object bytes on both edits. Each LLVM relink
retains the same 1,456-byte runtime increase. The default and forced fast counters agree
in all four scenarios. `fast_cgus` and `llvm_cgus` identify the emitter in each run.
`std_snapshot_hit` remains zero because the gate disables the std cache.

These byte counts apply to the pinned Linux x64 toolchain. Compiler updates or changes
to the runtime and its system headers can change object sizes. Recheck the affected
inputs before recording a new baseline. The gate measures compilation work and link
inputs. It places no bound on executable size or elapsed time.

The [object validation counters](object-validation-counters.md) now separate
reused bytes, stat index hits and bytes read. The exact gate bypasses the stat
index so that object age cannot change the expected work.

Use `scripts/perf_gate.py` with separate scratch `--work` and `--expected` paths and
`--record --reason` to repeat the comparison. Set `CLYNX_BACKEND` to `auto`, `fast` and
`llvm` in the individual invocations. Only the default run supplies the Linux baseline.
