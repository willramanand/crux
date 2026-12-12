# Language migration guide

## L0.4 — Remove frontend selection

The compiler now uses the C++ frontend for every command. This removes a bootstrap build and
keeps parsing and checking consistent across the compiler and editor. The last version with
the experimental frontend is tagged `frontend-cx-final` (`16a3fbaf5`). To find the removal
commit in a full checkout, run `git log -1 --format=%h --diff-filter=A -- docs/migration/language.md`.

### Find affected invocations

Run this search in each project, including scripts, CI jobs and editor settings.

~~~sh
rg -n --hidden -g '!.git' -- '--frontend|CLYNX_FRONTEND\b|CRUX_FRONTEND(_CX)?\b|cruxc0|cxfront'
~~~

Check externally managed build commands and environment settings too. If a wrapper constructs
a compiler option dynamically, inspect the command it actually runs.

### Rewrite

Remove the entire `--frontend=cxx`, `--frontend=crux` or `--frontend=clynx` argument.
For example, replace `cruxc check examples/arithmetic.cx --frontend=clynx` with
`cruxc check examples/arithmetic.cx`. The old invocation reports
`E0005: unknown option '--frontend=clynx'`. The same rule applies to the `clynxc` alias.

Remove the ignored `CLYNX_FRONTEND` and `CRUX_FRONTEND` variables and the obsolete
`CRUX_FRONTEND_CX` CMake option. Leave the separate frontend thread-count settings alone.
Build `cruxc` directly in place of `cruxc0` or `cxfront-lib`. Remove any custom steps that
copy the private `cxfront` library or generated bridge header. No source syntax edits are required.

### Verify

From the compiler checkout, put the new compiler on your path and run
`cruxc check examples/arithmetic.cx`. Expect exit code zero. Then rerun your project's normal
build and tests using the updated command or wrapper.
