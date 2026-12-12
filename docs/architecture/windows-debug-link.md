# Reproducible Windows debug links

## Problem

The generated 10k project builds the same 21 objects at different job counts. The Windows executable
differs on the second cold build. Comparing `-j 1` and `-j 8` with `CRUX_INTERNAL_LINK_LINE` shows
one argument change, `/threads:1` to `/threads:8`. LLVM 23 lld-link saves the expanded option list
in the linker's CodeView `S_ENVBLOCK`. The digit changes the PDB content hash, then the RSDS GUID
and executable timestamp. The measured differences were 13 PDB bytes and 20 executable bytes.
A response file still expands into the same record. ThinLTO adds another job-dependent option,
`/opt:lldltojobs=`. Disabling parallel linking everywhere would slow the edit loop.

## Approach

For a Windows link that emits a PDB, keep the effective job budget out of the recorded argument
list. LLVM 23 defaults to available logical processors for the linker and physical cores for ThinLTO.
On single-group hosts both counts respect the process affinity mask. Launch the linker suspended,
intersect its mask with the parent's and narrow to at most the requested number of logical CPUs.
Restrict only the child. Resume after applying priority and the budget. Abandon a suspended child
if the restriction cannot be applied. Report the link failure and publish nothing. Never fall back
to an unconstrained launch. On multi-group Windows the mask can be incomplete or ignored, so pass
a constant budget of one to both linker and ThinLTO. This conservative fallback keeps every job
limit valid and keeps the command stable across job counts.

Keep existing worker options for links without PDBs and other platforms. Object code generation,
static archives, dependency prelinks and cache checks stay unchanged. Job count remains a scheduling
input and does not become part of the cache identity.

## File map and checks

- `src/main.cpp` chooses the final link budget. `src/codegen/lto.cpp` lets lld-link derive its own
  worker count when constrained by affinity.
- `src/process_capture.cpp` and `src/process_tuning.hpp` use the existing suspended child path for
  direct and daemon PDB links. Preserve stdout, stderr and exit status.
- `tests/process_capture.cpp` checks child and parent masks and launch failures.
- `tests/test_compiler.py` checks cold executable and PDB bytes at different job counts, including
  ThinLTO, and retains default-build reproducibility checks. Run the existing non-PDB thread tests,
  no-op checks and `gen-project` determinism test.

## Implementation notes

The final single-group Windows PDB link uses `capture_linker` in both direct and daemon builds.
It checks the parent and suspended child masks and removes high bits until the intersection fits
the worker limit. If a mask cannot be read or restricted, the compiler terminates and waits for
the suspended child and reports the failed link. Multi-group hosts retain the explicit single-worker
fallback. The CPU limit controls effective parallelism. LLD can still create auxiliary I/O threads.

On the single-group Windows Release host, `GeneratorTests.test_cgu_objects_deterministic` failed on
cold build 2 before the change. The five builds now match. The extended Windows reproducer failed
on the old compiler and passed on the new one with and without sink verification. It checks both
full debug info and line tables with ThinLTO. The process test verifies child affinity and captured
output, exit status and failure cleanup. The multi-group path remains unmeasured on this host.
