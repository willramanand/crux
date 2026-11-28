# T1 gate speed (phase-end set, same verdicts)

ROADMAP.md:104-109 (between stopgap S1 and S2; checks never weakened). Seams cite main @27e9d73. Calls D88-D97.
Tooling only: no compiler change, no version bump. One builder per step (each <= 2 commits).

## Problem
The P1c phase end took 5.5 h. Measured parts:
- G9 ran as 4 serial runs (start/finish times in `benchmarks/performance/2026-11-19/*-p1c*.json`): Win 10k/100k
  21 min, Linux 26.5, Win 1M 61.5, Linux 1M 108.5 (218 min total). Each 1M O2 build takes ~5 min Win / ~9 min
  Linux, times 2 versions times 5 scenarios.
- G3 / G4 / G10 run one at a time (gates.ps1:232-261). Logs in `C:\repos\tmp\gates-p1c-1*\`: G3 449-485 s, G4
  ctest 777-1097 s plus build, G10 1081-1202 s plus TSan build.
- G4 / G10 build on `/mnt/c` (gates.ps1:197-204, `Get-WslPath` :155-158). drvfs I/O is slow there, and
  `test_migrate_refuses_directories_it_cannot_inspect` fails on drvfs only (archive/fast-builds-p1c-plan.md:568-569).
- 0.3.12 is rebuilt and re-timed every phase end, even though the D43 verdict uses the candidate's absolute medians
  against budget (p1c-plan:54, PERFORMANCE.md:392). Its ratios are context only.
- There is no `--opts-1m`: 1M blocks follow `--opts` (benchmark_builds.py:1122, :1223-1224).
- The C/C++ twins exist with the same fns and module split (gen_project.py:1-36, `Ninja` benchmark_builds.py:365-435;
  run in the 2026-11-17 baselines). P1c ran crux only (PERFORMANCE.md:327), so no twin table is published. Ninja
  runs at its own default -j (nproc+2, :416-417), not at crux's worker count.
- Gap: in WSL, `host_load` (:671-686) reads only the VM (`/proc/stat`, Linux `ps`). `powershell()` (:575-581)
  calls `powershell`, which is not on the WSL PATH. So Windows-side builds (Vortex `cl.exe`) are invisible to
  Linux rows, which breaks the shared-host rule (check Windows CPU, never WSL loadavg).

## Approach
- G9 runs 1M at O0 only by default. Ninja gets an explicit `-j N` (N = process CPUs = crux default workers). WSL
  runs also read Windows CPU % and the Windows process table through `powershell.exe` interop.
- gates.ps1 copies the worktree to WSL ext4 (`scripts/wsl_mirror.py`) and runs G4 / G10 there. G3, G4 and G10
  start together after the exit-gate block, and the output keeps the fixed gate order.
- Reference rows (old crux release, C/C++ twins) come from committed result JSONs through an index. A row is
  re-measured paired only on a cache miss, or when the candidate median is >= 95% of its budget.
- `scripts/phase_end.ps1` runs the whole P1c set: correctness groups in parallel first, then the timed gates
  alone under the host lease, then a summary with wall time per part and in total.

## File map
- `scripts/benchmark_builds.py`: args :1105-1164, size loop :1223-1224, settings :1245-1248, Ninja :380-381 /
  :416-417 / :430-435, `powershell` :575-581, `host_load` :671-686, `contended` :689-697, `pair_ratios` :985-1000,
  `merge` :1007-1058, document :1239-1252, docstring :1-82.
- `scripts/gates.ps1`: doc :1-27, params :28-36, order :47, `Invoke-Step` :106-138, G3 / G4 / G10 :193-204,
  main loop :232-261. `scripts/test_gates.ps1`: new case 8 (case 5 "G9 unknown" stays valid).
- New: `scripts/wsl_mirror.py`, `tests/test_wsl_mirror.py` (ctest `wsl-mirror`, label fast; add it to the
  CMakeLists.txt:471 list), `benchmarks/budgets.json`, `benchmarks/performance/baselines.json`,
  `scripts/phase_end.ps1`, `scripts/test_phase_end.ps1`.
- `tests/test_bench_units.py` (new classes); docs/PERFORMANCE.md (new section after :398, Reproduce :400);
  docs/agents/brief.md:48-53 (gates usage); ROADMAP.md:104-109; STATE.md.

## Calls (planner defaults; user may overrule)
88. D88 (1): 1M rows are O0 only (`--opts-1m O0`); 1M O2 comes back only on the user's word. 10k / 100k keep O0 + O2,
    so O2 exit checks still run there. Alt: 1M O2 crux-only, cold, 1 sample (~15 min both hosts).
89. D89 (2): at most 3 heavy suites at once (3 x 8 test_compiler workers, tests/test_compiler.py:6022, on 32 CPUs).
    A failure under concurrency is a FAIL: no auto-retry. A load flake -> lower `CRUX_TEST_JOBS` for that gate
    (`-GateEnv`); never loosen a timeout or bound (:4369, :5338, :5886-5894). `-Serial` keeps the old order.
    Alt: retry failures alone (rejected: hides rare races).
90. D90 (2): the mirror copies `git ls-files -z -c -o --exclude-standard` from the Windows side, so it sees the same
    working tree as `/mnt/c` did, uncommitted files included. It compares by content and writes changed files with
    the current mtime (ninja always sees the change). It deletes extras but never the top-level `build*/`, refuses
    symlinks, and refuses any destination outside `~/tmp/crux-gates/`. Destination: `~/tmp/crux-gates/<label>/src`,
    kept between runs (incremental Linux builds). Alt: git clone of the tip (misses uncommitted work).
91. D91 (5): the only allowed verdict change is the drvfs-only migrate test above going FAIL -> PASS (an
    environment artifact). Every other test verdict and count must match the serial `/mnt/c` reference.
92. D92 (3): `baselines.json` is an index, not a copy of numbers: {tool, identity, os, host {cpu_model,
    logical_cpus, memory_bytes, platform}, seed, generator format_version, MEASURE_VERSION, commit, source JSON}.
    Identity is `crux --version` for crux and the clang + ninja versions for twins. MEASURE_VERSION is a new
    constant, bumped when the timing method changes (not the harness sha). Any key mismatch is a miss -> paired run
    (today's behavior). Cached comparisons go in a new `cached_ab` (ratio of medians); `ab` stays paired-only.
    Seed entries: 0.3.13 = "crux" rows of the 4 P1c JSONs (phase-end tip 7dd2364).
93. D93 (3): near budget = candidate median >= 0.95 x budget (over budget included), for any row in `budgets.json`.
    Those rows (size, opt, scenario) are re-run paired against the baseline binary, 7 samples, merged with
    `--update`. The verdict reads the paired candidate median. `budgets.json` mirrors fast-builds.md:86-92 (a test
    checks it against the table). A missing baseline binary is built once from its index commit into
    `C:\repos\tmp\baselines\<ver>\` / `~/tmp/baselines/<ver>/` (kept as a cache).
94. D94 (1, 3): phase-end G9 tools = crux + c + cpp (rust / go / c3 only by hand). Twin rows are cached by
    toolchain identity, and their 1M rows follow D88.
95. D95 (1): with `--wait-idle`, an unreadable Windows load under WSL at startup -> exit 2 (`--allow-no-windows-load`
    overrides); mid-run it flags the sample contended instead of aborting.
    Without it (ctest `bench-builds`), it is recorded as null with a warning. Windows CPU % counts toward
    `contended`; loadavg stays info only.
96. D96 (4): libFuzzer runs to a run count (`-runs=28200000`, the P1c count) instead of 10 min, so load cannot cut
    coverage. The 500-sequence incremental fuzz is already count-bound. Both run in the correctness phase.
    perf-gate-timed stays paired, never cached (its verdict is a ratio).
97. D97: no version bump. Bench schema stays `crux-build-benchmark/1` (additive: `settings.opts_1m`,
    `settings.jobs`, `results[].cached_from`, `cached_ab`, `load[].windows_*`).
98. D98 (1): `--jobs` sets only the C / C++ ninja twins (cargo / go / c3c keep their own parallelism; crux uses its
    default workers). Default = `process_cpus()` = crux's default worker count. Alt: `-j` for every twin (rejected:
    those tools have no equal flag, and rust / go / c3 are by-hand rows per D94).
99. D99 (1): Windows-side contention (WSL runs) counts every Windows `HEAVY` process (no ancestor exclusion: Windows
    pids are never ours; D137 later left out the `wsl.exe` chain) and Windows CPU % against the same `--quiet-cpu` /
    `--wait-idle` threshold as the VM's.
    One `powershell.exe` call per load read (CPU + process table together), not two.
130. D130 (2): mirror `<label>` = worktree leaf + `-` + 8 hex of SHA-256 of the lower-cased worktree path (e.g.
    `t1-2-mirror-90411463`), not the branch name: two worktrees on one branch / with one leaf, or the self-test stub
    (`git init` -> `main`), never share a mirror, so one run's extra-file delete never hits another's tree. Cost: a
    moved worktree starts a cold Linux build. Alt: branch label like LogDir (rejected: stub `main` = real `main`).
131. D131 (2): `-Serial` changes only the order; G4 / G10 still run from the mirror (no `/mnt/c` mode in the new
    runner). The `/mnt/c` reference for D91 is the pre-T1 gates.ps1 (step 5), not a flag.
132. D132 (2, lead call): G3 + G4 run concurrently; G10 (TSan, wall-time-bound tests, D32 class) runs alone after
    both finished (T1.4 Group A follows). D89 bounds and no-retry kept. Cost: G10 wall no longer hidden behind G3 / G4. Alt: timing tests
    out of the concurrent group (rejected: splits one ctest suite across two runs).
133. D133 (2, lead call b): the ext4 `gen-project` stale c / cpp exes = WSL2 realtime clock stepping back ~0.5 s
    every ~32 s (not a Crux cache bug: crux hashes content and was right every time). Fixed in the test:
    `generate()` moves an edited file not newer than the newest twin output past it (logged). Hazard left:
    `benchmark_builds.py` incremental edits on WSL can hit the same step (ninja / cargo no-op -> wrong timing, not
    a verdict); T1.3 / T1.4 WSL timing runs must check it. Alt: content-hash the twins (rejected: twins mimic
    real users' mtime builds).
134. D134 (3, lead-overrulable): cache semantics beyond D92. Index + loader in `scripts/bench_baselines.py` (CLI
    `add` builds an entry from a result JSON; entries carry `version` for crux and `source_tool`). Hit = every key
    field equal AND an ok source row for every requested (size, opt, scenario); a partial cover is a miss (no mixed
    paired / cached block). Cached rows drop `load`, never count as `contended`, never enter `ab`, and never replace a
    measured row under `--update`. A twin miss is measured live; a baseline miss needs `--baseline-crux` (paired run)
    else exit 2. `--baseline-crux` beside a hit must be the cached release (identity), else exit 2. Alt: per-row mixing
    (rejected: ratios of a half-cached block mislead).
135. D135 (3): a near-budget rerun is `main()` re-entered per (size, opt) block with `--update` into the run's own
    JSON (so `merge`, `reruns` and stale marking apply), `--tools crux`, 7 samples (also at 1M), the run's lease /
    wait-idle flags, no cache and no budgets. Rows already paired live (`--baseline-crux` miss path) are never
    re-run. Missing baseline binary: `git archive <index commit>` into `<baselines>/<version>/src` (no worktree
    registered), Release build there (`build.ps1 -BuildDirectory` / `build-linux.sh Release`), `baseline.json` marker
    {version, commit}; a dir built from another commit is refused, never overwritten.
136. D136 (2 carry): exec bit of a mirrored file = git index mode 100755 (`--modes`), untracked listed files: `#!`.
    Alt: shebang alone (rejected: marks the two tracked 100644 scripts executable too).
137. D137 (1 carry, lead-overrulable; refines D99): the Windows load under WSL leaves out every `wsl.exe` process and
    its Windows ancestors (the pwsh / python / ctest chain that started the run: ctest and cmake are in `HEAVY`, so a
    ctest-launched run used to read as contended). Our own `wsl.exe` cannot be told from another session's, so another
    lane's `ctest -> wsl.exe` chain is hidden on the Windows side too; its Linux-side work still shows in the VM's `ps`
    and its Windows-side builds (`cl`, `link`) are not ancestors of `wsl.exe`, so they still count. Alt: leave only
    our own chain out (rejected: no Linux -> Windows pid map exists).
138. D138 (3 carry, lead-overrulable): `--check` gates row status (and the lease checks), not ratios or absolute budgets
    (doc fixed, behaviour kept): the ratio verdict is perf-gate-timed (D96) and budgets are read by `near_rows`
    (D93), so a second ratio gate in `--check` would double-fail one regression. `merge` after a near-budget rerun keeps
    per-row tool provenance: when a run measures a tool with another record than the file's, the old rows that stay get
    `tool_info` (cached rows already say `cached_from`). A fresh `cached_ab` row whose cached reference row was refused
    by the measured-never-replaced rule is dropped (logged): it would describe a row not in the file. Alt: make
    `--check` fail on ratio > threshold (rejected, above).
139. D139 (4, lead-overrulable): runner shape. Stages run in order, each part one process (`<LogDir>\<part>.log`):
    A1 build, A2 G3 + G4 concurrent, A3 G10 alone (D132), B0 Release build + mirror concurrent, B (G3 Release, Linux
    Release suite, incremental fuzz 500, libFuzzer by run count) concurrent, T1 perf-gate-timed Win then Linux, T2 G9
    Win then Linux (lease, `--wait-idle 25`, `--budgets`, cache). D89's "3 heavy suites" counts the 8-worker suites: B has
    two (G3 Release, Linux Release), the two fuzzers are single-process. A failed build skips every later part; a failed
    correctness part skips T1 / T2 (timings of a broken tree prove nothing), the other correctness parts still run.
    No retry (D89). Seams added: `gates.ps1 -MirrorOnly` (mirror once, print the path; the runner's Linux parts run from
    it), `scripts/run-libfuzzer.sh RUNS` (`build-linux.sh --fuzz` + `crux-fuzz-manifest -runs=RUNS` over a scratch copy of
    the seed corpus), `$CRUX_BASELINE_GITDIR` (the mirror has no `.git`: the Linux G9 run builds a missing baseline
    binary from the main repo's git dir). libFuzzer = the manifest harness only (the P1c count, 28.2 M runs). Alt: Group B
    through new gates.ps1 gates (rejected: gates.ps1 grows two gates for one caller).
190. D190 (5, lead-overrulable; T1.4 review carry): the libFuzzer harness build is its own stage B1, alone, before Group
    B (its parallel build overlapped two 8-worker suites inside B). Every wsl process runs under `setsid -w bash
    scripts/wsl-pg.sh <pidfile>`: the phase_end wsl parts, and each wsl step of `gates.ps1` (mirror, G4, G10; id file
    `<step log>.pgid`, deleted when the step ends). A timeout or Ctrl+C kills the Linux process group by the recorded
    id (then the Windows tree): `Process.Kill` on wsl.exe only hangs up the session, so a worker that ignores SIGHUP
    keeps running (tests: a `nohup sleep` child is dead after a timed-out part / G4). gates.ps1 kills its own groups
    on its timeout and in its `finally`; phase_end killing the a2-g4 / a3-g10 pwsh tree skips that `finally`, so
    `Stop-Part` also kills the ids left in the part's `gates-<name>` dir. Alt: cap the build jobs (rejected: a build
    still loads the box while wall-time-bound tests run).
191. D191 (5, lead-overrulable): `phase_end.ps1 -Only A2,T1,...` runs a stage subset and tags the verdict `[only ...]`
    (never a phase-end verdict). Why: a red correctness part skips T1 / T2 by design (D139) and G10 is red on main
    (D193), so no timed verdict could be produced. Alt: run the timed commands by hand (rejected: loses lease, cache,
    budget args).
192. D192 (5, lead call; extends D91): `gen-project` `test_edit_after_clock_step_rebuilds` fails on `/mnt/c` (cpp twin
    stale exe; 5 of 5 `/mnt/c` runs: Debug, Release, TSan) and passes on ext4 (all mirror runs). Same class as the
    migrate test (drvfs mtime semantics): environment artifact, a second allowed FAIL -> PASS. Alt: fix the test for
    drvfs (rejected: the mirror is the gate environment).
193. D193 (5, lead call, needed): G10 is red on main since S2: `test_borrow_work_budget` (case `whiles`) asserts CPU
    < 10 s (D87, Debug); under TSan it takes 14.7-17.4 s (deterministic: ext4 and drvfs, reference and new runs), so
    `conformance` + `ir-sink-equivalence` fail in G10 (the last G10 run, P1c, predates S2). No bound loosened here (D89).
    Lead decision: sanitizer builds scale CPU-time bounds by a fixed factor or gate by work units; the 10 s Debug
    bound is unchanged. Lane A (R4a.8) implements it in the borrow tests; T1.5 does not touch them.
194. D194 (6, lead-overrulable): timed gates are CPU time of the build's process tree, exact on both hosts. Windows job
    accounting (TotalUserTime + TotalKernelTime) is charged per 15.625 ms tick: a 10k noop read 0 or 15.6 ms, one-body
    moved +-10% per sample, so a 1.05-1.10 ratio gate was noise-bound (the T1.5 Win FAIL / PASS mix). Now the job's
    completion port names each new process, a handle is opened at once, and `QueryProcessCycleTime` summed over them
    / the TSC rate (`~MHz`) gives CPU ms (`settings.cpu_method` windows-process-cycle-time); a missed process gives
    null. The A/B row records `cpu_pairs` (pairs with CPU on both sides) and the CPU medians are over those pairs;
    the verdict fails when `cpu_pairs < pairs` (fails closed, covered by a unit test). Linux `RUSAGE_CHILDREN` is already scheduler-exact. perf-gate-timed defaults: 15 pairs,
    median-of-pair-ratios <= 1.05 (`CPU_NOISE` 0.05 = A/A spread under load, `### 6`), and a ratio over the limit
    fails only when the CPU medians differ by >= 5 ms (`CPU_FLOOR_MS`: a 10k noop is ~15-20 ms). The host lease is
    optional (paired + interleaved CPU time barely moves under load). `MEASURE_VERSION` not bumped: wall unchanged,
    only Windows `cpu_ms` (never cached-compared) changed. Alt: ratio of mins (rejected: one lucky sample decides) /
    keep the lease (rejected: the point of T1.6).
195. D195 (6, lead-overrulable): G9 split. T2 = CPU rows without a lease: `--clock cpu`, scenarios noop, one-body,
    public, sizes 10k, 100k, 1M (9 / 5 samples), crux paired with the live 0.3.13 binary (built from the index commit,
    no reference cache: cached rows never pair) + c / cpp twins, `--max-cpu-ratio 1.10` vs release (wider than
    perf-gate-timed's 1.05: parallel codegen at the default `-j`). T3 = wall rows with the lease: `--wait-idle`,
    budgets, cache as before (scenarios widened to all five by D198). `--clock cpu` refuses `--budgets` (a wall claim).
    Alt: CPU for cold too (rejected: hides `-j` scaling losses).
196. D196 (6, lead-overrulable; T1.5 wall carry): libFuzzer = its own stage B2, alone after Group B, one worker per
    core (`nproc`; 32 here). The P1c total (28.2 M runs) is split: each of W jobs runs `-runs=ceil(RUNS/W)`
    (`-jobs=W -workers=W`, one shared corpus), and every job's `Done N runs` line in `fuzz-<n>.log` must be present
    (else rc 1). Same run count, so the coverage verdict is P1c's; ~2900 runs/s per process -> 28.2 M single-process
    ~9700 s (T1.5: 10311 s); 32 workers ran 320 k runs in 7 s (live, ext4 mirror), so 28.2 M is about 10 min. Alt: lower the count (rejected: weakens the verdict) / keep it inside B
    (rejected: 32 workers would starve the two 8-worker suites).
197. D197 (6, lead-overrulable): sanitizer CPU factor = lane A's D152 env var `CRUX_SANITIZER_CPU_FACTOR` (R4a.8 sets 3
    for every test under `CRUX_SANITIZE_THREAD`). Shared reader `benchmark_builds.sanitizer_cpu_factor()` (unset = 1, < 1
    or not a number = error); test_perf_gate scales its absolute timeouts by it. Ratios never scale (both sides run
    the same build). Alt: a second variable (rejected: one knob per build).

198. D198 (6 fix round 2, lead-overrulable): two review findings. (a) The Linux CPU verdict is not stable under load
    (`### 6` Linux A/A: a false FAIL and a hidden 10% slowdown), so the Linux T1 / T2 parts keep the host lease:
    `t1-perf-timed-linux` sets `CRUX_HOST_LEASE=/mnt/c/repos/tmp/host-lease.json` (test_perf_gate.py then passes
    `--lease` + `--lease-owner ctest` to perf_gate; unset = no lease, as the per-commit ctest runs it) and
    `t2-g9-linux-cpu` takes `--wait-idle 25 --max-wait 600 --lease`. The Windows parts stay lease-free (validated under
    steady and bursty load). T1.6's "no quiet host needed" is true for Windows only, until a Linux method holds under
    load; the 1.10 G9 Linux CPU limit was never measured under load, so under the lease it is a quiet-host limit like
    the 1.05. (b) T3 runs every scenario that has a budget (noop, link-only, one-body, public, cold): the budgets and
    the sign-off claim (one-body rebuild <= 150 ms) are wall claims, so each gets a quiet wall sample + the D93
    near-budget rerun. T2 stays the CPU ratio verdict. `test_phase_end` derives the T3 scenario list from
    `benchmarks/budgets.json`. Alt: publish budget rows from a quiet-window run only (rejected: the runner would then
    differ from what the docs claim); idle-wait without lease on Linux (rejected: no exclusion from other lanes).
199. D199 (8, lead-overrulable): fast-tier trim shape. Sharding = `tests/ctest_shard.py` (`CRUX_TEST_SHARD=i/n`,
    round-robin over id-sorted tests: every case in exactly one shard, new cases land without CMake edits);
    project-tool 3 shards, lsp 4 (measured solo per-case durations, max shard ~19 s). lsp-incremental fast = 50
    sequences, full 300 = `lsp-incremental-full` (no `fast` label -> G3 / phase end). incremental-fuzz-smoke keeps
    10 sequences (already the smoke of the 500-sequence phase-end run). Alt: balanced lists of names in CMake
    (rejected: a new case could miss every shard); raise G2 `-j 4` (not needed: 72 s at -j 4).
336. D336 (C bench 1, lead-overrulable): G2 load flake fix = hang guards x `CRUX_TEST_TIMEOUT_SCALE` (gates.ps1
    samples host CPU before G2 / G3: 1 at <= 25 % busy .. 4 at >= 90 %), perf guards in server CPU time, fixed
    ctest TIMEOUT as the true-hang bound (project-tool 600 s). Alt: ctest RESOURCE_LOCK / PROCESSORS (rejected:
    load is external, 4 jobs on 32 cores; would only slow idle runs); retries (rejected: masks real hangs).
337. D337 (C bench 2, lead-overrulable): load arriving mid-run = each harness process samples host CPU busy %
    at `host_timing` import (0.25 s, GetSystemTimes / `/proc/stat`) and takes max(env scale, own sample) with
    the same 1..4 formula; never lowers the gates.ps1 scale, sampled part capped at 4. Alt: a sampler thread
    rewriting a shared file during ctest (rejected: more moving parts, the per-process start sample already
    covers each ctest job). Gap: load starting inside one long harness process stays unseen.

## Steps
### 1 [S] Bench flags + Windows load from WSL
- `--opts-1m` (default `O0`, same values as `--opts`). New helper `opts_for(size, args)` used at :1224. Record
  `settings.opts_1m`.
- `process_cpus()`: `os.process_cpu_count` -> `len(os.sched_getaffinity(0))` -> `os.cpu_count`. Add `--jobs`
  (default = that). `Ninja.command` = `[ninja, "-j", str(jobs)]`; `describe` adds `jobs`; record `settings.jobs`.
- WSL (`host_info()["wsl"]`): run the CIM queries of :589 / :655 / :675 through `shutil.which("powershell.exe")`.
  Add `windows_cpu_percent` and `windows_busy_processes` (pids are never ours). `contended` checks both (D95).
- Tests (bench-units): `opts_for` 1M -> ["O0"], 100k -> --opts; ninja argv has `-j N`; stubbed powershell -> busy
  `cl.exe` / 80% Windows CPU -> contended; unreadable + wait_idle -> SystemExit 2. Each is RED on old code.
- Gates: G1 G8 G2 G7, `ctest -R bench-units`, `ctest -R bench-builds` (Win + WSL).

### 2 [O] ext4 mirror + concurrent correctness gates
- `wsl_mirror.py --src <wsl path> --list <NUL file> --dst <dir>` (D90): prints the destination; exit 2 on a guard
  violation. gates.ps1 writes the list into LogDir, mirrors once before G4 / G10, then runs
  `wsl -e bash <dst>/scripts/build-linux.sh [--tsan]`.
- Split `Invoke-Step` into start + wait. G3, G4 and G10 run concurrently, each with its own timeout and its own
  kill. Lines print in the :47 order with per-gate seconds; the last line stays `ALL PASS` / `FAIL: ..`.
- Tests: test_wsl_mirror (new / changed / deleted / unchanged files keep mtime, `build*/` kept, destination outside
  root refused, symlink refused). test_gates case 8 (skipped if no wsl): stub G3 / G4 / G10 that each sleep 8 s ->
  concurrent wall < 20 s, `-Serial` >= 24 s, G4 log shows repo under `~/tmp/crux-gates/`, not `/mnt/`.
- Check: G3,G4,G10 on main tip, concurrent vs `-Serial`: same counts (D91 delta only). Data safety: the reviewer
  probes the delete guard.

### 3 [O] Reference cache + near-budget re-measure
- `--baseline-cache [path]` (default `benchmarks/performance/baselines.json`) and `--baseline-version V`. A hit
  injects "crux-baseline" / twin rows with `cached_from` and fills `cached_ab`; a miss needs `--baseline-crux`,
  else exit 2 naming the mismatched field. `--budgets` + `--near-budget 0.05` -> automatic paired rerun (D93).
  `merge` carries `cached_ab`. Seed the index (D92).
- Tests: hit / miss per key field; `ab` untouched by a hit; near-budget at 0.949 / 0.95 / 1.2 x -> {0.95, 1.2};
  `budgets.json` == fast-builds.md table (leading int per cell); `merge` keeps `cached_ab`.
- Check: Win Release main, 100k O0, cache 0.3.13 -> cold (976 / 1000 in P1c) triggers a paired rerun against
  0.3.13 built from 7dd2364. Gates G1 G8 G2 G7 + bench-units.

### 4 [O] Phase-end runner
- `phase_end.ps1 -Baseline <ver> [-Plan]`. Group A, concurrent (D89): G3 Debug, G4 Debug, G10. Group B: G3 Release
  (`-BuildDir build-release`), Linux Release suite (`build-linux.sh Release` in the mirror), incremental fuzz 500,
  libFuzzer (D96).
- Then alone, under the lease: perf-gate-timed Win, then Linux. Then G9 Win, then Linux (`--sizes 10k,100k,1M
  --tools crux,c,cpp --wait-idle 25 --lease`, cache + budgets).
- Summary: one line per part, wall per part + total, verdict; logs in `C:\repos\tmp\phase-<label>\`.
- Tests (`test_phase_end.ps1`, `-Plan`, no builds): group membership, timed parts after both groups, lease args
  present, `-runs=` bound, 1M O0 only. Gates G1 G8 G2 G7.

### 5 [O] Validation + publish
- Reference on T1 tip: pre-T1 gates.ps1 (`git show 27e9d73:scripts/gates.ps1` into `C:\repos\tmp\t1\`) -Serial
  G3 G4 G10 on `/mnt/c`, plus Release suites, plus old G9 10k/100k paired. Old 1M time = P1c JSON timestamps.
- New: phase_end.ps1. Diff the per-test verdict lists (ctest names + test_compiler `Ran N`); only D91 may differ.
  D43 rows, timed gate and fuzz verdicts must match.
- PERFORMANCE.md: section "T1 gate speed" (wall before / after per part + total) and "C / C++ twin builds" table
  (Win + Linux; 10k/100k O0+O2, 1M O0; crux / C / C++ / crux:C++).
- ROADMAP tick, STATE NEXT -> S2, brief.md gates line. Lead: memory `bench-1m-o0-only` gets a phase_end.ps1 pointer.
- Stop if: a verdict differs beyond D91 -> report with the test, both logs, and the load at the time.

### 6 [O] CPU-time timed gates (user 2026-11-20, queued after 5)
- Problem: timed gates (perf-gate-timed, G9 build bench, budget probes) use wall time -> need a quiet host (lease,
  A/B paused, Vortex idle); T1.5 took ~6 h under contention.
- Approach: measure process CPU time (user + sys, child tree: Windows job object accounting, Linux `getrusage`
  RUSAGE_CHILDREN / cgroup) per run; paired interleaved A/B vs reference binary in the same window, ratio verdict;
  sanitizer builds use a fixed factor (D193 class). Wall kept only where the claim is wall by nature (parallel link,
  `-j` scaling): those rows stay leased, everything else drops the lease.
- Check: CPU verdicts stable under a synthetic load (stress process on all cores) vs quiet: same pass / fail, ratio
  spread <= the documented noise; a seeded 10% slowdown fails under load (RED); D43 rows still recorded wall +
  CPU; docs PERFORMANCE.md method note.

## Verification (T1 done)
Phase-end set verdicts identical to the serial reference (D91 only). Wall before / after recorded (target total
~1-1.5 h vs 5.5 h). Twin table published. Every new guard RED on old code. Scratch removed except baseline binaries
(D93).

## Format bump + security
No version bump, no compiler, cache-key or diagnostics change; bench schema additive (D97). Security: dev tooling
only, no untrusted input. The review point is the step 2 mirror delete guard (containment, no symlink follow, tested).
Reviewers at medium effort; step 5 at high (phase-end-class verdict claim).

## Notes (filled per step)
### 1 (branch t1-1-bench-flags)
- `scripts/benchmark_builds.py`: `is_wsl`, `process_cpus`, `opts_for`, `powershell` (powershell.exe through
  `shutil.which` under WSL, "" if none), `windows_load` + `windows_unreadable` + `preflight_windows_load` (one probe
  in `main`, before the first block) + `read_host_load` (used by `gate`), `contended` checks `windows_*`. `--opts-1m` (validated like `--opts`), `--jobs`
  (< 1 refused), `--allow-no-windows-load`. `Ninja(..., jobs=None)` keeps old positional callers
  (`tests/test_gen_project.py`) working; its default is `process_cpus()`.
- Unreadable Windows load: `windows_cpu_percent` or the process table missing (`None`). `--wait-idle` -> exit 2 at
  startup only (`preflight_windows_load`, before any lease or build); mid-run an unreadable read never exits: `gate`
  re-reads 3x (10 s apart), then the sample is flagged contended (`windows_unreadable: true`, warning) so one
  powershell.exe hiccup cannot kill a long run. Without `--wait-idle` (or with the override): one warning, nulls
  recorded. A load without the `windows_*` keys (Windows / Linux hosts) never triggers it.
- `bench-units` `BenchFlagTests` (13 tests, 12 RED on old code: AttributeError / TypeError / failing asserts;
  `test_host_load_adds_windows_fields_under_wsl_only` skips on Windows, runs in WSL).
- 1M O2 stays reachable: `--opts-1m O0,O2`. No ctest bench-builds change (10k only).
- WSL run (Linux Debug, `scripts/build-linux.sh`, Ubuntu WSL2, worktree on /mnt/c): `bench-builds` Passed (167 s,
  generate + build + preflight + gate end to end under WSL), `bench-units` Passed (WSL-only host_load test runs, no skip),
  `gen-project`, `host-lease`, `perf-gate` Passed. 36/37; the one failure, `project-tool`
  (`test_migrate_refuses_directories_it_cannot_inspect`), is the /mnt/c 9p mount ignoring `chmod 0` (not root, uid 1000),
  untouched by this step.
### 2 (branch t1-2-mirror) - done (check RESOLVED: D132, D133)
- `scripts/wsl_mirror.py` (D90): plan (all guards) before any write / delete; exit 2 on a guard: dst realpath strictly
  inside `~/tmp/crux-gates/`, dst not a symlink (even to a dir inside the root), list entries relative without
  `.` / `..` / empty / backslash parts and never under top-level `build*/`, every listed source file regular and its
  parent dirs not links, any symlink in the dst tree (outside top-level `build*/`, never entered) refuses the run.
  Content compare (unchanged -> mtime kept, mode 0755 / 0644 from the owner x bit), changed -> temp + `os.replace`.
- `tests/test_wsl_mirror.py` (ctest `wsl-mirror`, fast; 12 tests Win + WSL, symlink tests run on both). Guard
  mutants (`C:\repos\tmp\t1b\mutate.py`, each guard replaced by `if False`): containment, dst-is-link, dotdot entry,
  build entry, src dir link, src file link / non-regular, dst-tree link, build kept, content compare -> all 9 RED.
- `gates.ps1`: `Start-Step` / `Wait-Step` (own deadline per step, `Stop-ExpiredSteps` while any step is waited on,
  `finally` kills only our running steps), `Start-HeavyGate` / `Complete-HeavyGate`, `-Serial`, `Invoke-Mirror`
  (list via `git ls-files -z` raw bytes into `LogDir\mirror-files.nul`, `mirror.log`; `wsl_mirror.py` from the
  runner's own dir). Label D130, `-Serial` keeps the mirror D131. Heavy gate seconds = process start -> exit.
  Fix: failed-test names only from ctest's FAILED list (a skipped perf-gate-timed was named as failed).
- `test_gates.ps1` case 8 (sleep-8 stubs, after D132): concurrent wall >= 16 s (G3 + G4 together, G10 alone after
  G4 ended), `-Serial` >= 24 s, concurrent <= serial - 5 s, G4 / G10 from `~/tmp/crux-gates/conc-<hash>/src`, mirror
  unchanged on 2nd run. 41 checks (T1.3: + mirrored shebang script executable); at the T1.2 tip: 38 checks, old
  runner 6 fail (case 8), case 2 names fix 2 fail.
- Mirror modes (T1.3 carry nit, D136): `wanted_mode` copied the owner x bit from drvfs (0777, so every mirrored file
  0755). Now `gates.ps1` also writes `git ls-files -s -z` to `LogDir\mirror-modes.nul` and `wsl_mirror.py --modes`
  sets 0755 only for index mode 100755, else 0644; an untracked listed file is 0755 only with a `#!`. Tests: pure
  `parse_modes` / `wanted_mode`, POSIX mirror run with source bits 0777 (skipped on Windows, run in WSL), CLI
  `--modes` + a malformed file -> exit 2.
- Check on tip (host shared with lanes A / B, no timing claims). Serial: G3 40/40, G4 39/39, G10 39/39 ALL PASS.
  `project-tool` passes on ext4 (D91 delta: drvfs-only migrate test FAIL -> PASS). Concurrent run 1: G3 40/40, G4
  39/39, G10 38/39 (`conformance` test_type_aliases 5.81 s vs bound 5). Run 2 (`-GateEnv G10:CRUX_TEST_JOBS=4`): G3,
  G4 pass, G10 36/39: `conformance` test_alias_and_constant_lookups_scale 7.39 vs 6.77, `ir-sink-equivalence`
  test_type_aliases 5.09 vs 5, `gen-project` test_multi_package multi-public exits {crux 132, c 132, cpp 125}.
- `gen-project` alone in the mirror TSan build, host idle (`ctest --repeat until-fail:4`): 3 pass, 4th fails ->
  not concurrency: C++ twin incremental rebuild flake on ext4 (stale cpp exe after `--edit public`; suspect ninja
  mtime vs ext4 coarse timestamps). Never seen on `/mnt/c`. Not root-caused.
- GAP (lead call): (a) wall-time-bound tests under TSan (D32 class) fail with G3 + G4 + G10 together, and lower
  `CRUX_TEST_JOBS` did not fix it; D89 forbids retry / looser bounds. Options: G10 after G3 (2 at once), or the
  timing tests out of the concurrent group. (b) `gen-project` cpp flake on ext4 is a verdict change beyond D91.
- RESOLVED (lead calls): (a) D132 = G3 + G4 concurrent, G10 alone after (`f0cf3b3`). (b) D133 = WSL2 clock step, test
  fix: `generate()` moves edits past twin outputs. Rebased on main 90feb8f; exit gate on the rebased tip in STATE.md.
### 3 (branch t1-3-refcache) - done (D134-D136)
- `scripts/bench_baselines.py` (new): index `benchmarks/performance/baselines.json` (crux-baseline-index/1), `resolve`
  (every key field equal + ok source row per requested cell, else miss naming the field), `cached_rows` (renamed
  `crux-baseline`, `cached_from`, no `load`, never contended / `ab` / replacing a measured row), `cached_ab`,
  `near_rows` (>= 0.95 x budget, rows already paired skipped), `ensure_baseline_binary` (`git archive <commit>` +
  Release build into `<baselines>/<ver>`, marker `baseline.json`, other-commit dir refused), CLI `add`.
- `benchmark_builds.py`: `--baseline-cache [INDEX]` / `--baseline-version V` / `--budgets [FILE]` / `--near-budget F`;
  `plan_cache` after host info (miss without `--baseline-crux` -> exit 2 naming the field), `near_budget_reruns`
  re-enter `main()` per (size, opt) block (7 samples, `--update`, no cache / budgets). New top-level `cached_ab`,
  `reruns` (D97 additive). `benchmarks/budgets.json` = fast-builds.md Budgets table (leading int per cell).
- Tests: `bench-units` 74 (new: cache fixture, key-field misses, near-budget edge `0.95 - 1e-9`, merge / update
  keeps measured rows), `wsl-mirror` 16, `test_gates.ps1` 41. Index entry 0.3.13 = commit 7dd2364 (4 entries).
- Check (Windows Release crux 0.3.14-prototype, 100k O0, `--budgets`, host shared with lanes A / B). Cache run: 5
  samples, one block `contended` (waited 600 s, cpu 21% at start, ctest of other lanes), so cached A/B is
  indicative only: noop 1.37 (46 vs 33 ms cached, tiny absolute), link-only 0.98, one-body 1.01, public 1.09, cold
  1.07. Near budget: all 5 rows (100k O0 budgets noop 40 / link-only 60 / one-body 150 / public 400 / cold 1000 ms;
  medians 46 / 817 / 767 / 815 / 1043; the large-row misses are D72). Baseline 0.3.13 was not on disk -> built from
  7dd2364 into `C:\repos\tmp\baselines\0.3.13` (kept as cache). Rerun, 7 samples, load 1% uncontended, paired live:
  noop 0.958, link-only 1.023, one-body 1.002, public 0.948, cold 0.994 -> within noise, no regression. `--check`
  rc 0 (it gates row status + lease, not ratios or budgets; see D138).
- Not timed on WSL / ext4 (D133 hazard only matters for the incremental edit scenarios; harness flags it as
  `cache-hit`). Exit gate on the rebased tip in STATE.md.
### 4 (branch t1-4-runner) - done (D137-D139)
- `scripts/phase_end.ps1` (new): `-Baseline V [-Plan] [-Label] [-LogDir] [-OutDir] [-TimeoutMin]`; 14 parts in 7 stages
  (D139), logs + `summary.txt` in `C:\repos\tmp\phase-<label>\`, one line per part (detail, wall, log), stages line,
  verdict line + total. Toolchain args for the Linux parts come from `build-release/CMakeCache.txt`.
- Seams: `gates.ps1 -MirrorOnly` (test_gates case 9), `scripts/run-libfuzzer.sh` (live: 20000 runs in 4 s on the
  mirror; 28.2 M ~ 95 min), `CRUX_BASELINE_GITDIR` in `bench_baselines.py`. Carry (a) D137, (b) D138: merge provenance,
  cached_ab drop; `bench-units` 79 (new tests fail on the old code, except the cached-rows-keep-provenance test, which
  pins existing behaviour).
- Tests: `test_phase_end.ps1` 38 checks (-Plan shape, stub worktree: build fail skips 13 parts, G3 fail still runs
  G4 / G10 and skips timed parts, A2 concurrent wall, summary file; 3 mutants fail 5 checks), `test_gates.ps1` 44.
- NOT done: a full phase-end run (about 3+ h on a shared host; T1.5 validates it). D133 hazard stands for the WSL timed
  parts (clock step -> incremental scenarios; T1.5 reruns on a `cache-hit` flag).
### 5 (branch t1-5-validate) - part 1 done (verdicts; D190-D193), part 2 (timed, quiet window) pending
- Reference = pre-T1 `gates.ps1` (`27e9d73`), serial, G3 / G4 / G10 on `/mnt/c` + Release suites (G3 Release, Linux
  Release on `/mnt/c`). New = full `phase_end.ps1 -Baseline 0.3.13` (label `t1-5-validate`). Both on a shared host.
  Per-test verdicts from ctest `LastTest.log` + test_compiler `Ran N` (scratch script, not committed).
- Verdict diff (ref -> new): Win Debug and Win Release identical (43 tests, 41 passed, 696 `Ran` both). Linux Debug and
  Linux Release: gen-project FAIL -> PASS (D192), project-tool FAIL -> PASS (D91 migrate; `Ran` 39 -> 62: the ref
  failfast stopped early). G10 TSan: still FAIL in both (conformance, ir-sink-equivalence: D193; failfast `Ran`
  differs 1+36 -> 1+90, 1+34 -> 1+84), gen-project / project-tool FAIL -> PASS (ref project-tool = a load timeout on
  drvfs, passes on ext4). Nothing else differs. The ref summary line also names editor-grammars + perf-gate-timed as
  failed in G4 / G10; their ctest verdicts are Passed / Skipped in `LastTest.log` (not investigated further).
- Fuzz verdicts = P1c: incremental fuzz 500 sequences, 1717 ops, 0 failed; libFuzzer manifest 28.2 M runs, no finding.
- Stop-if (verdicts differ beyond D91): hit twice, both host-independent and not caused by T1: D192 (gen-project on
  drvfs, new test since the last full run) and D193 (G10 red on main). Reported, logs kept; nothing loosened.
- Wall (contended, indicative; other lanes' builds ran throughout): ref serial G3 759 s + G4 1837 s + G10 2103 s =
  4699 s, G3 Release 341 s, Linux Release on `/mnt/c` 1811 s. New A2 (G3 700 s || G4 324 s) 701 s, G10 897 s, B1 38 s,
  B (G3 Release 368 s, Linux Release 259 s, incremental fuzz 850 s, libFuzzer 28.2 M runs 10311 s) 10311 s. Total
  11959 s: libFuzzer dominates (single process, run-count-bound, D96); everything else sums to about 1650 s. The
  target (about 1-1.5 h) needs the libFuzzer run count or its parallelism reconsidered (lead call; not changed here).
- Timed (`-Only B0,T1,T2`, contended): Windows `perf-gate-timed` first run FAIL, CPU ratio 1.3636; three alone-reruns
  gave a PASS / FAIL mix (one 1.1111 vs the 1.1 threshold) while other lanes built. Linux (ext4 mirror) PASS. Win timed
  is load-sensitive near the threshold (wall-ratio gate; T1.6 moves it to CPU time). The contended D43 G9 run
  (Win, crux only) was stopped by lead order at 100k O2 (host lease released): 10k / 100k O0 / 10k O2 A/B ratios
  0.96-1.03 vs 0.3.13; no row published.
- Runner fixes (each with a test; `test_phase_end` 53 checks, `test_gates` 48, `bench-units` 80): B1 stage (D190), setsid +
  pidfile + group kill for phase_end wsl parts and gates.ps1 wsl steps (live tests: a `nohup sleep` child is dead after
  a timeout, in a wsl part, a timed-out G4, and a killed a2-g4 gates part), `-Only` (D191), `ensure_baseline_binary` raises
  BaselineError on a failed / unreadable `git archive` (the t2-g9-linux baseline-from-mirror path; end-to-end test via
  `CRUX_BASELINE_GITDIR`; found when the test saw tarfile.ReadError on an empty archive).
- DEFERRED (lead order 2026-11-20): timed part (G9 publish, PERFORMANCE.md twin / wall tables, Win perf-gate-timed
  FAIL) moves to after T1.6 (CPU-time timed gates, `### 6`). Then, once G10 is green (D193 fix landed):
  `pwsh -NoProfile -File scripts\phase_end.ps1 -Baseline 0.3.13 -Only B0,T1,T2 -Label t1-5-quiet -Worktree <worktree>
  -OutDir C:\repos\tmp\phase-t1-5-quiet\out`. After T1.6 the stage list is `-Only B0,T1,T2,T3`. The Linux T1 / T2
  parts and every T3 wall row take the lease (D198); the Windows T1 / T2 parts need no quiet window.
### 6 (branch t1-6-cputime) - done (D194-D198)
- Cause of the T1.5 Windows timed flakiness: job accounting is charged per 15.625 ms tick (an old-code noop read
  15.625 ms on each of 5 runs), not load as such. Fixed by an exact cycle-time sum per job process (D194). Linux was
  already exact.
- Check (Windows, A/A on 0.3.13 Release copies, perf_gate `--timed` defaults, PERFORMANCE.md "CPU-time gates"):
  quiet, steady 32-core load and bursty 32-core load (spin processes started and killed by their own PID files) all
  gave A/A pass and a 10% seeded slowdown FAIL (1.086 / 1.116 / 1.098 vs 1.05). The A/A medians of the pair ratios
  were 0.954-1.033 at 15 pairs. In the sizing experiments, the ratio of mins (one lucky sample) and 9 pairs were
  rejected, and a 19 ms spin under bursty load gave 1.110 and rc 1.
- Check (Linux, fix round 1; PERFORMANCE.md "Linux A/A"): the 1.05 limit holds on a quiet Linux host (3 A/A runs
  within 0.98-1.011 on one-body and cold; 2 seeded 10% slowdowns FAIL at 1.116 / 1.111) but NOT under the steady
  32-core load: one A/A of three false-failed (one-body 1.170) and a 10% slowdown passed (ratio 1.185, CPU medians
  -4.5 ms apart, under the floor). No Linux limit separates the two, so Linux keeps 1.05 as quiet-host only. The
  Linux noop is 0.7 ms of CPU: only the 5 ms floor keeps its ratio (up to 1.158) from failing. Resolved in fix
  round 2 (D198): the Linux T1 / T2 parts take the host lease (T2 also `--wait-idle 25`); Windows stays lease-free.
- Fix round 1 (review): the verdicts now fail when `cpu_pairs < pairs` (a lost CPU sample); the CPU medians behind
  the floor are over the same paired samples (D194).
- RED on old code: the new `bench-units` CpuClockTests error or fail against main's `benchmark_builds.py` (9 of 12).
  This includes the tick test: the old code read every noop at a 15.625 ms multiple. The `test_timed_gate_passes_clean`
  seeded slowdown is sized from the run's own baseline CPU median, so it is 10% under whatever load the host has.
- Fix round 2 (review): Linux T1 / T2 leased and T3 widened to all budget scenarios (D198); `test_phase_end` asserts both
  (Windows parts lease-free, Linux parts leased, the T3 list = the scenarios of `budgets.json`).
- Runner: B2 libFuzzer (D196), T2 CPU / T3 wall split (D195, D198), `-Only` without B0 -> rc 2 "stage X needs B0
  (mirror)", TERM -> KILL now polls the group for up to 3 s (gates.ps1 + phase_end.ps1). Tests: `test_phase_end`
  (plan shape, lease args, T3 list), `test_gates` 48, `bench-units` 91. The run-libfuzzer multi-worker path
  ran live in WSL (32 of 32 jobs reached their count).
- Not bumped: `MEASURE_VERSION`. Wall rows are unchanged, and a `--clock cpu` run never reads the cache. Caveat: a
  Windows `cached_ab` `cpu_ratio_median` mixes the old tick-based cached rows with the new exact live rows. No gate
  reads it. Sanitizer factor: lane A's env var reused (D197). R4a.8 is on main, so under TSan perf-gate-tests sees
  a factor of 3, and elsewhere 1. run-libfuzzer.sh keeps main's `RUNS [HARNESS [SEED_DIR...]]` (R4a.8). The worker
  count is `CRUX_FUZZ_WORKERS` (default `nproc`), which applies to the borrow / frontend harnesses too (same total
  count, D151).
### 8 fast-tier trim (branch t1-8-g2-trim, user 2026-11-20 speed c) - done (D199)
- Before (G2 log `gates-r3c-2-incremental`, ctest -j 4): wall 342 s; lsp-incremental 342 s (300 seq), project-tool
  142 s, lsp 113 s, conformance-smoke 84 s, incremental-fuzz-smoke 39 s; sum 782 s*proc.
- Solo per-case (unittest `--durations`): project-tool 48 s (top 12 s file-count, 11 s error-limit), lsp 65 s (top
  16 s backpressure flood); no fixed sleeps worth dropping (two 5-100 ms waits). Under -j 4 contention they were 2-3x.
- After (G2 on tip, ctest -j 4): wall 72 s (46 tests); lsp-incremental 43 s (50 seq: 251 edits, 190 rechecks, 15
  shape fallbacks), project-tool-0/1/2 18/21/20 s, lsp-0..3 19/16/21/14 s, conformance-smoke 30 s,
  incremental-fuzz-smoke 26 s.
- Coverage: shards partition the cases (63 = 21+21+21, 69 = 18+17+17+17, union = unsharded list); full 300 runs in
  G3 as `lsp-incremental-full` (passed, 243 s serial). G3 54/56: conformance + ir-sink-equivalence fail
  `test_package_integrity` (spec 94972 B vs manifest 94940: `0f70862` spec edit without manifest refresh, on main). No case, assertion or expectation changed.

### G2 load flake (branch c-bench-1, C bench 1) - done (D336)
- Seen: `gates-r3d-6-owner` G2 (168 s, shared host busy) lsp-0 = `test_flood_is_bounded_by_backpressure`
  30 s message wait (`TIMEOUT`), project-tool-0 = `crux new` 45 s `subprocess` timeout. Reruns passed.
- Measured (Debug, ctest -j 4, 32 cores; synthetic load = N python busy loops at normal priority, own PIDs,
  time limit + stop file): idle 93 s (lsp-0 44, project-tool-0 27, project-tool-2 19 s); N=32 220 s PASS
  (lsp-0 76, project-tool-0 79, project-tool-2 85 s); N=64 434 s FAIL lsp-0
  `test_selection_ranges_stop_climbing_at_the_level_cap` wall 8.59 s > 8 s guard (lsp-0 132, project-tool-2
  269, conformance-smoke 291 s). Cause = fixed wall-clock bounds (hang guards + two perf guards) while other
  processes hold the cores; not ctest concurrency (4 jobs on 32 cores), so no RESOURCE_LOCK / PROCESSORS.
- Fix: `tests/host_timing.py` `SCALE` (CRUX_TEST_TIMEOUT_SCALE >= 1) on hang guards (test_lsp `TIMEOUT`,
  test_project `SLOW`); perf guards (two selectionRange caps) time the server's CPU (`Stopwatch`,
  GetProcessTimes / `/proc/<pid>/stat`), strength unchanged. `gates.ps1` G2 / G3 sample CPU busy % (3 x 1 s)
  before ctest -> scale 1 (<= 25 %) .. 4 (>= 90 %), unless -GateEnv / caller env sets it; env line in the log.
  project-tool shards get ctest TIMEOUT 600 (was the 1500 s default; 333 s seen under N=64) = fixed outer
  bound: a true hang still fails. No retries.
- After, N=64 (scale 4): 3/3 PASS 596 / 597 / 595 s (lsp-0 116 / 117 / 112, project-tool-2 294 / 289 / 333 s;
  load held for the whole run, so wall ~ the 600 s load window). Idle after: 96 s PASS (scale 1; 93 s before,
  noise). Debt: load arriving mid-run not seen by the one sample (hardening-debt.md "G2 load scale").
- C bench 2 follow-up (D337): per-process import sample (above); scaled guards also in test_lsp `crux new`
  (60 s) / tcp (30 s) runs, test_compiler (conformance + smoke) 10 / 20 / 30 / 60 s waits, lsp_bench
  shutdown wait (lsp-incremental); its 600 s guard already exceeds ctest TIMEOUT 300. Stopwatch logs a
  wall-time fallback on stderr. New ctest `gates-timeout-scale` (fast, pwsh) pins Get-TimeoutScale +
  `scale_for_busy`; it caught `[Math]::Min(1, x)` / `Max(0, x)` binding the int overloads, so the old
  scale was only ever 1 or 4 (now [double]).
- C bench 4 full-harness check (Win Debug, branch c-bench-4, 2026-11-21, host otherwise quiet): `conformance`
  232 tests OK (4 skipped), 69 s alone / 67 s beside lsp-incremental-full; `lsp-incremental-full` 300
  sequences, 1385 edits, 1059 root rechecks, 0 failures, 147 s alone / 166 s paired. Both far under ctest
  TIMEOUT; no scaling bug -> no fix. Load arriving mid-run stays unseen (D337 residual).

### T2 (branch gate-speed) - parallel G3, parallel tidy, perf tier split (D-T2.1-D-T2.9)
User 2026-11-28: "gates are stalling work completely". Same tests, same checks; only scheduling changed.
Host 32 logical CPUs, 90-100% busy from other lanes all session -> every "after" number is CONTENDED (a quiet
host can only be faster). Before numbers come from earlier lane logs.

| Gate | Before | After (CONTENDED) | Change |
|---|---|---|---|
| G8 full tidy (133 files) | 1555-1759 s wall (serial) | 572 s wall, 16 jobs (-65%) | D-T2.1 |
| G3 full ctest, wall | 5106 s (167 tests, serial; `gates-p2-b4s2`) | 3066 s at -j 8, COST hints, fresh cost history (-40%); 4480 s before COST hints | D-T2.2, D-T2.7 |
| G3 test time (sum) | 5106 s | 12624 s (4.1x overlap on a host already at 100%) | |
| G2 fast ctest | 452 s wall at -j 4, test sum 1807 s (`gates-p2-b8`, host then quieter) | 468 / 548 / 666 s at -j 8 (147 tests; 100+ other-lane python procs, CPU utility 75-137%): no gain measurable contended | D-T2.3 |
| G2 poles | manual-doctest 126 s, conformance-smoke (one test each) | doctest shards 51-107 s, smoke shards 32-119 s (10 tests -j 8: 180 s wall) | D-T2.3 |

G2 note: quiet-host G2 / G3 (targets <= 4 / <= 25 min) not measured - no quiet window all session; owed (debt row).
G3 runs in this step: both red only on 5 deterministic conformance tests that also fail alone on main d1e34801
(test_generic_type_impls / _destructors / _method_cache: CGUs (3, 0) != (2, 0); test_interface_is1_a7_review_fixes;
test_std_alloc_ref_heap_path_has_no_indirect_call) - in conformance-0/1/3/4 + ir-sink-equivalence-0/3/5/6; src
is unchanged on this branch; fixed on main meanwhile (854a0e13, 3ffffa33, 57637d06 test expectations). Run 1 also: conformance-5 Timeout at the 1500 s default
(-> D-T2.8) and lsp-incremental + lsp-incremental-full `FAIL shapes root lib bound back` (passes alone and in
run 2: a load-dependent race, pre-existing, debt row).

- D-T2.1 `check_cpp.py --jobs` / `CRUX_TIDY_JOBS` (default max(1, cpu/2)): files largest first on a thread pool,
  each file's tidy output captured and printed whole in start order; every failing file named, gate red.
  `tests/test_check_cpp.py` pins serial + parallel failure naming, order, env parsing.
- D-T2.2 G3 = `ctest -j <Jobs>` (default cpu/4 = 8; `-Jobs`, `CRUX_GATE_JOBS`; `-Jobs 1` = old serial).
  Long suites sharded through `tests/ctest_shard.py` (`CRUX_TEST_SHARD=i/n`, sorted names, i::n):
  ir-sink-equivalence-0..7 and conformance-0..5, each shard 2 workers + PROCESSORS 2. Own-pool tests declare
  a PROCESSORS 4 weight (borrow-diff / borrow-model / fmt-cx-*) but keep their main pool sizes: a first cut capped fmt-cx at 4 workers (CRUX_TEST_JOBS, default still all CPUs) and borrow-model at 4 -> fmt-cx-layout 55 -> 205 s, reverted. No RESOURCE_LOCK (RUN_SERIAL: D-T2.9 only):
  each test has its own work dir; vendor cache is content-addressed (mkstemp + os.replace). Vendor tests stay
  in G3, run under -j, never skipped.
- D-T2.3 G2: manual-doctest-0..3 (chapters dealt by doctest count, round robin), conformance-smoke-0..2,
  `-j <Jobs>`. `ctest-shards` (fast) proves every name / chapter lands in exactly one shard.
- D-T2.4 hang guards, semantics unchanged: test_std_thread_start run guard 60*SCALE (was 10*SCALE),
  test_aggregate_scratch_reuse build guard 40*SCALE (was 20*SCALE). No test moved to perf-target: the other
  ratio tests in conformance already compare CPU time, not wall.
- D-T2.5 heavy-gate slots (`scripts/heavy_gate_lock.ps1`): G3 and full G8 (no -TidySince) hold one slot under
  `C:\repos\tmp\gate-locks` (CRUX_GATE_LOCK_DIR); default 1 slot, `-HeavySlots` / CRUX_HEAVY_GATE_SLOTS 2.
  Waiter prints one line; after `-HeavyWaitMin` (default 90) it runs anyway, counts say CONTENDED. Lock = open
  exclusive file handle -> a killed holder frees the slot. G3 starts last in the concurrent group so a wait
  never delays G12 / G4. ctest `heavy-gate-lock` (fast) pins serialize / overlap / timeout / stale.
- D-T2.6 phase_end.ps1 stage T4 runs `ctest -L perf-target` (Win + Linux Release) report only: a red target
  prints FAIL + a "perf targets red" line, not in the verdict (frontend-scaling is known red, D-P2.14).
  Before T2 nothing ran the perf-target tier.
- D-T2.7 COST hints (CMakeLists `crux_test_costs`): a fresh worktree build has no CTestCostData, so ctest
  started the suites in test-number order and borrow-diff-slow (870 s) ran alone at the tail; with hints it
  starts first (run 2: the long tests finish in the first 16 results). History overrides them after a run.
- D-T2.8 conformance-* / ir-sink-equivalence-* TIMEOUT 3000 (was the 1500 default). Outer hang bound only;
  each test keeps its own SCALE-d guard.
- D-T2.9 RUN_SERIAL for litmus, borrow-scaling, lsp-rename-cap: each read the machine (thread rounds in a
  time box, a CPU ratio, a 100000-edit rename wait) and each failed once in the tip -j 8 G3 (3684 s, 183/186) beside
  the shards; alone they keep the same checks (9 / 17 / 21 s serial). borrow-scaling also flaked in older -j logs.
- Tip G3 runs: first died on ENOSPC (C: 0 GB, every lane; 46 failures, not a verdict), second 183/186 (D-T2.9), third (with D-T2.9) 185/186 in 3459 s: only lsp-incremental-full `FAIL shapes root interface deleted` (the load race below; 4th sighting: G3 run 1 both lsp tests, tip G2 lsp-incremental, tip G3 run 3) -> incident-doctor, no reruns. Tip G2 389 s PASS 149/149.
- Shard balance data: run_parallel prints the ten slowest batches. Pole = test_vendor_intrinsics_every_row
  (461 s alone; conformance-5 1027 s vs 400-550 s for the rest). Debt row: cost-balanced split.
- Debt: hardening-debt.md `## T2 gate speed`.

### Nightly (branch nightly, user 2026-11-28 velocity mode)

Step gates stay < 5 min (G1 + G7 + touched tests); full suites move to one nightly run at 02:00 local, report only,
never block a merge.
- Runner `scripts/nightly.ps1`: own persistent detached worktree `.claude\worktrees\__NIGHTLY__` moved to
  `origin/main` after `git fetch` (fetch fails -> local main, noted), `git clean -fd` (ignored build dirs stay warm).
  Never touches the main tree or other worktrees.
- Order: G1 | G12+G3+G4 concurrent (D89, G3 parallel -j + heavy-gate slot, -HeavyWaitMin 30) | G8 full | G6 | G10
  alone (D132) | G11 | Win Release build | fuzz (20 min: frontend_fuzz parse chunks with date seeds 40 %,
  incremental_fuzz --time-limit 30 %, libFuzzer manifest + parser by count 30 %; libFuzzer build not counted) |
  link-size on Release | phase_bench.py (record JSON moved to the log dir) | perf-target Win + Linux Release.
  G3 / G11 skip when that night's G1 failed (stale binaries); not covered: G5 (needs a frozen -SnapshotRef).
- Bounds: 5 h wall cap, per-step timeouts capped by the time left (< 1 min left = SKIP wall cap); gates.ps1 gets
  -TimeoutMin 5 min under the outer kill so it stops its own (and Linux) processes first; outer kill = Process.Kill
  tree + the wsl-pg.sh process group of direct WSL steps. Only PIDs started here.
- Output: `C:\repos\tmp\nightly\<yyyy-MM-dd>\` (gate logs, `<yyyy-MM-dd>\summary.md`: per gate PASS / FAIL / TIMEOUT / SKIP,
  seconds, first 5 failing tests, tip sha), `C:\repos\tmp\nightly\latest.md`; rewritten after every step; day dirs
  older than 7 days deleted. Exit 0 always.
- `-DryRun` prints the plan (commands + timeouts), runs / fetches / writes nothing; `-Only G1,G3,...` runs a subset.
- Task: `pwsh -NoProfile -File scripts/register_nightly.ps1` registers "CruxNightly" (daily 02:00, current user,
  on battery, StartWhenAvailable, 6 h scheduler limit); idempotent; `-Unregister` removes it.
