# Structural marker checks on shared type graphs

Checking `Share` on a chain of 24 structs, each owning two optional children
of the previous type, visited the leaf over sixteen million times. Removing
a type from the recursion guard on return made the second field repeat the
whole traversal. The same walk checks `Transfer` and `ReloadSafe`, including
the explanation produced after a failure.

## Design

Use one visited set per top-level question in `src/checker.cpp`. Key it by
the resolved struct or enum instance and the requested marker. A shared
reference can change a Transfer question into a Share question. Generic
instances already distinguish parameter declarations. The program, active
parameter bounds and frame layout stay fixed during a walk. A new question
starts empty, including after substitution, snapshot loading and root edits.

Each structural rule is a conjunction. A repeated edge adds no new obligation
to the walk. A back edge therefore retains the existing coinductive rule,
and a completed subtree can be skipped on later visits. A failed child ends
the entire walk at once, preserving the first failure path. No intermediate
answer escapes the walk, even when a cycle has a failing sibling. Check
per-use traits before consulting the set. Leave wrappers and type parameters
on their existing paths and keep the async parameter and unsafe opt-in rules.

## Verification

In `tests/test_compiler.py`, bound CPU use for the shared graph and a failure
after it. Check recursive owners with a late failing field and a repeated
type under different markers. Compare the previous and new compiler on
marker, generic, async, snapshot and standard library cases.

## Implementation notes

`MarkerWalk` stores a bit per marker under the address of each resolved
structure or enumeration. These objects stay alive throughout a query.
The checker uses a fresh walk for the diagnostic path as well. Neither
the program nor its serialized form holds the visited set.

On Windows x64 Release at `89820ad58`, the depth-24 test used 6.36 CPU
seconds. The revised checker passed the 0.3 CPU second limit. Seven
invocations took 25 to 52 milliseconds of wall time on a shared host.
The two versions returned identical JSON and exit codes for 193 marker
and related test inputs. The all-module std check also produced identical
JSON for Windows x64 and Linux x64 targets. The focused suite covered
generic scopes, closure captures, unsafe marker requirements, async
frames, cold and warm std snapshots and reload checks.
